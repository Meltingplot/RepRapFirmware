/*
 * DataTransfer.cpp
 *
 *  Created on: 29 Mar 2019
 *      Author: Christian
 */

#include "DataTransfer.h"

#if HAS_SBC_INTERFACE

#include "SbcInterface.h"
#include <AppNotifyIndices.h>

#include <Storage/CRC32.h>
#include <algorithm>

#if SUPPORTS_SBC_OVER_USB
# include <Devices.h>
#endif

#if defined(DUET_NG) && defined(USE_SBC)

// The PDC seems to be too slow to work reliably without getting transmit underruns, so we use the DMAC now.
# define USE_DMAC			1		// use general DMA controller
# define USE_XDMAC			0		// use XDMA controller
# define USE_DMAC_MANAGER	0		// use SAME5x DmacManager module

#elif defined(DUET3)

# define USE_DMAC			0		// use general DMA controller
# define USE_XDMAC			1		// use XDMA controller
# define USE_DMAC_MANAGER	0		// use SAME5x DmacManager module

#elif defined(DUET3MINI)

# define USE_DMAC			0		// use general DMA controller
# define USE_XDMAC			0		// use XDMA controller
# define USE_DMAC_MANAGER	1		// use SAME5x DmacManager module
constexpr IRQn SBC_SPI_IRQn = SbcSpiSercomIRQn;

#else
# error Unknown board
#endif

#if HAS_LWIP_NETWORKING
# include "LwipEthernet/AllocateFromPbufPool.h"
#endif

#if USE_DMAC
# include <dmac/dmac.h>
# include <matrix/matrix.h>
# include <pmc/pmc.h>
# include <spi/spi.h>
#endif

#if USE_XDMAC
# include <xdmac/xdmac.h>
#endif

#if USE_DMAC_MANAGER || SAME70
# include <DmacManager.h>
#endif

#if SAME70
# include <spi/spi.h>
#endif

#if SAME5x
# include <Serial.h>
#endif

#if defined(DUET3_MB6HC) && HAS_WIFI_NETWORKING
extern void ESP_SPI_HANDLER() noexcept;
#endif

#include <RepRapFirmware.h>
#include <GCodes/GCodeMachineState.h>
#include <Movement/Move.h>
#include <Movement/BedProbing/Grid.h>
#include <ObjectModel/ObjectModel.h>
#include <Platform/OutputMemory.h>
#include <Platform/RepRap.h>
#include <Cache.h>
#include <RTOSIface/RTOSIface.h>

#include <General/IP4String.h>

static TaskHandle sbcTaskHandle = nullptr;

#if USE_DMAC

// Hardware IDs of the SPI transmit and receive DMA interfaces. See atsam datasheet.
const uint32_t SBC_SPI_TX_DMA_HW_ID = 1;
const uint32_t SBC_SPI_RX_DMA_HW_ID = 2;

#endif

#if USE_XDMAC

// XDMAC hardware, see datasheet
constexpr uint32_t SBC_SPI_TX_PERID = (uint32_t)DmaTrigSource::spi1tx;
constexpr uint32_t SBC_SPI_RX_PERID = (uint32_t)DmaTrigSource::spi1rx;

static xdmac_channel_config_t xdmac_tx_cfg, xdmac_rx_cfg;

#endif

volatile bool dataReceived = false;		// warning: on the SAME5x this just means the transfer has started, not necessarily that it has ended!
volatile bool transferReadyHigh = false;
std::atomic<unsigned int> spiTxUnderruns = 0, spiRxOverruns = 0;

static void spi_dma_disable() noexcept
{
#if USE_DMAC
	dmac_channel_disable(DMAC, DmacChanSbcRx);
	dmac_channel_disable(DMAC, DmacChanSbcTx);
#endif

#if USE_XDMAC
	xdmac_channel_disable(XDMAC, DmacChanSbcRx);
	xdmac_channel_disable(XDMAC, DmacChanSbcTx);
#endif

#if USE_DMAC_MANAGER
	DmacManager::DisableChannel(DmacChanSbcRx);
	DmacManager::DisableChannel(DmacChanSbcTx);
#endif
}

#if !SAME5x
static bool spi_dma_check_rx_complete() noexcept
{
#if USE_DMAC
	const uint32_t status = DMAC->DMAC_CHSR;
	if (   ((status & (DMAC_CHSR_ENA0 << DmacChanSbcRx)) == 0)	// controller is not enabled, perhaps because it finished a full buffer transfer
		|| ((status & (DMAC_CHSR_EMPT0 << DmacChanSbcRx)) != 0)	// controller is enabled, probably suspended, and the FIFO is empty
	   )
	{
		// Disable the channel.
		// We also need to set the resume bit, otherwise it remains suspended when we re-enable it.
		DMAC->DMAC_CHDR = (DMAC_CHDR_DIS0 << DmacChanSbcRx) | (DMAC_CHDR_RES0 << DmacChanSbcRx);
		return true;
	}
	return false;

#elif USE_XDMAC
	return (xdmac_channel_get_status(XDMAC) & ((1 << DmacChanSbcRx) | (1 << DmacChanSbcTx))) == 0;
#endif
}

#endif

// Set up the transmit DMA but don't enable it
static void spi_tx_dma_setup(const void *outBuffer, size_t bytesToTransfer) noexcept
pre(bytesToTransfer <= outBuffer.limit)
{
#if USE_DMAC
	DMAC->DMAC_EBCISR;		// clear any pending interrupts

	dmac_channel_set_source_addr(DMAC, DmacChanSbcTx, reinterpret_cast<uint32_t>(outBuffer));
	dmac_channel_set_destination_addr(DMAC, DmacChanSbcTx, reinterpret_cast<uint32_t>(&(SBC_SPI->SPI_TDR)));
	dmac_channel_set_descriptor_addr(DMAC, DmacChanSbcTx, 0);
	dmac_channel_set_ctrlA(DMAC, DmacChanSbcTx,
			bytesToTransfer |
			DMAC_CTRLA_SRC_WIDTH_WORD |
			DMAC_CTRLA_DST_WIDTH_BYTE);
	dmac_channel_set_ctrlB(DMAC, DmacChanSbcTx,
		DMAC_CTRLB_SRC_DSCR |
		DMAC_CTRLB_DST_DSCR |
		DMAC_CTRLB_FC_MEM2PER_DMA_FC |
		DMAC_CTRLB_SRC_INCR_INCREMENTING |
		DMAC_CTRLB_DST_INCR_FIXED);
#endif

#if USE_XDMAC
	xdmac_tx_cfg.mbr_ubc = bytesToTransfer;
	xdmac_tx_cfg.mbr_sa = (uint32_t)outBuffer;
	xdmac_tx_cfg.mbr_da = (uint32_t)&(SBC_SPI->SPI_TDR);
	xdmac_tx_cfg.mbr_cfg = XDMAC_CC_TYPE_PER_TRAN |
		XDMAC_CC_MBSIZE_SINGLE |
		XDMAC_CC_DSYNC_MEM2PER |
		XDMAC_CC_CSIZE_CHK_1 |
		XDMAC_CC_DWIDTH_BYTE |
		XDMAC_CC_SIF_AHB_IF0 |
		XDMAC_CC_DIF_AHB_IF1 |
		XDMAC_CC_SAM_INCREMENTED_AM |
		XDMAC_CC_DAM_FIXED_AM |
		XDMAC_CC_PERID(SBC_SPI_TX_PERID);
	xdmac_tx_cfg.mbr_bc = 0;
	xdmac_tx_cfg.mbr_ds = 0;
	xdmac_tx_cfg.mbr_sus = 0;
	xdmac_tx_cfg.mbr_dus = 0;
	xdmac_configure_transfer(XDMAC, DmacChanSbcTx, &xdmac_tx_cfg);

	xdmac_channel_set_descriptor_control(XDMAC, DmacChanSbcTx, 0);
	xdmac_disable_interrupt(XDMAC, DmacChanSbcTx);
#endif

#if USE_DMAC_MANAGER
	DmacManager::SetSourceAddress(DmacChanSbcTx, outBuffer);
	DmacManager::SetDestinationAddress(DmacChanSbcTx, &(SbcSpiSercom->SPI.DATA.reg));
	DmacManager::SetBtctrl(DmacChanSbcTx, DMAC_BTCTRL_STEPSIZE_X1 | DMAC_BTCTRL_STEPSEL_SRC | DMAC_BTCTRL_SRCINC | DMAC_BTCTRL_BEATSIZE_WORD | DMAC_BTCTRL_BLOCKACT_NOACT);
	DmacManager::SetDataLength(DmacChanSbcTx, (bytesToTransfer + 3) >> 2);			// must do this one last
	DmacManager::SetTriggerSourceSercomTx(DmacChanSbcTx, SbcSpiSercomNumber);
#endif
}

// Set up the receive DMA but don't enable it
static void spi_rx_dma_setup(void *inBuffer, size_t bytesToTransfer) noexcept
pre(bytesToTransfer <= inBuffer.limit)
{
#if USE_DMAC
	DMAC->DMAC_EBCISR;		// clear any pending interrupts

	dmac_channel_set_source_addr(DMAC, DmacChanSbcRx, reinterpret_cast<uint32_t>(&(SBC_SPI->SPI_RDR)));
	dmac_channel_set_destination_addr(DMAC, DmacChanSbcRx, reinterpret_cast<uint32_t>(inBuffer));
	dmac_channel_set_descriptor_addr(DMAC, DmacChanSbcRx, 0);
	dmac_channel_set_ctrlA(DMAC, DmacChanSbcRx,
			bytesToTransfer |
			DMAC_CTRLA_SRC_WIDTH_BYTE |
			DMAC_CTRLA_DST_WIDTH_WORD);
	dmac_channel_set_ctrlB(DMAC, DmacChanSbcRx,
		DMAC_CTRLB_SRC_DSCR |
		DMAC_CTRLB_DST_DSCR |
		DMAC_CTRLB_FC_PER2MEM_DMA_FC |
		DMAC_CTRLB_SRC_INCR_FIXED |
		DMAC_CTRLB_DST_INCR_INCREMENTING);
#endif

#if USE_XDMAC
	xdmac_rx_cfg.mbr_ubc = bytesToTransfer;
	xdmac_rx_cfg.mbr_da = (uint32_t)inBuffer;
	xdmac_rx_cfg.mbr_sa = (uint32_t)&(SBC_SPI->SPI_RDR);
	xdmac_rx_cfg.mbr_cfg = XDMAC_CC_TYPE_PER_TRAN |
		XDMAC_CC_MBSIZE_SINGLE |
		XDMAC_CC_DSYNC_PER2MEM |
		XDMAC_CC_CSIZE_CHK_1 |
		XDMAC_CC_DWIDTH_BYTE|
		XDMAC_CC_SIF_AHB_IF1 |
		XDMAC_CC_DIF_AHB_IF0 |
		XDMAC_CC_SAM_FIXED_AM |
		XDMAC_CC_DAM_INCREMENTED_AM |
		XDMAC_CC_PERID(SBC_SPI_RX_PERID);
	xdmac_rx_cfg.mbr_bc = 0;
	xdmac_tx_cfg.mbr_ds = 0;
	xdmac_rx_cfg.mbr_sus = 0;
	xdmac_rx_cfg.mbr_dus = 0;
	xdmac_configure_transfer(XDMAC, DmacChanSbcRx, &xdmac_rx_cfg);

	xdmac_channel_set_descriptor_control(XDMAC, DmacChanSbcRx, 0);
	xdmac_disable_interrupt(XDMAC, DmacChanSbcRx);
#endif

#if USE_DMAC_MANAGER
	DmacManager::SetSourceAddress(DmacChanSbcRx, &(SbcSpiSercom->SPI.DATA.reg));
	DmacManager::SetDestinationAddress(DmacChanSbcRx, inBuffer);
	DmacManager::SetBtctrl(DmacChanSbcRx, DMAC_BTCTRL_STEPSIZE_X1 | DMAC_BTCTRL_STEPSEL_DST | DMAC_BTCTRL_DSTINC | DMAC_BTCTRL_BEATSIZE_WORD | DMAC_BTCTRL_BLOCKACT_INT);
	DmacManager::SetDataLength(DmacChanSbcRx, (bytesToTransfer + 3) >> 2);			// must do this one last
	DmacManager::SetTriggerSourceSercomRx(DmacChanSbcRx, SbcSpiSercomNumber);
#endif
}

/**
 * \brief Set SPI slave transfer.
 */
static void spi_slave_dma_setup(void *inBuffer, const void *outBuffer, size_t bytesToTransfer) noexcept
pre(bytesToTransfer <= inBuffer.limit; bytesToTransfer <= outBuffer.limit)
{
	spi_dma_disable();
	spi_tx_dma_setup(outBuffer, bytesToTransfer);
	spi_rx_dma_setup(inBuffer, bytesToTransfer);

#if USE_DMAC
	dmac_channel_enable(DMAC, DmacChanSbcRx);
	dmac_channel_enable(DMAC, DmacChanSbcTx);
#endif

#if USE_XDMAC
	xdmac_channel_enable(XDMAC, DmacChanSbcRx);
	xdmac_channel_enable(XDMAC, DmacChanSbcTx);
#endif

#if USE_DMAC_MANAGER
	DmacManager::EnableChannel(DmacChanSbcRx, DmacPrioSbc);
	DmacManager::EnableChannel(DmacChanSbcTx, DmacPrioSbc);
#endif
}

void disable_spi() noexcept
{
	spi_dma_disable();

#if SAME5x
	SbcSpiSercom->SPI.CTRLA.reg &= ~SERCOM_SPI_CTRLA_ENABLE;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & (SERCOM_SPI_SYNCBUSY_SWRST | SERCOM_SPI_SYNCBUSY_ENABLE)) { };
#else
	spi_disable(SBC_SPI);
#endif
}

static void setup_spi(void *inBuffer, const void *outBuffer, size_t bytesToTransfer) noexcept
pre(bytesToTransfer <= inBuffer.limit; bytesToTransfer <= outBuffer.limit)
{
#if !SAME5x
	// Reset SPI
	spi_reset(SBC_SPI);
	spi_set_slave_mode(SBC_SPI);
	spi_disable_mode_fault_detect(SBC_SPI);
	spi_set_peripheral_chip_select_value(SBC_SPI, spi_get_pcs(0));
	spi_set_clock_polarity(SBC_SPI, 0, 0);
	spi_set_clock_phase(SBC_SPI, 0, 1);
	spi_set_bits_per_transfer(SBC_SPI, 0, SPI_CSR_BITS_8_BIT);
#endif

	// Initialize channel config for transmitter and receiver
	spi_slave_dma_setup(inBuffer, outBuffer, bytesToTransfer);

#if USE_DMAC
	// Configure DMA RX channel
	dmac_channel_set_configuration(DMAC, DmacChanSbcRx,
			DMAC_CFG_SRC_PER(SBC_SPI_RX_DMA_HW_ID) |
			DMAC_CFG_SRC_H2SEL |
			DMAC_CFG_SOD |
			DMAC_CFG_FIFOCFG_ASAP_CFG);

	// Configure DMA TX channel
	dmac_channel_set_configuration(DMAC, DmacChanSbcTx,
			DMAC_CFG_DST_PER(SBC_SPI_TX_DMA_HW_ID) |
			DMAC_CFG_DST_H2SEL |
			DMAC_CFG_SOD |
			DMAC_CFG_FIFOCFG_ASAP_CFG);
#endif

	// Enable SPI and notify the SBC we are ready
#if SAME5x
	SbcSpiSercom->SPI.INTFLAG.reg = 0xFF;						// clear any pending interrupts
	SbcSpiSercom->SPI.INTENSET.reg = SERCOM_SPI_INTENSET_TXC;	// enable the end of transfer interrupt
	SbcSpiSercom->SPI.CTRLA.reg |= SERCOM_SPI_CTRLA_ENABLE;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & (SERCOM_SPI_SYNCBUSY_SWRST | SERCOM_SPI_SYNCBUSY_ENABLE)) { };
#else
	spi_enable(SBC_SPI);

	// Enable end-of-transfer interrupt
	(void)SBC_SPI->SPI_SR;							// clear any pending interrupt
	SBC_SPI->SPI_IER = SPI_IER_NSSR;				// enable the NSS rising interrupt
#endif

	NVIC_SetPriority(SBC_SPI_IRQn, NvicPrioritySpi);
	NVIC_EnableIRQ(SBC_SPI_IRQn);

	// Begin transfer
	transferReadyHigh = !transferReadyHigh;
	digitalWrite(SbcTfrReadyPin, transferReadyHigh);
}

#if SAME5x
void SbcSpiHandler(void*) noexcept
#else
#ifndef SBC_SPI_HANDLER
# error SBC_SPI_HANDLER undefined
#endif

extern "C" void SBC_SPI_HANDLER() noexcept
#endif
{
#if SAME5x
	const uint8_t status = SbcSpiSercom->SPI.INTFLAG.reg;
	if ((status & SERCOM_SPI_INTFLAG_TXC) != 0)
	{
		SbcSpiSercom->SPI.INTENCLR.reg = SERCOM_SPI_INTENCLR_TXC;		// disable the interrupt
		SbcSpiSercom->SPI.INTFLAG.reg = SERCOM_SPI_INTFLAG_TXC;			// clear the status

		// Wake up the SBC task
		dataReceived = true;
		TaskBase::GiveFromISR(sbcTaskHandle, NotifyIndices::SbcInterface);
	}
#else
# if defined(DUET3_MB6HC) && HAS_WIFI_NETWORKING
	if (!reprap.UsingSbcInterface())
	{
		ESP_SPI_HANDLER();
		return;
	}
# endif
	const uint32_t status = SBC_SPI->SPI_SR;							// read status and clear interrupt
	SBC_SPI->SPI_IDR = SPI_IER_NSSR;									// disable the interrupt
	if ((status & SPI_SR_NSSR) != 0)
	{
		// Data has been transferred, disable transfer ready pin and XDMAC channels
		disable_spi();

		// Check if any error occurred
		if ((status & SPI_SR_OVRES) != 0)
		{
			++spiRxOverruns;
		}
		if ((status & SPI_SR_UNDES) != 0)
		{
			++spiTxUnderruns;
		}

		// Wake up the SBC task
		dataReceived = true;
		TaskBase::GiveFromISR(sbcTaskHandle, NotifyIndices::SbcInterface);
	}
#endif
}

/*-----------------------------------------------------------------------------------*/

// Static data. Note, the startup code we use doesn't make any provision for initialising non-cached memory, other than to zero. So don't specify initial value here

#if SAME70
__nocache SpiTransferHeader DataTransfer::rxHeader;
__nocache SpiTransferHeader DataTransfer::txHeader;
__nocache uint32_t DataTransfer::rxResponse;
__nocache uint32_t DataTransfer::txResponse;
# if SUPPORTS_SBC_OVER_USB
__nocache UsbTransferHeader DataTransfer::usbRxHeader;
__nocache UsbTransferHeader DataTransfer::usbTxHeader;
# endif
#endif

DataTransfer::DataTransfer() noexcept : state(InternalTransferState::ExchangingData), lastTransferNumber(0), failedTransfers(0), checksumErrors(0),
#if SAME5x
	rxBuffer(nullptr), txBuffer(nullptr),
#endif
	rxPointer(0), txPointer(0), transportType(SbcTransportType::spi),
#if SUPPORTS_SBC_OVER_USB
	usbDevice(nullptr), usbDeviceIndex(0),
#endif
	packetId(0), offeredLinkCapabilities(0), activeLinkCapabilities(0), lastTxBuffer(nullptr), pendingTxPointer(0), pendingPacketId(0),
	lastTxValid(false), resending(false)
{
	rxResponse = SpiTransferResponse::Success;
	txResponse = SpiTransferResponse::Success;

	// Prepare RX header
	rxHeader.sequenceNumber = 0;

	// Prepare TX header
	txHeader.formatCode = SbcFormatCode;
	txHeader.protocolVersion = SbcProtocolVersion;
	txHeader.numPackets = 0;
	txHeader.sequenceNumber = 0;
}

void DataTransfer::Init() noexcept
{
	// Initialise transfer ready pin
	SetPinMode(SbcTfrReadyPin, OUTPUT_LOW);

	// Allocate buffers in SBC mode
#if HAS_LWIP_NETWORKING
	// We are going try allocating the transfer buffer memory from the PBUF pool.
	// In SAME70 builds we are relying on the PBUF pool size being large enough to accommodate both transfer buffers, because they must be in non-cached RAM.
	InitAllocationFromPbufPool();				// we are not using a wired Ethernet interface on the Duet so we can use the PBUF pool memory
	{
		void *const mem = AllocateFromPbufPool(SbcTransferBufferSize);
# if SAME70
		rxBuffer = (char *)mem;					// we MUST allocate from the PBUF pool because we need the memory to be non-cached
# else
		rxBuffer = (mem != nullptr) ? (char *)mem : (char *)new uint32_t[(SbcTransferBufferSize + 3)/4];
# endif
	}
	{
		void *const mem = AllocateFromPbufPool(SbcTransferBufferSize);
# if SAME70
		txBuffer = (char *)mem;
# else
		txBuffer = (mem != nullptr) ? (char *)mem : (char *)new uint32_t[(SbcTransferBufferSize + 3)/4];
# endif
	}
# if SAME70
	// The link capabilities are offered on the SAME70 only, whose SPI the SBC link census covers. The PBUF pool has room for a third buffer
	lastTxBuffer = (char *)AllocateFromPbufPool(SbcTransferBufferSize);
	offeredLinkCapabilities = SbcLinkPhaseGuard | SbcLinkExtendedHeader | ((lastTxBuffer != nullptr) ? SbcLinkSequenceGuard : 0);
# endif
#elif SAME70
# error Must allocate buffers from non-cached RAM
#else
	rxBuffer = (char *)new uint32_t[(SbcTransferBufferSize + 3)/4];
	txBuffer = (char *)new uint32_t[(SbcTransferBufferSize + 3)/4];
#endif

#if SAME5x
	// Initialize SPI
	for (Pin p : SbcSpiSercomPins)
	{
		SetPinFunction(p, SbcSpiSercomPinsMode);
	}

	SetDriveStrength(SbcSpiMisoPin, 3);
	Serial::EnableSercomClock(SbcSpiSercomNumber);
	spi_dma_disable();

	SbcSpiSercom->SPI.CTRLA.reg |= SERCOM_SPI_CTRLA_SWRST;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & SERCOM_SPI_SYNCBUSY_SWRST) { };
	SbcSpiSercom->SPI.CTRLA.reg = SERCOM_SPI_CTRLA_DIPO(3) | SERCOM_SPI_CTRLA_DOPO(0) | SERCOM_SPI_CTRLA_MODE(2);
	SbcSpiSercom->SPI.CTRLB.reg = SERCOM_SPI_CTRLB_RXEN | SERCOM_SPI_CTRLB_SSDE | SERCOM_SPI_CTRLB_PLOADEN;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & SERCOM_SPI_SYNCBUSY_MASK) { };
	SbcSpiSercom->SPI.CTRLC.reg = SERCOM_SPI_CTRLC_DATA32B;
	Serial::SetSercomVector(SbcSpiSercomNumber, nullptr, SbcSpiHandler, nullptr, nullptr, nullptr);
#else
	// Initialize SPI
	SetPinFunction(APIN_SBC_SPI_MOSI, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_MISO, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_SCK, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_SS0, SBCPinPeriphMode);
	SetDriveStrength(APIN_SBC_SPI_MISO, 3);

	spi_enable_clock(SBC_SPI);
	spi_disable(SBC_SPI);
#endif

	dataReceived = false;

#if false // if SAME70
	// This does not seem to change anything...
	// The XDMAC is master 4+5 and the SRAM is slave 0+1. Give the XDMAC the highest priority.
	matrix_set_slave_default_master_type(0, MATRIX_DEFMSTR_LAST_DEFAULT_MASTER);
	matrix_set_slave_priority(0, MATRIX_PRAS_M4PR(10));
	matrix_set_slave_priority(1, MATRIX_PRAS_M5PR(11));
	// Set the slave slot cycle limit.
	// If we leave it at the default value of 511 clock cycles, we get transmit underruns due to the HSMCI using the bus for too long.
	// A value of 8 seems to work. I haven't tried other values yet.
	matrix_set_slave_slot_cycle(0, 8);
	matrix_set_slave_slot_cycle(1, 8);
#endif
#if USE_DMAC
	pmc_enable_periph_clk(ID_DMAC);
	dmac_init(DMAC);
	dmac_set_priority_mode(DMAC, DMAC_PRIORITY_ROUND_ROBIN);
	dmac_enable(DMAC);

	// The DMAC is master 4 and the SRAM is slave 0. Give the DMAC the highest priority.
	matrix_set_slave_default_master_type(0, MATRIX_DEFMSTR_LAST_DEFAULT_MASTER);
	matrix_set_slave_priority(0, (3 << MATRIX_PRAS0_M4PR_Pos));
	// Set the slave slot cycle limit.
	// If we leave it at the default value of 511 clock cycles, we get transmit underruns due to the HSMCI using the bus for too long.
	// A value of 8 seems to work. I haven't tried other values yet.
	matrix_set_slave_slot_cycle(0, 8);
#endif
}

#if SUPPORTS_SBC_OVER_SPI

// Re-initialize SPI hardware after it was disabled for USB mode
void DataTransfer::ReinitSpi() noexcept
{
#if SAME5x
	for (Pin p : SbcSpiSercomPins)
	{
		SetPinFunction(p, SbcSpiSercomPinsMode);
	}

	Serial::EnableSercomClock(SbcSpiSercomNumber);
	spi_dma_disable();

	SbcSpiSercom->SPI.CTRLA.reg |= SERCOM_SPI_CTRLA_SWRST;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & SERCOM_SPI_SYNCBUSY_SWRST) { };
	SbcSpiSercom->SPI.CTRLA.reg = SERCOM_SPI_CTRLA_DIPO(3) | SERCOM_SPI_CTRLA_DOPO(0) | SERCOM_SPI_CTRLA_MODE(2);
	SbcSpiSercom->SPI.CTRLB.reg = SERCOM_SPI_CTRLB_RXEN | SERCOM_SPI_CTRLB_SSDE | SERCOM_SPI_CTRLB_PLOADEN;
	while (SbcSpiSercom->SPI.SYNCBUSY.reg & SERCOM_SPI_SYNCBUSY_MASK) { };
	SbcSpiSercom->SPI.CTRLC.reg = SERCOM_SPI_CTRLC_DATA32B;
#else
	SetPinFunction(APIN_SBC_SPI_MOSI, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_MISO, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_SCK, SBCPinPeriphMode);
	SetPinFunction(APIN_SBC_SPI_SS0, SBCPinPeriphMode);

	spi_enable_clock(SBC_SPI);
	spi_disable(SBC_SPI);
#endif

	dataReceived = false;
}

#endif // SUPPORTS_SBC_OVER_SPI

void DataTransfer::InitFromTask() noexcept
{
	sbcTaskHandle = TaskBase::GetCallerTaskHandle();
}

void DataTransfer::Diagnostics(const StringRef& reply) noexcept
{
#if SUPPORTS_SBC_OVER_USB
	if (transportType == SbcTransportType::usb)
	{
		reply.lcatf("Connected over USB (channel %u)", usbDeviceIndex);
	}
	else
#endif
	{
		reply.lcat("Connected over SPI");
		reply.lcatf("Transfer state: %d, failed transfers: %u, checksum errors: %u", (int)state, failedTransfers, checksumErrors);
		reply.lcatf("RX/TX seq numbers: %d/%d", (int)rxHeader.sequenceNumber, (int)txHeader.sequenceNumber);
		reply.lcatf("SPI underruns %u, overruns %u", spiTxUnderruns.load(), spiRxOverruns.load());
	}
}

const PacketHeader *DataTransfer::ReadPacket() noexcept
{
	size_t rxDataLength;
#if SUPPORTS_SBC_OVER_USB
	if (transportType == SbcTransportType::usb)
	{
		rxDataLength = usbRxHeader.dataLength;
	}
	else
#endif
	{
		rxDataLength = rxHeader.dataLength;
	}

	if (rxPointer + sizeof(PacketHeader) > rxDataLength)
	{
		return nullptr;
	}

	const PacketHeader *header = reinterpret_cast<const PacketHeader*>(rxBuffer + rxPointer);
	if (rxPointer + sizeof(PacketHeader) + header->length > rxDataLength)
	{
		return nullptr;						// the data of the packet doesn't fit in the rest of the transfer
	}
	rxPointer += sizeof(PacketHeader);
	return header;
}

const char *DataTransfer::ReadData(size_t dataLength) noexcept
{
	const char *data = rxBuffer + rxPointer;
	rxPointer += AddPadding(dataLength);
	return data;
}

template<typename T> const T *DataTransfer::ReadDataHeader() noexcept
{
	const T *header = reinterpret_cast<const T*>(rxBuffer + rxPointer);
	rxPointer += sizeof(T);
	return header;
}

bool DataTransfer::ReadBoolean() noexcept
{
	const BooleanHeader *header = ReadDataHeader<BooleanHeader>();
	return header->value;
}

void DataTransfer::ReadGetObjectModel(size_t packetLength, const StringRef &key, const StringRef &flags) noexcept
{
	// Read header
	const GetObjectModelHeader *header = ReadDataHeader<GetObjectModelHeader>();
	const size_t dataLength = (packetLength > sizeof(GetObjectModelHeader)) ? packetLength - sizeof(GetObjectModelHeader) : 0;
	const char *data = ReadData(dataLength);

	// Read key, as far as it lies within the packet
	const size_t keyLength = min<size_t>(header->keyLength, dataLength);
	key.copy(data, keyLength);
	data += keyLength;

	// Read flags, as far as they lie within the packet
	flags.copy(data, min<size_t>(header->flagsLength, dataLength - keyLength));
}


void DataTransfer::ReadPrintStartedInfo(size_t packetLength, const StringRef& filename, GCodeFileInfo& info) noexcept
{
	// Read header
	const PrintStartedHeader *header = ReadDataHeader<PrintStartedHeader>();
	info.Init();
	info.numFilaments = min<size_t>(header->numFilaments, ARRAY_SIZE(info.filamentNeeded));
	info.numLayers = header->numLayers;
	info.lastModifiedTime = header->lastModifiedTime;
	info.fileSize = header->fileSize;
	info.layerHeight = header->layerHeight;
	info.objectHeight = header->objectHeight;
	info.printTime = header->printTime;
	info.simulatedTime = header->simulatedTime;
	info.isValid = true;

	// Read filaments
	memset(info.filamentNeeded, 0, ARRAY_SIZE(info.filamentNeeded) * sizeof(float));
	const size_t dataLength = (packetLength > sizeof(PrintStartedHeader)) ? packetLength - sizeof(PrintStartedHeader) : 0;
	const char *data = ReadData(dataLength);
	const size_t filamentsInPacket = min<size_t>(header->numFilaments, dataLength / sizeof(float));
	info.numFilaments = min<size_t>(info.numFilaments, filamentsInPacket);
	memcpyf(info.filamentNeeded, reinterpret_cast<const float *>(data), info.numFilaments);
	data += filamentsInPacket * sizeof(float);
	size_t bytesLeft = dataLength - filamentsInPacket * sizeof(float);

	// Read file name, as far as it lies within the packet
	const size_t filenameLength = min<size_t>(header->filenameLength, bytesLeft);
	filename.copy(data, filenameLength);
	data += filenameLength;
	bytesLeft -= filenameLength;

	// Read generated by, as far as it lies within the packet
	info.generatedBy.copy(data, min<size_t>(header->generatedByLength, bytesLeft));
}

PrintStoppedReason DataTransfer::ReadPrintStoppedInfo() noexcept
{
	const PrintStoppedHeader *header = ReadDataHeader<PrintStoppedHeader>();
	return header->reason;
}

GCodeChannel DataTransfer::ReadMacroCompleteInfo(bool &error) noexcept
{
	const MacroCompleteHeader *header = ReadDataHeader<MacroCompleteHeader>();
	error = header->error;
	return GCodeChannel(header->channel);
}

GCodeChannel DataTransfer::ReadCodeChannel() noexcept
{
	const CodeChannelHeader *header = ReadDataHeader<CodeChannelHeader>();
	return GCodeChannel(header->channel);
}

GCodeChannel DataTransfer::ReadEvaluateExpression(size_t packetLength, const StringRef& expression) noexcept
{
	// Read header
	const CodeChannelHeader *header = ReadDataHeader<CodeChannelHeader>();

	// Read expression
	size_t expressionLength = (packetLength > sizeof(CodeChannelHeader)) ? packetLength - sizeof(CodeChannelHeader) : 0;
	const char *expressionData = ReadData(expressionLength);
	expression.copy(expressionData, expressionLength);

	return GCodeChannel(header->channel);
}

bool DataTransfer::ReadMessage(size_t packetLength, MessageType& type, OutputBuffer *buf) noexcept
{
	// Read header
	const MessageHeader *header = ReadDataHeader<MessageHeader>();
	type = header->messageType;

	// Read message data, as far as it lies within the packet, and check if the it could be fully read
	const size_t dataLength = (packetLength > sizeof(MessageHeader)) ? packetLength - sizeof(MessageHeader) : 0;
	const size_t messageLength = min<size_t>(header->length, dataLength);
	const char *messageData = ReadData(messageLength);
	return buf->copy(messageData, messageLength) == messageLength;
}

GCodeChannel DataTransfer::ReadSetVariable(bool& createVariable, const StringRef& varName, const StringRef& expression) noexcept
{
	// Read header
	const SetVariableHeader *header = ReadDataHeader<SetVariableHeader>();
	createVariable = header->createVariable;

	// Read variable name and expression
	const char *data = ReadData(header->variableLength + header->expressionLength);
	varName.copy(data, header->variableLength);
	expression.copy(data + header->variableLength, header->expressionLength);

	return GCodeChannel(header->channel);
}

GCodeChannel DataTransfer::ReadDeleteLocalVariable(const StringRef& varName) noexcept
{
	// Read header
	const DeleteLocalVariableHeader *header = ReadDataHeader<DeleteLocalVariableHeader>();

	// Read variable name
	const char *varNameData = ReadData(header->variableLength);
	varName.copy(varNameData, header->variableLength);

	return GCodeChannel(header->channel);
}

FileHandle DataTransfer::ReadOpenFileResult(FilePosition& fileLength) noexcept
{
	// Read header
	const OpenFileResult *header = ReadDataHeader<OpenFileResult>();

	// Read values
	fileLength = header->fileSize;
	return header->handle;
}

int DataTransfer::ReadFileData(size_t packetLength, char *buffer, size_t length) noexcept
{
	// Read header
	const FileDataHeader *header = ReadDataHeader<FileDataHeader>();
	const size_t dataLength = (packetLength > sizeof(FileDataHeader)) ? packetLength - sizeof(FileDataHeader) : 0;
	const int bytesInPacket = min<int>(header->bytesRead, dataLength);
	int bytesToRead = min<int>(bytesInPacket, length);

	// Read data content if applicable, as far as it lies within the packet
	if (bytesToRead > 0)
	{
		const char *fileData = ReadData(bytesInPacket);
		memcpy(buffer, fileData, bytesToRead);
	}
	return bytesToRead;
}

// Read a chunk of a directory listing. Returns the number of bytes copied into the buffer
size_t DataTransfer::ReadFileList(size_t packetLength, char *buffer, size_t length, bool& endOfList) noexcept
{
	// Read header
	const FileListHeader *header = ReadDataHeader<FileListHeader>();
	endOfList = header->endOfList;

	// Read entry data if applicable. The read pointer must be advanced even if we cannot use the data
	if (header->dataLength == 0)
	{
		return 0;
	}

	const size_t dataLength = (packetLength > sizeof(FileListHeader)) ? packetLength - sizeof(FileListHeader) : 0;
	if (header->dataLength > dataLength)
	{
		// The entry data doesn't fit in the packet, so the two sides disagree about the format as below
		(void)ReadData(dataLength);
		endOfList = true;
		return 0;
	}

	const char *listData = ReadData(header->dataLength);
	if (header->dataLength > length)
	{
		// DSF is told how much room we have, so this means the two sides disagree about the format
		endOfList = true;
		return 0;
	}

	memcpy(buffer, listData, header->dataLength);
	return header->dataLength;
}

GCodeChannel DataTransfer::ReadSetLastCodeResult(GCodeResult& result) noexcept
{
	// Read header
	const SetLastCodeResultHeader *header = ReadDataHeader<SetLastCodeResultHeader>();

	// Read values
	result = header->result;
	return GCodeChannel(header->channel);
}

void DataTransfer::ReadObjectModelKeyChanged(size_t packetLength, const StringRef& key) noexcept
{
	// Read header
	const StringHeader *header = ReadDataHeader<StringHeader>();

	// Read key
	const size_t keyLength = (packetLength > sizeof(StringHeader)) ? packetLength - sizeof(StringHeader) : 0;
	key.copy(ReadData(keyLength), min<size_t>(header->length, keyLength));
}

static inline bool IsExtendedSequenceNumber(uint16_t sequenceNumber) noexcept
{
	return (sequenceNumber >> SbcExtendedCounterBits) == SbcExtendedActiveStatus;
}

void DataTransfer::ActivateLinkCapabilities(uint32_t requested) noexcept
{
	requested &= offeredLinkCapabilities;
	if (IsLinkCapabilityActive(SbcLinkExtendedHeader) && (requested & SbcLinkExtendedHeader) == 0)
	{
		// Leave the extended link like a connection reset does
		txHeader.sequenceNumber &= SbcExtendedCounterMask;
	}
	activeLinkCapabilities = requested;
}

// Get the distance from the last transfer number to a received one: 1 for the next transfer, 0 for a repeated one, 2 if one is missing,
// -1 if the SBC has left the extended link. The SBC switches to the extended link one transfer after us, so both formats are accepted
int DataTransfer::SequenceDistance(uint16_t received) const noexcept
{
	if (IsLinkCapabilityActive(SbcLinkExtendedHeader))
	{
		if (IsExtendedSequenceNumber(received))
		{
			return (received - lastTransferNumber) & SbcExtendedCounterMask;
		}
		if (IsExtendedSequenceNumber(lastTransferNumber))
		{
			return -1;
		}
	}
	return (uint16_t)(received - lastTransferNumber);
}

uint32_t DataTransfer::EncodeResponse(uint32_t response) const noexcept
{
	if (IsLinkCapabilityActive(SbcLinkExtendedHeader))
	{
		for (const SbcExtendedResponseCode& code : SbcExtendedResponseCodes)
		{
			if (code.regular == response)
			{
				return code.extended;
			}
		}
	}
	return response;
}

// Get the regular code of a received word, which may be an extended code with bit errors, or the word itself if it is no extended code
uint32_t DataTransfer::DecodeResponse(uint32_t word) const noexcept
{
	// While we are not connected, e.g. after a restart, the SBC may still send the extended codes of its previous connection
	if (IsLinkCapabilityActive(SbcLinkExtendedHeader) || !reprap.GetSbcInterface().IsConnected())
	{
		for (const SbcExtendedResponseCode& code : SbcExtendedResponseCodes)
		{
			if ((unsigned int)__builtin_popcount(word ^ code.extended) <= SbcExtendedCorrectableBits)
			{
				return code.regular;
			}
		}
	}
	return word;
}

// Deal with the SBC being in another phase than we are, as far as what we received shows it. Return true if we went back to the phase of the SBC
bool DataTransfer::GuardPhase() noexcept
{
	if (!IsLinkCapabilityActive(SbcLinkPhaseGuard))
	{
		return false;
	}

	// In a response state, the start of a header means that the SBC is in the header phase. Only 4 bytes of it arrived, so ask for it again
	if (state == InternalTransferState::ExchangingHeaderResponse || state == InternalTransferState::ExchangingDataResponse)
	{
		Cache::InvalidateAfterDMAReceive(&rxResponse, sizeof(rxResponse));
		if ((rxResponse & 0xFF) == SbcFormatCode)
		{
			ExchangeResponse(SpiTransferResponse::BadHeaderChecksum);
			state = InternalTransferState::ExchangingHeaderResponse;
			return true;
		}
	}

	// In the data phase, a valid header means that the SBC did not get the Success of the header response. It got data instead of a header, so ask for it again
	if (state == InternalTransferState::ExchangingData)
	{
		Cache::InvalidateAfterDMAReceive(rxBuffer, sizeof(SpiTransferHeader));
		const SpiTransferHeader *const header = reinterpret_cast<const SpiTransferHeader *>(rxBuffer);
		if (header->formatCode == SbcFormatCode && header->crcHeader == CalcCRC32(rxBuffer, sizeof(SpiTransferHeader) - sizeof(uint32_t)))
		{
			rxHeader = *header;
			ExchangeResponse(SpiTransferResponse::BadHeaderChecksum);
			state = InternalTransferState::ExchangingHeaderResponse;
			return true;
		}
	}
	return false;
}

// Deal with the SBC repeating the last completed transfer. Return true if we asked for the headers to be exchanged again
bool DataTransfer::GuardSequence() noexcept
{
	if (!IsLinkCapabilityActive(SbcLinkSequenceGuard))
	{
		return false;
	}

	// The SBC repeats the transfer we completed last, so it did not complete it. Send that transfer again before the current one
	if (!resending && lastTxValid && SequenceDistance(rxHeader.sequenceNumber) == 0)
	{
		pendingTxHeader = txHeader;
		pendingTxPointer = txPointer;
		pendingPacketId = packetId;
		txHeader = lastTxHeader;
		std::swap(txBuffer, lastTxBuffer);
		txPointer = lastTxHeader.dataLength;
		resending = true;

		// Make both sides exchange the headers again
		ExchangeResponse(SpiTransferResponse::BadHeaderChecksum);
		return true;
	}
	return false;
}

// Called when a transfer has been completed. Return true if it was the last transfer sent again, in which case the transfer that waited has been started
bool DataTransfer::CompleteGuardedTransfer() noexcept
{
	if (resending)
	{
		// The SBC has completed the transfer it missed. Its data was processed already, so carry on with the transfer that waited
		txHeader = pendingTxHeader;
		std::swap(txBuffer, lastTxBuffer);
		txPointer = pendingTxPointer;
		packetId = pendingPacketId;
		resending = false;
		ExchangeHeader();
		return true;
	}

	if (IsLinkCapabilityActive(SbcLinkSequenceGuard))
	{
		// Keep this transfer so that it can be sent again
		lastTxHeader = txHeader;
		std::swap(txBuffer, lastTxBuffer);
		lastTxValid = true;
	}
	return false;
}
void DataTransfer::ExchangeHeader() noexcept
{
	Cache::FlushBeforeDMASend(&txHeader, sizeof(txHeader));
	state = InternalTransferState::ExchangingHeader;
	setup_spi(&rxHeader, &txHeader, sizeof(SpiTransferHeader));
}

void DataTransfer::ExchangeResponse(uint32_t response) noexcept
{
	txResponse = EncodeResponse(response);
	Cache::FlushBeforeDMASend(&txResponse, sizeof(txResponse));
	state = (state == InternalTransferState::ExchangingHeader) ? InternalTransferState::ExchangingHeaderResponse : InternalTransferState::ExchangingDataResponse;
	setup_spi(&rxResponse, &txResponse, sizeof(uint32_t));
}

void DataTransfer::ExchangeData() noexcept
{
	Cache::FlushBeforeDMASend(txBuffer, txHeader.dataLength);
	size_t bytesToExchange = max<size_t>(rxHeader.dataLength, txHeader.dataLength);
	state = InternalTransferState::ExchangingData;
	setup_spi(rxBuffer, txBuffer, bytesToExchange);
}

void DataTransfer::RestartTransfer(bool ownRequest) noexcept
{
	if (reprap.Debug(Module::SbcInterface))
	{
		debugPrintf(ownRequest ? "Resetting transfer\n" : "Resetting transfer due to Sbc request\n");
	}

	failedTransfers++;
	if (ownRequest)
	{
		if (rxHeader.dataLength > 0 || txPointer > 0)
		{
			// Transfer bad data response and restart the transfer
			txResponse = EncodeResponse(SpiTransferResponse::BadResponse);
			Cache::FlushBeforeDMASend(&txResponse, sizeof(txResponse));
			state = InternalTransferState::Resetting;
			setup_spi(&rxResponse, &txResponse, sizeof(uint32_t));
		}
		else
		{
			// No data was transferred so we are still in sync. Continue with the next transfer
			lastTransferNumber = (IsExtendedSequenceNumber(rxHeader.sequenceNumber))
									? (SbcExtendedActiveStatus << SbcExtendedCounterBits) | ((rxHeader.sequenceNumber - 1) & SbcExtendedCounterMask)
									: rxHeader.sequenceNumber - 1;
			ExchangeHeader();
		}
	}
	else
	{
		if (state != InternalTransferState::ExchangingHeader)
		{
			// SBC wants to restart the transfer
			ExchangeHeader();
		}
		else
		{
			// Last data response exchange failed, try to perform it again
			ExchangeResponse(SpiTransferResponse::Success);
			state = InternalTransferState::ExchangingDataResponseRetry;
		}
	}
}

TransferState DataTransfer::DoTransfer() noexcept
{
#if SUPPORTS_SBC_OVER_USB
	if (transportType == SbcTransportType::usb)
	{
		return DoTransferUsb();
	}
#endif

	if (dataReceived)
	{
#if SAME5x
		if (SbcSpiSercom->SPI.STATUS.bit.BUFOVF)
		{
			++spiRxOverruns;
		}
		disable_spi();
#else
		// Wait for the current XDMA transfer to finish. Relying on the XDMAC IRQ for this is does not work well...
		if (!spi_dma_check_rx_complete())
		{
			return TransferState::finishingTransfer;
		}
#endif

		// Transfer has finished
		dataReceived = false;

		if (IsLinkCapabilityActive(SbcLinkExtendedHeader) && state != InternalTransferState::ExchangingHeader && state != InternalTransferState::ExchangingData)
		{
			// Responses have been exchanged. Replace the codes of the extended link by the regular ones
			Cache::InvalidateAfterDMAReceive(&rxResponse, sizeof(rxResponse));
			rxResponse = DecodeResponse(rxResponse);
			txResponse = DecodeResponse(txResponse);
		}

		if (GuardPhase())
		{
			return TransferState::doingPartialTransfer;
		}

		switch (state)
		{
		case InternalTransferState::ExchangingHeader:
		{
			// (1) Exchanged transfer headers
			Cache::InvalidateAfterDMAReceive(&rxHeader, sizeof(rxHeader));
			const uint32_t headerResponse = DecodeResponse(*reinterpret_cast<const uint32_t*>(&rxHeader));
			if (headerResponse == SpiTransferResponse::BadResponse)
			{
				// SBC received a bad response code. We must have been happy if we got here, else RRF would have complained
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Retrying data response exchange\n");
				}
				RestartTransfer(false);
				break;
			}

			const uint32_t checksum = CalcCRC32(reinterpret_cast<const char *>(&rxHeader), sizeof(SpiTransferHeader) - sizeof(uint32_t));
			if (rxHeader.crcHeader != checksum)
			{
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Bad header CRC (expected %08" PRIx32 ", got %08" PRIx32 ")\n", rxHeader.crcHeader, checksum);
				}
				ExchangeResponse(SpiTransferResponse::BadHeaderChecksum);
				break;
			}

			if (rxHeader.formatCode != SbcFormatCode)
			{
				ExchangeResponse(SpiTransferResponse::BadFormat);
				break;
			}
			if (rxHeader.protocolVersion != SbcProtocolVersion)
			{
				ExchangeResponse(SpiTransferResponse::BadProtocolVersion);
				break;
			}
			if (rxHeader.dataLength > SbcTransferBufferSize)
			{
				ExchangeResponse(SpiTransferResponse::BadDataLength);
				break;
			}
			if (IsLinkCapabilityActive(SbcLinkExtendedHeader) && SequenceDistance(rxHeader.sequenceNumber) < 0)
			{
				// The SBC has left the extended link, which only a restart or a connection reset does. Leave it as well so that the SBC
				// understands the responses. The sequence number does not follow ours, so the connection is reset when this transfer ends
				activeLinkCapabilities = 0;
				lastTxValid = false;
			}
			if (GuardSequence())
			{
				break;
			}

			ExchangeResponse(SpiTransferResponse::Success);
			break;
		}

		case InternalTransferState::ExchangingHeaderResponse:
			// (2) Exchanged response to transfer header
			Cache::InvalidateAfterDMAReceive(&rxResponse, sizeof(rxResponse));
			if (rxResponse == SpiTransferResponse::Success && txResponse == SpiTransferResponse::Success)
			{
				if (reprap.UsingSbcInterface() && (rxHeader.dataLength != 0 || txHeader.dataLength != 0))
				{
					// Perform the actual data transfer
					ExchangeData();
				}
				else
				{
					// Everything OK
					if (CompleteGuardedTransfer())
					{
						return TransferState::doingFullTransfer;
					}
					rxPointer = txPointer = 0;
					packetId = 0;
					state = InternalTransferState::ProcessingData;
					return IsConnectionReset() ? TransferState::connectionReset : TransferState::finished;
				}
			}
			else if (rxResponse == SpiTransferResponse::BadHeaderChecksum || txResponse == SpiTransferResponse::BadHeaderChecksum)
			{
				// Failed to exchange header, restart the full transfer
				checksumErrors++;
				ExchangeHeader();
			}
			else
			{
				// Restart the full transfer
				RestartTransfer(rxResponse != SpiTransferResponse::BadResponse);
			}
			break;

		case InternalTransferState::ExchangingData:
		{
			// (3) Exchanged data
			Cache::InvalidateAfterDMAReceive(rxBuffer, rxHeader.dataLength);
			if (*reinterpret_cast<uint32_t*>(rxBuffer) == SpiTransferResponse::BadResponse)
			{
				RestartTransfer(false);
				break;
			}

			const uint32_t checksum = CalcCRC32(rxBuffer, rxHeader.dataLength);
			if (rxHeader.crcData != checksum)
			{
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Bad data CRC (expected %08" PRIx32 ", got %08" PRIx32 ")\n", rxHeader.crcData, checksum);
				}
				ExchangeResponse(SpiTransferResponse::BadDataChecksum);
				break;
			}

			ExchangeResponse(SpiTransferResponse::Success);
			break;
		}

		case InternalTransferState::ExchangingDataResponse:
			// (4a) Exchanged response to data transfer
			Cache::InvalidateAfterDMAReceive(&rxResponse, sizeof(rxResponse));
			if (rxResponse == SpiTransferResponse::Success && txResponse == SpiTransferResponse::Success)
			{
				// Everything OK
				if (CompleteGuardedTransfer())
				{
					return TransferState::doingFullTransfer;
				}
				rxPointer = txPointer = 0;
				packetId = 0;
				state = InternalTransferState::ProcessingData;
				return IsConnectionReset() ? TransferState::connectionReset : TransferState::finished;
			}

			if (rxResponse == SpiTransferResponse::BadDataChecksum || txResponse == SpiTransferResponse::BadDataChecksum)
			{
				// Resend the data if a checksum error occurred
				checksumErrors++;
				ExchangeData();
			}
			else if (rxResponse == SpiTransferResponse::BadResponse)
			{
				// Restart the full transfer
				RestartTransfer(false);
			}
			else
			{
				// Restart the data response transfer
				RestartTransfer(true);
				state = InternalTransferState::ResettingDataResponse;
			}
			break;

		case InternalTransferState::ExchangingDataResponseRetry:
			// (4b) Exchanged response to data transfer when new transfer is being started (fallback on bad response)
			Cache::InvalidateAfterDMAReceive(&rxResponse, sizeof(rxResponse));
			if (rxResponse == SpiTransferResponse::Success && txResponse == SpiTransferResponse::Success)
			{
				// Retry succeeded
				ExchangeHeader();
			}
			else if ((rxResponse & 0xFF) == SbcFormatCode)
			{
				// The SBC restarted the full transfer and sent a new header instead of a data response.
				// Most of that header was lost, so report a bad header checksum to make the SBC send it again
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Received header instead of data response retry\n");
				}
				ExchangeResponse(SpiTransferResponse::BadHeaderChecksum);
				state = InternalTransferState::ExchangingHeaderResponse;
			}
			else
			{
				// Retry failed, reset the connection
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Data response retry failed (sent %08" PRIx32 ", got %08" PRIx32 ")\n", txResponse, rxResponse);
				}
				return TransferState::connectionReset;
			}
			break;

		case InternalTransferState::Resetting:
			// Transmitted bad response, attempt to restart the connection
			ExchangeHeader();
			break;

		case InternalTransferState::ResettingDataResponse:
			// Transmitted bad response after data response exchange, attempt to restart the data response exchange
			ExchangeResponse(SpiTransferResponse::Success);
			break;

		default:
			// Should never get here. If we do, this probably means that StartNextTransfer has not been called
			ExchangeHeader();
			REPORT_INTERNAL_ERROR;
			break;
		}
	}
	return (state == InternalTransferState::ExchangingHeader) ? TransferState::doingFullTransfer : TransferState::doingPartialTransfer;
}

#if SUPPORTS_SBC_OVER_USB

void DataTransfer::SwitchToUsb(SerialCDC *dev, unsigned int devIndex) noexcept
{
	disable_spi();
	transportType = SbcTransportType::usb;
	usbDevice = dev;
	usbDeviceIndex = devIndex;
	rxPointer = txPointer = 0;
	packetId = 0;
	memset(&usbRxHeader, 0, sizeof(usbRxHeader));
	memset(&usbTxHeader, 0, sizeof(usbTxHeader));
}

static constexpr uint32_t UsbTimeoutMs = SbcConnectionTimeout;		// must be long enough for DSF to process between transfers

TransferState DataTransfer::DoTransferUsb() noexcept
{
	// USB uses request-response protocol with zero-copy direct endpoint access
	// BeginDirectMode was called during SBC activation, so we use readDirect/writeDirect
	// DSF writes first, RRF reads then responds

	// 1) Read DSF's header (wait for DSF to initiate the transfer)
	const size_t hdrBytes = usbDevice->readDirect(reinterpret_cast<uint8_t *>(&usbRxHeader), sizeof(UsbTransferHeader), UsbTimeoutMs);
	if (hdrBytes != sizeof(UsbTransferHeader))
	{
		if (reprap.Debug(Module::SbcInterface))
		{
			debugPrintf("USB: readDirect header got %u bytes\n", (unsigned)hdrBytes);
		}
		return TransferState::connectionTimeout;
	}

	// 2) Write our header in response
	usbTxHeader.numPackets = packetId;
	usbTxHeader.dataLength = (uint16_t)txPointer;
	if (!usbDevice->writeDirect(reinterpret_cast<const uint8_t *>(&usbTxHeader), sizeof(UsbTransferHeader), UsbTimeoutMs))
	{
		return TransferState::connectionTimeout;
	}

	// Validate data length
	if (usbRxHeader.dataLength > SbcTransferBufferSize)
	{
		return TransferState::connectionReset;
	}

	// 3) Read DSF's data body (DSF writes first)
	if (usbRxHeader.dataLength > 0)
	{
		if (usbDevice->readDirect(reinterpret_cast<uint8_t *>(rxBuffer), usbRxHeader.dataLength, UsbTimeoutMs) != usbRxHeader.dataLength)
		{
			return TransferState::connectionTimeout;
		}
	}

	// 4) Write our data body in response
	if (txPointer > 0)
	{
		if (!usbDevice->writeDirect(reinterpret_cast<const uint8_t *>(txBuffer), txPointer, UsbTimeoutMs))
		{
			return TransferState::connectionTimeout;
		}
	}

	// Reset pointers for next transfer
	rxPointer = txPointer = 0;
	packetId = 0;
	return TransferState::finished;
}

#endif // SUPPORTS_SBC_OVER_USB

void DataTransfer::StartNextTransfer() noexcept
{
#if SUPPORTS_SBC_OVER_USB
	if (transportType == SbcTransportType::usb)
	{
		// USB: only reset rxPointer. txPointer/packetId are set by ExchangeData
		// and must be preserved until DoTransferUsb sends them
		// DoTransferUsb resets txPointer/packetId after sending
		rxPointer = 0;
		return;
	}
#endif

	lastTransferNumber = rxHeader.sequenceNumber;

	// Reset RX transfer header
	rxHeader.formatCode = InvalidFormatCode;
	rxHeader.numPackets = 0;
	rxHeader.protocolVersion = 0;
	rxHeader.dataLength = 0;
	rxHeader.crcData = 0;
	rxHeader.crcHeader = 0;

	// Set up TX transfer header
	txHeader.numPackets = packetId;
	txHeader.sequenceNumber = (IsLinkCapabilityActive(SbcLinkExtendedHeader))
								? (SbcExtendedActiveStatus << SbcExtendedCounterBits) | ((txHeader.sequenceNumber + 1) & SbcExtendedCounterMask)
								: txHeader.sequenceNumber + 1;
	txHeader.dataLength = txPointer;
	txHeader.crcData = CalcCRC32(txBuffer, txPointer);
	txHeader.crcHeader = CalcCRC32(reinterpret_cast<const char *>(&txHeader), sizeof(SpiTransferHeader) - sizeof(uint32_t));

	// Begin SPI transfer
	ExchangeHeader();
}

void DataTransfer::ResetConnection(bool fullReset) noexcept
{
#if SUPPORTS_SBC_OVER_USB
	if (transportType == SbcTransportType::usb)
	{
		usbDevice = nullptr;
		rxPointer = txPointer = 0;
		packetId = 0;

# if SUPPORTS_SBC_OVER_SPI
		// Fall back to SPI: re-initialize the hardware that was disabled by SwitchToUsb()
		transportType = SbcTransportType::spi;
		ReinitSpi();
# else
		// USB-only board: just reset and wait for a new M576.1.
		// A failed transfer may have already read a legitimate new header before the body
		// exchange failed, so usbRxHeader can still claim packets that rxBuffer never received
		usbRxHeader.numPackets = 0;
		usbRxHeader.dataLength = 0;
		return;
# endif
	}
#endif

	// Clear the remaining data to send
	disable_spi();
	dataReceived = false;
	rxPointer = txPointer = 0;
	packetId = 0;

	// The link capabilities end with the connection. Numbering from the counter on gives status 0, which tells the SBC that we left the extended link
	if (IsLinkCapabilityActive(SbcLinkExtendedHeader))
	{
		txHeader.sequenceNumber &= SbcExtendedCounterMask;
	}
	activeLinkCapabilities = 0;
	lastTxValid = resending = false;

	// Reset the TfrRdy pin level and the seq numbers only if no communication is taking place
	if (fullReset)
	{
		transferReadyHigh = false;
		lastTransferNumber = rxHeader.sequenceNumber = txHeader.sequenceNumber = 0;
	}

	// Kick off a new transfer
	StartNextTransfer();
}

bool DataTransfer::WriteObjectModel(OutputBuffer *data) noexcept
{
	// Try to write the packet header. This packet type cannot deal with truncated messages
	const size_t dataLength = (data != nullptr) ? data->Length() : 0;
	if (!CanWritePacket(sizeof(StringHeader) + dataLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::ObjectModel, sizeof(StringHeader) + dataLength);

	// Write header
	StringHeader *header = WriteDataHeader<StringHeader>();
	header->length = dataLength;
	header->padding = 0;

	// Write data
	while (data != nullptr)
	{
		WriteData(data->UnreadData(), data->BytesLeft());
		data = OutputBuffer::Release(data);
	}
	return true;
}

bool DataTransfer::WriteCodeBufferUpdate(uint16_t bufferSpace) noexcept
{
	if (!CanWritePacket(sizeof(CodeBufferUpdateHeader)))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::CodeBufferUpdate, sizeof(CodeBufferUpdateHeader));

	// Write header
	CodeBufferUpdateHeader *header = WriteDataHeader<CodeBufferUpdateHeader>();
	header->bufferSpace = bufferSpace;
	header->padding = 0;
	return true;
}

bool DataTransfer::WriteCodeReply(MessageType type, OutputBuffer *&response) noexcept
{
	// Try to write the packet header. This packet type can deal with truncated messages
	const size_t minBytesToWrite = min<size_t>(16, (response == nullptr) ? 0 : response->Length());
	if (!CanWritePacket(sizeof(MessageHeader) + minBytesToWrite))
	{
		// Not enough space left
		return false;
	}

	// Write packet header. The reply of a code carries the channel epoch of that code in its message type, which goes into the tag
	const uint16_t tag = ((type & CodeReplyEpochFlag) != 0) ? ChannelEpochTagged | (((uint32_t)type & CodeReplyEpochMask) >> CodeReplyEpochShift) : 0;
	PacketHeader *header = WritePacketHeader(FirmwareRequest::Message, 0, tag);

	// Write code reply header
	MessageHeader *replyHeader = WriteDataHeader<MessageHeader>();
	replyHeader->messageType = (MessageType)(type & ~(CodeReplyEpochFlag | CodeReplyEpochMask));
	replyHeader->padding = 0;

	// Write code reply
	size_t bytesWritten = 0;
	if (response != nullptr)
	{
		size_t bytesToCopy;
		do
		{
			bytesToCopy = min<size_t>(FreeTxSpace(), response->BytesLeft());
			if (bytesToCopy == 0)
			{
				break;
			}

			WriteData(response->UnreadData(), bytesToCopy);
			bytesWritten += bytesToCopy;

			response->Taken(bytesToCopy);
			if (response->BytesLeft() == 0)
			{
				response = OutputBuffer::Release(response);
			}
		}
		while (response != nullptr);

		if (response != nullptr)
		{
			// There is more to come...
			replyHeader->messageType = (MessageType)(replyHeader->messageType | PushFlag);
		}
	}

	// Finish the packet
	replyHeader->length = bytesWritten;
	header->length = sizeof(MessageHeader) + bytesWritten;
	return true;
}

bool DataTransfer::WriteMacroRequest(GCodeChannel channel, const char *filename, bool fromCode, uint16_t tag) noexcept
{
	size_t filenameLength = strlen(filename);
	if (!CanWritePacket(sizeof(ExecuteMacroHeader) + filenameLength))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::ExecuteMacro, sizeof(ExecuteMacroHeader) + filenameLength, tag);

	// Write header
	ExecuteMacroHeader *header = WriteDataHeader<ExecuteMacroHeader>();
	header->channel = channel.RawValue();
	header->dummy = 0;
	header->fromCode = fromCode;
	header->length = filenameLength;

	// Write filename
	WriteData(filename, filenameLength);
	return true;
}

bool DataTransfer::WriteAbortFileRequest(GCodeChannel channel, bool abortAll, bool jobCancelled, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(AbortFileHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::AbortFile, sizeof(AbortFileHeader), tag);

	// Write header
	AbortFileHeader *header = WriteDataHeader<AbortFileHeader>();
	header->channel = channel.RawValue();
	header->abortAll = abortAll;
	header->jobCancelled = jobCancelled;
	header->padding = 0;
	return true;
}

bool DataTransfer::WriteMacroFileClosed(GCodeChannel channel, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(CodeChannelHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::MacroFileClosed, sizeof(CodeChannelHeader), tag);

	// Write header
	CodeChannelHeader *header = WriteDataHeader<CodeChannelHeader>();
	header->channel = channel.RawValue();
	header->paddingA = 0;
	header->paddingB = 0;
	return true;
}

bool DataTransfer::WritePrintPaused(FilePosition position, FilePosition position2, PrintPausedReason reason, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(PrintPausedHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::PrintPaused, sizeof(PrintPausedHeader), tag);

	// Write header
	PrintPausedHeader *header = WriteDataHeader<PrintPausedHeader>();
	header->filePosition = position;
	header->filePosition2 = position2;
	header->pauseReason = reason;
	header->paddingA = 0;
	header->paddingB = 0;
	return true;
}

bool DataTransfer::WriteLocked(GCodeChannel channel, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(CodeChannelHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::Locked, sizeof(CodeChannelHeader), tag);

	// Write header
	CodeChannelHeader * const header = WriteDataHeader<CodeChannelHeader>();
	header->channel = channel.ToBaseType();
	header->paddingA = 0;
	header->paddingB = 0;
	return true;
}

bool DataTransfer::WriteEvaluationResult(GCodeChannel channel, const char *expression, const ExpressionValue& value, uint16_t tag) noexcept
{
	// Calculate payload length
	const size_t expressionLength = strlen(expression);
	size_t payloadLength;
	String<StringLength50> rslt;
	switch (value.GetType())
	{
	case TypeCode::None:
	case TypeCode::Bool_tc:
	case TypeCode::DriverId_tc:
	case TypeCode::Uint32:
	case TypeCode::Int32:
	case TypeCode::Char:
	case TypeCode::Bitmap16:
	case TypeCode::Bitmap32:
		payloadLength = expressionLength;
		break;
	case TypeCode::Float:
		payloadLength = expressionLength + sizeof(uint8_t);
		break;
	case TypeCode::Uint64:
#if SUPPORT_BITMAP64
	case TypeCode::Bitmap64:
#endif
		payloadLength = AddPadding(expressionLength) + sizeof(uint64_t);
		break;
	case TypeCode::CString:
		payloadLength = expressionLength + strlen(value.sVal);
		break;
	case TypeCode::IPAddress_tc:
	case TypeCode::MacAddress_tc:
	case TypeCode::DateTime_tc:
	case TypeCode::Port_tc:
	case TypeCode::UniqueId_tc:
#if SUPPORT_CAN_EXPANSION
	case TypeCode::CanExpansionBoardDetails:
#endif
		// All these types are represented as strings
		value.AppendAsString(rslt.GetRef());
		payloadLength = expressionLength + rslt.strlen();
		break;
	case TypeCode::HeapString:
		payloadLength = expressionLength + value.shVal.GetLength();
		break;
	default:
		rslt.printf("unsupported type code %d", (int)value.type);
		payloadLength = expressionLength + rslt.strlen();
		break;
	}

	// Check if it fits
	if (!CanWritePacket(sizeof(EvaluationResultHeader) + payloadLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::EvaluationResult, sizeof(EvaluationResultHeader) + payloadLength, tag);

	// Write partial header
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->expressionLength = expressionLength;

	// Write precision in case of float values
	if (value.GetType() == TypeCode::Float)
	{
		uint8_t numDigits = value.param;
		WriteData(reinterpret_cast<const char *>(&numDigits), sizeof(uint8_t));
	}

	// Write expression
	WriteData(expression, expressionLength);

	// Write data type and expression value
	switch (value.GetType())
	{
	case TypeCode::None:
		header->dataType = DataType::Null;
		header->intValue = 0;
		break;
	case TypeCode::Bool_tc:
		header->dataType = DataType::Boolean;
		header->intValue = value.bVal ? 1 : 0;
		break;
	case TypeCode::Char:
		header->dataType = DataType::Char;
		header->intValue = value.cVal;
		break;
	case TypeCode::CString:
		header->dataType = DataType::String;
		header->intValue = strlen(value.sVal);
		WriteData(value.sVal, header->intValue);
		break;
	case TypeCode::DriverId_tc:
		header->dataType = DataType::DriverId_dt;
		header->uintValue = (value.param << 16) | value.uVal;
		break;
	case TypeCode::Uint32:
		header->dataType = DataType::UInt;
		header->uintValue = value.uVal;
		break;
	case TypeCode::Float:
		header->dataType = DataType::FloatWithDigits;
		header->floatValue = value.fVal;
		break;
	case TypeCode::Int32:
		header->dataType = DataType::Int;
		header->intValue = value.iVal;
		break;
	case TypeCode::Uint64:
	{
		header->dataType = DataType::ULong;
		header->intValue = 0;
		txPointer = AddPadding(txPointer);		// add padding to remain on a 4-byte boundary
		uint64_t ulVal = value.Get56BitValue();
		WriteData(reinterpret_cast<const char *>(&ulVal), sizeof(uint64_t));
		break;
	}
	case TypeCode::Bitmap16:
		header->dataType = DataType::Bitmap16;
		header->intValue = value.uVal;
		break;
	case TypeCode::Bitmap32:
		header->dataType = DataType::Bitmap32;
		header->uintValue = value.uVal;
		break;
#if SUPPORT_BITMAP64
	case TypeCode::Bitmap64:
	{
		header->dataType = DataType::Bitmap64;
		header->uintValue = 0;
		txPointer = AddPadding(txPointer);		// add padding to remain on a 4-byte boundary
		uint64_t ulVal = value.Get56BitValue();
		WriteData(reinterpret_cast<const char *>(&ulVal), sizeof(uint64_t));
		break;
	}
#endif
	case TypeCode::HeapString:
		header->dataType = DataType::String;
		header->intValue = value.shVal.GetLength();
		WriteData(value.shVal.Get().Ptr(), header->intValue);
		break;
	case TypeCode::DateTime_tc:
	case TypeCode::MacAddress_tc:
	case TypeCode::IPAddress_tc:
	case TypeCode::Port_tc:
	case TypeCode::UniqueId_tc:
	default:
		// We have already converted the value to a string in 'rslt'
		header->dataType = (value.GetType() == TypeCode::DateTime_tc) ? DataType::DateTime : DataType::String;
		header->intValue = rslt.strlen();
		WriteData(rslt.c_str(), rslt.strlen());
		break;
	}
	return true;
}

bool DataTransfer::WriteEvaluationResult(GCodeChannel channel, const char *expression, OutputBuffer *json, uint16_t tag) noexcept
{
	// Check if we can write the JSON result
	const size_t expressionLength = strlen(expression);
	if (!CanWritePacket(sizeof(EvaluationResultHeader) + expressionLength + json->Length()))
	{
		OutputBuffer::ReleaseAll(json);
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::EvaluationResult, sizeof(EvaluationResultHeader) + expressionLength + json->Length(), tag);

	// Write partial header
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->expressionLength = expressionLength;

	// Write expression
	WriteData(expression, expressionLength);

	// Write JSON
	header->dataType = DataType::Expression;
	header->intValue = json->Length();
	while (json != nullptr)
	{
		WriteData(json->Data(), json->DataLength());
		json = OutputBuffer::Release(json);
	}
	return true;
}

bool DataTransfer::WriteEvaluationError(GCodeChannel channel, const char *expression, const char *errorMessage, uint16_t tag) noexcept
{
	// Check if it fits
	size_t expressionLength = strlen(expression), errorLength = strlen(errorMessage);
	if (!CanWritePacket(sizeof(EvaluationResultHeader) + expressionLength + errorLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::EvaluationResult, sizeof(EvaluationResultHeader) + expressionLength + errorLength, tag);

	// Write partial header
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->dataType = DataType::Expression;
	header->expressionLength = expressionLength;
	header->intValue = errorLength;

	// Write expression and error message
	WriteData(expression, expressionLength);
	WriteData(errorMessage, errorLength);
	return true;
}

bool DataTransfer::WriteDoCode(GCodeChannel channel, const char *code, size_t length, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(DoCodeHeader) + length))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::DoCode, sizeof(DoCodeHeader) + length, tag);

	// Write header
	DoCodeHeader *header = WriteDataHeader<DoCodeHeader>();
	header->channel = channel.RawValue();
	header->length = length;

	// Write code
	WriteData(code, length);
	return true;
}

bool DataTransfer::WriteWaitForAcknowledgement(GCodeChannel channel, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(CodeChannelHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::WaitForMessageAcknowledgment, sizeof(CodeChannelHeader), tag);

	// Write header
	CodeChannelHeader *header = WriteDataHeader<CodeChannelHeader>();
	header->channel = channel.RawValue();
	header->paddingA = 0;
	header->paddingB = 0;
	return true;
}

bool DataTransfer::WriteMessageAcknowledged(GCodeChannel channel, uint16_t tag) noexcept
{
	if (!CanWritePacket(sizeof(CodeChannelHeader)))
	{
		return false;
	}

	// Write packet header
	WritePacketHeader(FirmwareRequest::MessageAcknowledged, sizeof(CodeChannelHeader), tag);

	// Write header
	CodeChannelHeader *header = WriteDataHeader<CodeChannelHeader>();
	header->channel = channel.RawValue();
	header->paddingA = 0;
	header->paddingB = 0;
	return true;
}

// Return the data length of the result of a SetVariable request with a plain value. A value that is sent as a string is written to rslt
/*static*/ size_t DataTransfer::GetSetVariableResultLength(const char *varName, const ExpressionValue& value, const StringRef& rslt) noexcept
{
	// Calculate payload length
	const size_t varNameLength = strlen(varName);
	size_t payloadLength;
	switch (value.GetType())
	{
	case TypeCode::Bool_tc:
	case TypeCode::DriverId_tc:
	case TypeCode::Uint32:
	case TypeCode::Int32:
	case TypeCode::Char:
		payloadLength = varNameLength;
		break;
	case TypeCode::Float:
		payloadLength = varNameLength + sizeof(uint8_t);
		break;
	case TypeCode::CString:
		payloadLength = varNameLength + strlen(value.sVal);
		break;
	case TypeCode::IPAddress_tc:
	case TypeCode::MacAddress_tc:
	case TypeCode::DateTime_tc:
		// All these types are represented as strings
		value.AppendAsString(rslt);
		payloadLength = varNameLength + rslt.strlen();
		break;
	case TypeCode::HeapString:
		payloadLength = varNameLength + value.shVal.GetLength();
		break;

	default:
		rslt.printf("unsupported type code %d", (int)value.type);
		payloadLength = varNameLength + rslt.strlen();
		break;
	}
	return sizeof(EvaluationResultHeader) + payloadLength;
}

bool DataTransfer::CanWriteSetVariableResult(const char *varName, const ExpressionValue& value) const noexcept
{
	String<StringLength50> rslt;
	return CanWritePacket(GetSetVariableResultLength(varName, value, rslt.GetRef()));
}

bool DataTransfer::CanWriteSetVariableResult(const char *varName, const OutputBuffer *json) const noexcept
{
	return CanWritePacket(sizeof(EvaluationResultHeader) + strlen(varName) + json->Length());
}

bool DataTransfer::WriteSetVariableResult(GCodeChannel channel, const char *varName, const ExpressionValue& value, uint16_t tag) noexcept
{
	// Check if it fits
	String<StringLength50> rslt;
	const size_t dataLength = GetSetVariableResultLength(varName, value, rslt.GetRef());
	if (!CanWritePacket(dataLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::VariableResult, dataLength, tag);

	// Write partial header
	const size_t varNameLength = strlen(varName);
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->expressionLength = varNameLength;

	// Write precision in case of float values
	if (value.GetType() == TypeCode::Float)
	{
		uint8_t numDigits = value.param;
		WriteData(reinterpret_cast<const char *>(&numDigits), sizeof(uint8_t));
	}

	// Write variable name
	WriteData(varName, varNameLength);

	// Write data type and expression value
	switch (value.GetType())
	{
	case TypeCode::Bool_tc:
		header->dataType = DataType::Boolean;
		header->intValue = value.bVal ? 1 : 0;
		break;
	case TypeCode::Char:
		header->dataType = DataType::Char;
		header->intValue = value.cVal;
		break;
	case TypeCode::CString:
		header->dataType = DataType::String;
		header->intValue = strlen(value.sVal);
		WriteData(value.sVal, header->intValue);
		break;
	case TypeCode::DriverId_tc:
		header->dataType = DataType::DriverId_dt;
		header->uintValue = value.uVal;
		break;
	case TypeCode::Uint32:
		header->dataType = DataType::UInt;
		header->uintValue = value.uVal;
		break;
	case TypeCode::Float:
		header->dataType = DataType::FloatWithDigits;
		header->floatValue = value.fVal;
		break;
	case TypeCode::Int32:
		header->dataType = DataType::Int;
		header->intValue = value.iVal;
		break;
	case TypeCode::HeapString:
		header->dataType = DataType::String;
		header->intValue = value.shVal.GetLength();
		WriteData(value.shVal.Get().Ptr(), header->intValue);
		break;
	case TypeCode::DateTime_tc:
	case TypeCode::MacAddress_tc:
	case TypeCode::IPAddress_tc:
	default:
		// We have already converted the value to a string in 'rslt'
		header->dataType = (value.GetType() == TypeCode::DateTime_tc) ? DataType::DateTime : DataType::String;
		header->intValue = rslt.strlen();
		WriteData(rslt.c_str(), rslt.strlen());
		break;
	}
	return true;
}

bool DataTransfer::WriteSetVariableResult(GCodeChannel channel, const char *varName, OutputBuffer *json, uint16_t tag) noexcept
{
	// Check if we can write the JSON result
	const size_t varNameLength = strlen(varName);
	if (!CanWriteSetVariableResult(varName, json))
	{
		OutputBuffer::ReleaseAll(json);
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::VariableResult, sizeof(EvaluationResultHeader) + varNameLength + json->Length(), tag);

	// Write partial header
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->expressionLength = varNameLength;

	// Write variable name
	WriteData(varName, varNameLength);

	// Write JSON
	header->dataType = DataType::Expression;
	header->intValue = json->Length();
	while (json != nullptr)
	{
		WriteData(json->Data(), json->DataLength());
		json = OutputBuffer::Release(json);
	}
	return true;
}

bool DataTransfer::WriteSetVariableError(GCodeChannel channel, const char *varName, const char *errorMessage, uint16_t tag) noexcept
{
	// Check if it fits
	size_t varNameLength = strlen(varName), errorLength = strlen(errorMessage);
	if (!CanWritePacket(sizeof(EvaluationResultHeader) + varNameLength + errorLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::VariableResult, sizeof(EvaluationResultHeader) + varNameLength + errorLength, tag);

	// Write partial header
	EvaluationResultHeader *header = WriteDataHeader<EvaluationResultHeader>();
	header->channel = channel.ToBaseType();
	header->dataType = DataType::Expression;
	header->expressionLength = varNameLength;
	header->intValue = errorLength;

	// Write expression and error message
	WriteData(varName, varNameLength);
	WriteData(errorMessage, errorLength);
	return true;
}

bool DataTransfer::WriteCheckFileExists(const char *filename) noexcept
{
	// Check if it fits
	size_t filenameLength = strlen(filename);
	if (!CanWritePacket(sizeof(StringHeader) + filenameLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::CheckFileExists, sizeof(StringHeader) + filenameLength);

	// Write header
	StringHeader *header = WriteDataHeader<StringHeader>();
	header->length = filenameLength;
	header->padding = 0;

	// Write filename
	WriteData(filename, filenameLength);
	return true;
}

bool DataTransfer::WriteDeleteFileOrDirectory(const char *filename, bool recursive) noexcept
{
	// Check if it fits
	size_t filenameLength = strlen(filename);
	if (!CanWritePacket(sizeof(StringHeader) + filenameLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(recursive ? FirmwareRequest::DeleteFileOrDirectoryRecursively : FirmwareRequest::DeleteFileOrDirectory, sizeof(StringHeader) + filenameLength);

	// Write header
	StringHeader *header = WriteDataHeader<StringHeader>();
	header->length = filenameLength;
	header->padding = 0;

	// Write filename
	WriteData(filename, filenameLength);
	return true;
}

bool DataTransfer::WriteSecureDeleteFile(const char *filename) noexcept
{
	// Check if it fits
	size_t filenameLength = strlen(filename);
	if (!CanWritePacket(sizeof(StringHeader) + filenameLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::SecureDeleteFile, sizeof(StringHeader) + filenameLength);

	// Write header - payload format is identical to DeleteFileOrDirectory; only the opcode differs
	StringHeader *header = WriteDataHeader<StringHeader>();
	header->length = filenameLength;
	header->padding = 0;

	// Write filename
	WriteData(filename, filenameLength);
	return true;
}

bool DataTransfer::WriteGetFileList(const char *directory, uint32_t startIndex, uint32_t maxLength) noexcept
{
	// Check if it fits
	size_t directoryLength = strlen(directory);
	if (!CanWritePacket(sizeof(GetFileListHeader) + directoryLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::GetFileList, sizeof(GetFileListHeader) + directoryLength);

	// Write header
	GetFileListHeader *header = WriteDataHeader<GetFileListHeader>();
	header->startIndex = startIndex;
	header->maxLength = maxLength;
	header->directoryLength = directoryLength;
	header->padding = 0;

	// Write directory name
	WriteData(directory, directoryLength);
	return true;
}

bool DataTransfer::WriteOpenFile(const char *filename, bool forWriting, bool append, uint32_t preAllocSize) noexcept
{
	// Check if it fits
	size_t filenameLength = strlen(filename);
	if (!CanWritePacket(sizeof(OpenFileHeader) + filenameLength))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::OpenFile, sizeof(OpenFileHeader) + filenameLength);

	// Write partial header
	OpenFileHeader *header = WriteDataHeader<OpenFileHeader>();
	header->forWriting = forWriting;
	header->append = append;
	header->filenameLength = filenameLength;
	header->padding = 0;
	header->preAllocSize = preAllocSize;

	// Write expression and error message
	WriteData(filename, filenameLength);
	return true;
}

bool DataTransfer::WriteReadFile(FileHandle handle, size_t bufferSize) noexcept
{
	// Check if it fits
	if (!CanWritePacket(sizeof(ReadFileHeader)))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::ReadFile, sizeof(ReadFileHeader));

	// Write data header
	ReadFileHeader *header = WriteDataHeader<ReadFileHeader>();
	header->handle = handle;
	header->maxLength = min<uint32_t>(bufferSize, SbcTransferBufferSize - sizeof(FileDataHeader));
	return true;
}

bool DataTransfer::WriteFileData(FileHandle handle, const char *data, size_t& length) noexcept
{
	// Check if anything can be written
	size_t freeSpace = FreeTxSpace();
	if (freeSpace <= sizeof(PacketHeader) + sizeof(FileHandleHeader))
	{
		return false;
	}
	size_t bytesToWrite = min<size_t>(length, FreeTxSpace() - sizeof(PacketHeader) - sizeof(FileHandleHeader));

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::WriteFile, bytesToWrite + sizeof(FileHandleHeader));

	// Write data header
	FileHandleHeader *header = WriteDataHeader<FileHandleHeader>();
	header->handle = handle;

	// Check how much can be written this time and write it
	WriteData(data, bytesToWrite);
	length -= bytesToWrite;
	txPointer = AddPadding(txPointer);
	return true;
}

bool DataTransfer::WriteSeekFile(FileHandle handle, FilePosition offset) noexcept
{
	// Check if it fits
	if (!CanWritePacket(sizeof(SeekFileHeader)))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::SeekFile, sizeof(SeekFileHeader));

	// Write data header
	SeekFileHeader *header = WriteDataHeader<SeekFileHeader>();
	header->handle = handle;
	header->offset = offset;
	return true;
}

bool DataTransfer::WriteTruncateFile(FileHandle handle) noexcept
{
	// Check if it fits
	if (!CanWritePacket(sizeof(FileHandleHeader)))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::TruncateFile, sizeof(FileHandleHeader));

	// Write data header
	FileHandleHeader *header = WriteDataHeader<FileHandleHeader>();
	header->handle = handle;
	return true;
}

bool DataTransfer::WriteCloseFile(FileHandle handle) noexcept
{
	// Check if it fits
	if (!CanWritePacket(sizeof(FileHandleHeader)))
	{
		return false;
	}

	// Write packet header
	(void)WritePacketHeader(FirmwareRequest::CloseFile, sizeof(FileHandleHeader));

	// Write data header
	FileHandleHeader *header = WriteDataHeader<FileHandleHeader>();
	header->handle = handle;
	return true;
}

PacketHeader *DataTransfer::WritePacketHeader(FirmwareRequest request, size_t dataLength, uint16_t resendPacketIdOrTag) noexcept
{
	// Make sure to stay aligned if the last packet ended with a string
	txPointer = AddPadding(txPointer);

	// Write the next packet data
	PacketHeader *header = reinterpret_cast<PacketHeader*>(txBuffer + txPointer);
	header->request = static_cast<uint16_t>(request);
	header->id = packetId++;
	header->length = dataLength;
	header->resendPacketId = resendPacketIdOrTag;
	txPointer += sizeof(PacketHeader);
	return header;
}

void DataTransfer::WriteData(const char *data, size_t length) noexcept
{
	// Strings can be concatenated here, don't add any padding yet
	memcpy(txBuffer + txPointer, data, length);
	txPointer += length;
}

template<typename T> T *DataTransfer::WriteDataHeader() noexcept
{
	T *header = reinterpret_cast<T*>(txBuffer + txPointer);
	txPointer += sizeof(T);
	return header;
}

uint32_t DataTransfer::CalcCRC32(const char *buffer, size_t length) const noexcept
{
	CRC32 crc;
	crc.Update(buffer, length);
	return crc.Get();
}

#endif
