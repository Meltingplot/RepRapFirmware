/*
 * SbcInterface.cpp
 *
 *  Created on: 29 Mar 2019
 *      Author: Christian
 */

#include "SbcInterface.h"
#include "DataTransfer.h"

#if HAS_SBC_INTERFACE

#if SUPPORTS_SBC_OVER_USB
# include <Devices.h>
#endif

#include <GCodes/GCodeBuffer/ExpressionParser.h>
#include <GCodes/GCodeBuffer/GCodeBuffer.h>
#include <Heating/Heat.h>
#include <Movement/Move.h>
#include <Platform/Platform.h>
#include <PrintMonitor/PrintMonitor.h>
#include <Tools/Filament.h>
#include <Platform/RepRap.h>
#include <RepRapFirmware.h>
#include <Platform/Tasks.h>
#include <Hardware/SoftwareReset.h>
#include <Hardware/ExceptionHandlers.h>
#include <Platform/TaskPriorities.h>
#include <AppNotifyIndices.h>

// This function is not used in this class
const ObjectModelClassDescriptor *SbcInterface::GetObjectModelClassDescriptor() const noexcept { return nullptr; }

// The SBC task's stack size needs to be enough to support rr_model and expression evaluation
// In RRF 3.3beta3, 744 is only just enough for simple expression evaluation in a release build when using globals
// In 3.3beta3.1 we have saved ~151 bytes (37 words) of stack compared to 3.3beta3
// In 3.5.2, the stack size is increased again to allow for nested functions to be properly evaluated (up to 7 nested max calls e.g.)
#if defined(DEBUG)
constexpr size_t SBCTaskStackWords = 1600;			// debug builds use more stack
#else
constexpr size_t SBCTaskStackWords = 1400;
#endif

constexpr uint32_t SbcYieldTimeout = 10;
constexpr uint32_t SbcBootArmDelay = 10;			// time between DataTransfer::Init driving TfrRdy low and arming the first header (in ms)

// Free output buffers needed before building a JSON response to the SBC. A response may use all buffers except the reserved ones (OutputBuffer::Allocate),
// so with this many free one that overflows them is longer than a transfer and can never be sent
constexpr size_t MinimumBuffersForSbcJson = RESERVED_OUTPUT_BUFFERS + (SbcTransferBufferSize + OUTPUT_BUFFER_SIZE - 1)/OUTPUT_BUFFER_SIZE;
static_assert(MinimumBuffersForSbcJson <= OUTPUT_BUFFER_COUNT);

// Longest data of a packet that answers a request of the SBC. The answer needs its packet header, and a transfer keeps the space of one packet header for a resend
// request of every packet that the SBC sent in it (DataTransfer::FreeTxSpace), which include the request
constexpr size_t MaxSbcAnswerDataLength = SbcTransferBufferSize - 2 * sizeof(PacketHeader);
constexpr const char *_ecv_array ValueTooLongForSbc = "value too long to send to the SBC";

static Task<SBCTaskStackWords> *sbcTask;

extern "C" [[noreturn]] void SBCTaskStart(void * pvParameters) noexcept
{
	reprap.GetSbcInterface().TaskLoop();
}

SbcInterface::SbcInterface() noexcept : isConnected(false), numDisconnects(0), numTimeouts(0), numSbcTimeouts(0), lastTransferTime(0),
	maxDelayBetweenTransfers(SbcTransferDelay), numMaxEvents(SbcEventsRequired),
	burstModeWindow(SbcBurstModeWindow), burstModeDelay(SbcBurstModeDelay), burstModeStartTime(0),
	delaying(false), numEvents(0), disconnectScript(nullptr), disconnectScriptPending(false), reportPause(false), reportPauseWritten(false), printAborted(false), sbcPacketRead(false), whenAbortRecorded(0), maxAbortApplyDelay(0),
	numStalePackets(0), numAheadPackets(0), numGatedPackets(0), numRepeatedAborts(0), lastDropRequest(0), lastDropChannel(0), lastDrop(EpochDrop::none),
	codeBuffer(nullptr), rxPointer(0), txPointer(0), txEnd(0), sendBufferUpdate(true),
#if SUPPORTS_SBC_OVER_USB
	pendingUsbDevice(nullptr), usbDeviceIndex(0),
#endif
	fileMutex(), numOpenFiles(0), fileSemaphore(), asyncWriteSemaphore(), fileOperation(FileOperation::none), fileOperationPending(false),
	asyncWriteBuffer(nullptr), asyncWriteHandle(noFileHandle), asyncWriteData(nullptr), asyncWriteLength(0), asyncWriteErrorFlag(nullptr),
	gcodeReply(), gcodeReplyMutex()
#ifdef TRACK_FILE_CODES
	, fileCodesRead(0), fileCodesHandled(0), fileMacrosRunning(0), fileMacrosClosing(0)
#endif
{
}

void SbcInterface::Init() noexcept
{
	fileMutex.Create("SBCFile");
	gcodeReplyMutex.Create("SBCReply");
	codeBuffer = (char *)new uint32_t[(SbcCodeBufferSize + 3)/4];
	transfer.Init();
	sbcTask = new Task<SBCTaskStackWords>();
	sbcTask->Create(SBCTaskStart, "SBC", nullptr, TaskPriority::SbcPriority);
}

#if SUPPORTS_SBC_OVER_USB

// Blocking write that retries until all bytes are sent or timeout
static bool ReliableUsbWrite(SerialCDC *dev, const uint8_t *data, size_t length, uint32_t timeoutMs) noexcept
{
	const uint32_t startTime = millis();
	while (length > 0)
	{
		const size_t written = dev->write(data, length);
		data += written;
		length -= written;
		if (length > 0)
		{
			if (millis() - startTime >= timeoutMs)
			{
				return false;
			}
			delay(1);
		}
	}
	dev->flush();
	return true;
}

// Send the USB SBC init response message reliably
static void SendUsbInitMessage(SerialCDC *dev) noexcept
{
	char buf[128];
	SafeSnprintf(buf, sizeof(buf),
		"Switching to binary SBC mode\n"
		"{\"protocol\":%u,\"rxBuffer\":%u,\"txBuffer\":%u}\n",
		(unsigned)SbcProtocolVersion, (unsigned)SbcTransferBufferSize, (unsigned)SbcTransferBufferSize);
	ReliableUsbWrite(dev, reinterpret_cast<const uint8_t *>(buf), strlen(buf), 2000);
}

#endif // SUPPORTS_SBC_OVER_USB

[[noreturn]] void SbcInterface::TaskLoop() noexcept
{
	transfer.InitFromTask();

	// DataTransfer::Init has just driven TfrRdy low. A SBC that was waiting for that level before RRF rebooted takes the edge as
	// the signal for its next exchange. If the first header were armed at once, that exchange could hit it and stall the link
	// for 500ms or 4s, so give it time to hit the disabled SPI instead (recorded on a Duet 3 MB6HC, 2026-11-02)
	delay(SbcBootArmDelay);
	transfer.StartNextTransfer();

	bool busy = false, transferComplete = false, hadTimeout = false, hadSbcTimeout = false, hadReset = false;
	for (;;)
	{
#if SUPPORTS_SBC_OVER_USB
		// Check for pending USB transport switch (requested by GCode system after M576.1)
		if (pendingUsbDevice != nullptr)
		{
			SerialCDC *dev = pendingUsbDevice;
			pendingUsbDevice = nullptr;

			// Switch DataTransfer from SPI to USB
			transfer.SwitchToUsb(dev, usbDeviceIndex);

			// Send init message via standard CDC I/O (before direct mode)
			SendUsbInitMessage(dev);
			dev->WaitForTxEmpty(SbcTxDrainTimeout);

			// Handover: host sends first packet to complete CDC stream's pending OUT transfer
			dev->BeginDirectMode();
			continue;		// restart the task loop
		}
#endif

		// Try to exchange data with the SBC
		transferComplete = hadTimeout = hadReset = false;
		do
		{
			busy = false;
			state = transfer.DoTransfer();
			const uint32_t transferStartTime = millis();
			switch (state)
			{
			case TransferState::doingFullTransfer:
#if SUPPORTS_SBC_OVER_USB
				// When USB SBC is supported but not connected over SPI, use a short timeout so we can poll for M576.1
				if (!isConnected && transfer.GetTransportType() == SbcTransportType::spi)
				{
					hadTimeout = !TaskBase::TakeIndexed(NotifyIndices::SbcInterface, SbcConnectionTimeout);
					hadSbcTimeout = false;
					break;
				}
#endif
				hadTimeout = !TaskBase::TakeIndexed(NotifyIndices::SbcInterface, isConnected ? SbcConnectionTimeout : TaskBase::TimeoutUnlimited);
				hadSbcTimeout = hadTimeout && millis() - transferStartTime < SbcConnectionTimeout + SbcYieldTimeout;
				break;
			case TransferState::doingPartialTransfer:
				hadTimeout = !TaskBase::TakeIndexed(NotifyIndices::SbcInterface, SbcTransferTimeout);
				hadSbcTimeout = hadTimeout && millis() - transferStartTime < SbcTransferTimeout + SbcYieldTimeout;
				break;
			case TransferState::finishingTransfer:
				busy = true;
				break;
			case TransferState::connectionTimeout:
				hadTimeout = hadSbcTimeout = true;
				break;
			case TransferState::connectionReset:
				hadReset = true;
				break;
			case TransferState::finished:
				transferComplete = true;
				break;
			}
		} while (busy);

		// Handle connection errors
		if (isConnected && (hadReset || hadTimeout))
		{
			isConnected = false;
			if (hadTimeout)
			{
				numTimeouts++;
				if (hadSbcTimeout)
				{
					numSbcTimeouts++;
				}
#if SUPPORTS_SBC_OVER_USB
				if (transfer.GetTransportType() == SbcTransportType::usb)
				{
					SerialCDC *dev = transfer.GetUsbDevice();
					if (dev != nullptr && !dev->IsConnected())
					{
						reprap.GetPlatform().Message(NetworkInfoMessage, "Lost connection to SBC (port closed)\n");
					}
					else
					{
						reprap.GetPlatform().Message(NetworkInfoMessage, "Lost connection to SBC (timeout)\n");
					}
				}
				else
#endif
				{
					reprap.GetPlatform().Message(NetworkInfoMessage, "Lost connection to SBC (timeout)\n");
				}
			}
			else
			{
				reprap.GetPlatform().Message(NetworkInfoMessage, "Lost connection to SBC (connection reset)\n");
			}

			EndConnection(hadReset);

#if SUPPORTS_SBC_OVER_USB
			// On USB disconnect, exit direct mode and reinit the USB GCode device
			if (transfer.GetTransportType() == SbcTransportType::usb)
			{
				if (SerialCDC *dev = transfer.GetUsbDevice())
				{
					dev->EndDirectMode();
				}
				reprap.GetPlatform().ReinitUsbDevice(usbDeviceIndex);
				transfer.ResetConnection(true);

				continue;		// restart the task loop
			}
#endif
		}

		// Deal with received data
		if (transferComplete)
		{
			if (!isConnected)
			{
				isConnected = true;
				reprap.GetPlatform().MessageF(NetworkInfoMessage, "Connection to SBC established over %s!\n",
					transfer.GetTransportType() == SbcTransportType::usb ? "USB" : "SPI");
			}

			// Handle exchanged data and kick off the next transfer
			ExchangeData();
			transfer.StartNextTransfer();
		}
		else if (hadTimeout || hadReset)
		{
#if SUPPORTS_SBC_OVER_USB
			// If USB transport failed, always exit direct mode and reset to SPI
			if (transfer.GetTransportType() == SbcTransportType::usb)
			{
				if (SerialCDC *dev = transfer.GetUsbDevice())
				{
					dev->EndDirectMode();
				}
				reprap.GetPlatform().ReinitUsbDevice(usbDeviceIndex);
				transfer.ResetConnection(true);

				continue;
			}
#endif
			// SPI: reset the connection if no data could be exchanged
			transfer.ResetConnection(hadTimeout);
		}
	}
}

// End the work of a connection that has been lost or that the SBC has replaced by a new one. The transport is left to the caller
void SbcInterface::EndConnection(bool waitForMainTask) noexcept
{
	numDisconnects++;

	// Whatever connects next, possibly a restarted DCS, cannot know the state left behind, so stop until the controller is reset
	reprap.EmergencyStop();

	// Invalidate local resources
	InvalidateResources();
	if (waitForMainTask)
	{
		// Let the main task invalidate resources before processing new data
		TaskBase::TakeIndexed(NotifyIndices::SbcInterface, SbcYieldTimeout);
	}
}

void SbcInterface::WriteQueuedCodeReplies() noexcept
{
	if (!gcodeReply.IsEmpty())
	{
		MutexLocker lock(gcodeReplyMutex);
		while (!gcodeReply.IsEmpty())
		{
			const MessageType type = gcodeReply.GetFirstItemType();
			OutputBuffer *buffer = gcodeReply.GetFirstItem();			// this may be null
			if (!transfer.WriteCodeReply(type, buffer))					// this handles the null case too
			{
				break;
			}
			gcodeReply.SetFirstItem(buffer);							// this does a pop if buffer is null
		}
	}
}

void SbcInterface::ExchangeData() noexcept
{
	// Process incoming packets
	bool codeBufferAvailable = true;
	for (size_t i = 0; i < transfer.PacketsToRead(); i++)
	{
		const PacketHeader * const packet = transfer.ReadPacket();
		if (packet == nullptr)
		{
			if (reprap.Debug(Module::SbcInterface))
			{
				debugPrintf("Error trying to read next packet\n");
			}
			break;
		}

		// The first packet that DSF writes after it started or ended a connection carries the first marker, whatever its type. A copy that DSF
		// sends again does not carry it, so this must happen before the packet can be refused or dropped
		if ((packet->resendPacketId & ChannelEpochFirstMarker) != 0)
		{
			if (sbcPacketRead)
			{
				// The SBC has ended the connection that RRF still runs and started a new one, before RRF noticed (SbcConnectionTimeout). RRF still
				// holds the codes, macros and state of the old connection, so end it as a lost one. The transport stays, because it carries the
				// new connection, and this packet is the first one of it
				reprap.GetPlatform().Message(NetworkInfoMessage, "Lost connection to SBC (the SBC has started a new connection)\n");
				EndConnection(true);
			}

			// Every channel starts at epoch 0. The epochs of the codes on the stacks are invalid already: none is valid at boot, and the end of the
			// connection before has been recorded (InvalidateResources)
			for (size_t c = 0; c < NumGCodeChannels; c++)
			{
				GCodeBuffer * const channelGb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(c));
				if (channelGb != nullptr)
				{
					channelGb->ResetChannelEpoch(true);
				}
			}
		}

		// The SBC has sent a packet in this connection, so what belongs to a channel may be written from now on (see the end of this function)
		sbcPacketRead = true;

		if (packet->request >= (uint16_t)SbcRequest::InvalidRequest && packet->request != (uint16_t)SbcRequest::ActivateLinkCapabilities)
		{
			REPORT_INTERNAL_ERROR;
			break;
		}

		bool packetAcknowledged = true;
		switch ((SbcRequest)packet->request)
		{
		// Perform an emergency stop
		case SbcRequest::EmergencyStop:
			reprap.EmergencyStop();
			break;

		// Reset the controller
		case SbcRequest::Reset:
			reprap.EmergencyStop();							// turn off heaters and motors, tell expansion boards to reset
			SoftwareReset(SoftwareResetReason::userFromSbc);
			break;

		// Perform a G/M/T-code
		case SbcRequest::Code:
		{
			// Read the next code
			if (packet->length == 0)
			{
				reprap.GetPlatform().Message(WarningMessage, "Received empty binary code, discarding\n");
				break;
			}

			const CodeHeader *code = reinterpret_cast<const CodeHeader*>(transfer.ReadData(packet->length));

			// Refuse codes with invalid lengths, else an over-long code would overrun GCodeBuffer::buffer in PutBinary later.
			// This check must come after ReadData so the payload is consumed and the next packet is read from the correct offset
			if (packet->length < sizeof(CodeHeader) || packet->length > MaxGCodeBinaryLength || (packet->length % sizeof(uint32_t)) != 0)
			{
				packetAcknowledged = codeBufferAvailable = false;
				break;
			}

			const GCodeChannel channel(code->channel);
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet) || gb->IsInvalidated())
				{
					// Don't deal with codes of another channel epoch or that will be thrown away
					break;
				}

				// Check if a GB is waiting for a macro file to be started
				if (gb->IsWaitingForMacro() && !gb->IsMacroRequestPending())
				{
					gb->ResolveMacroRequest(false, false);
#ifdef TRACK_FILE_CODES
					if (gb->IsFileChannel())
					{
						fileMacrosRunning++;
					}
#endif
				}

				// Don't process any more codes if we failed to store them last time...
				if (!codeBufferAvailable)
				{
					packetAcknowledged = false;
					break;
				}

				TaskCriticalSectionLocker locker;

				// Make sure no existing codes are overwritten
				uint16_t bufferedCodeSize = sizeof(BufferedCodeHeader) + packet->length;
				if ((txEnd == 0 && bufferedCodeSize > max<uint16_t>(rxPointer, SbcCodeBufferSize - txPointer)) ||
						(txEnd != 0 && bufferedCodeSize > rxPointer - txPointer))
				{
#if false
					// This isn't enabled because the debug call plus critical section would lead to software resets
					debugPrintf("Failed to store code, RX/TX %d/%d-%d\n", rxPointer, txPointer, txEnd);
#endif
					packetAcknowledged = codeBufferAvailable = false;
					break;
				}

				// Overlap if necessary
				if (txPointer + bufferedCodeSize > SbcCodeBufferSize)
				{
					txEnd = txPointer;
					txPointer = 0;
				}

				// Store the buffer header
				BufferedCodeHeader *bufHeader = reinterpret_cast<BufferedCodeHeader *>(codeBuffer + txPointer);
				bufHeader->isPending = true;
				bufHeader->codeEpoch = ChannelEpochOf(packet->resendPacketId);
				bufHeader->length = packet->length;

				// Store the corresponding code. Binary codes are always aligned on a 4-byte boundary
				uint32_t *dst = reinterpret_cast<uint32_t *>(codeBuffer + txPointer + sizeof(BufferedCodeHeader));
				const uint32_t *src = reinterpret_cast<const uint32_t *>(code);
				memcpyu32(dst, src, packet->length / sizeof(uint32_t));
				txPointer += bufferedCodeSize;
				sendBufferUpdate = true;
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Get the object model
		case SbcRequest::GetObjectModel:
		{
			String<StringLength100> key;
			String<StringLength20> flags;
			transfer.ReadGetObjectModel(packet->length, key.GetRef(), flags.GetRef());

			// Like M409, rr_model and the PanelDue status report, keep the other object model reports out and wait only while other output holds the buffers.
			// Then GetModelResponse returns null only for a response that is longer than a transfer. Such a response can never be sent, and asking DSF to
			// resend the request would only build it again and again.
			MutexLocker lock(reprap.GetObjectModelReportMutex(), SbcYieldTimeout);
			if (!lock.IsAcquired() || OutputBuffer::GetFreeBuffers() < MinimumBuffersForSbcJson)
			{
				packetAcknowledged = false;
				break;
			}

			try
			{
				OutputBuffer *outBuf = reprap.GetModelResponse(nullptr, key.c_str(), flags.c_str());
				if (outBuf == nullptr || outBuf->Length() > SbcTransferBufferSize - sizeof(PacketHeader) - sizeof(StringHeader))
				{
					if (transfer.WriteObjectModel(nullptr))
					{
						// Cannot store this object model response even if we wanted to
						if (outBuf == nullptr)
						{
							reprap.GetPlatform().MessageF(ErrorMessage, "Cannot store excessively long object model response, discarding request (output buffers full, key %s, flags %s)", key.c_str(), flags.c_str());
						}
						else
						{
							reprap.GetPlatform().MessageF(ErrorMessage, "Cannot store excessively long object model response, discarding request (total length %u, key %s, flags %s)", outBuf->Length(), key.c_str(), flags.c_str());
						}
					}
					else
					{
						// Failed to write an empty object model response, try again later
						packetAcknowledged = false;
					}
					OutputBuffer::ReleaseAll(outBuf);
				}
				else if (!transfer.WriteObjectModel(outBuf))
				{
					// Failed to write the whole object model, try again later
					packetAcknowledged = false;
					OutputBuffer::ReleaseAll(outBuf);
				}
			}
			catch (const GCodeException& e)
			{
				// Get the error message and send it back to DSF
				OutputBuffer *buf;
				if (OutputBuffer::Allocate(buf))
				{
					String<StringLength100> errorMessage;
					e.GetMessage(errorMessage.GetRef(), nullptr);
					buf->cat(errorMessage.c_str());
					if (!transfer.WriteObjectModel(buf))
					{
						OutputBuffer::ReleaseAll(buf);
						packetAcknowledged = false;
					}
				}
				else
				{
					packetAcknowledged = false;
				}
			}
			break;
		}

		// Print is about to be started, set file print info
		case SbcRequest::SetPrintFileInfo:
		{
			String<MaxFilenameLength> filename;
			transfer.ReadPrintStartedInfo(packet->length, filename.GetRef(), fileInfo);
			reprap.GetPrintMonitor().SetPrintingFileInfo(filename.c_str(), fileInfo);
			break;
		}

		// Print has been stopped
		case SbcRequest::PrintStopped:
		{
			const PrintStoppedReason reason = transfer.ReadPrintStoppedInfo();
			if (reason == PrintStoppedReason::abort)
			{
				// Stop the print with the given reason
				printAborted = true;
				InvalidateBufferedCodes(GCodeChannel::File);
#if SUPPORT_ASYNC_MOVES
				InvalidateBufferedCodes(GCodeChannel::File2);
#endif
			}
			else
			{
				// Just mark the print files as finished
				GCodeBuffer * const fileGb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel::File);
#if SUPPORT_ASYNC_MOVES
				GCodeBuffer * const file2Gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel::File2);
				if (fileGb->IsRecordPending() || file2Gb->IsRecordPending())
#else
				if (fileGb->IsRecordPending())
#endif
				{
					packetAcknowledged = false;			// keep off the GBs until the main task has applied the records of their channels
					break;
				}

				MutexLocker fileLocker(fileGb->mutex, SbcYieldTimeout);
#if SUPPORT_ASYNC_MOVES
				MutexLocker file2Locker(file2Gb->mutex, SbcYieldTimeout);
				if (fileLocker.IsAcquired() && file2Locker.IsAcquired())
#else
				if (fileLocker.IsAcquired())
#endif
				{
					fileGb->SetPrintFinished();
#if SUPPORT_ASYNC_MOVES
					file2Gb->SetPrintFinished();
#endif
				}
				else
				{
					packetAcknowledged = false;
				}
			}
			break;
		}

		// Macro file has been finished
		case SbcRequest::MacroCompleted:
		{
			bool error;
			const GCodeChannel channel = transfer.ReadMacroCompleteInfo(error);
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet))
				{
					break;
				}

				if (gb->IsWaitingForMacro() && !gb->IsMacroRequestPending())
				{
					gb->ResolveMacroRequest(error, true);
					if (reprap.Debug(Module::SbcInterface))
					{
						debugPrintf("Waiting macro completed on channel %u\n", channel.ToBaseType());
					}
				}
				else if (gb->IsRecordPending())
				{
					packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
				}
				else
				{
					MutexLocker locker(gb->mutex, SbcYieldTimeout);
					if (locker.IsAcquired())
					{
						if (error)
						{
							gb->SetFailedMacroPending(true);	// only the main task may pop the stack
						}
						else
						{
#ifdef TRACK_FILE_CODES
							if (gb->IsFileChannel())
							{
								fileMacrosClosing++;
							}
#endif
							gb->SetFileFinished();
						}

						if (reprap.Debug(Module::SbcInterface))
						{
							debugPrintf("Macro completed on channel %u\n", channel.ToBaseType());
						}
					}
					else
					{
						packetAcknowledged = false;
					}
				}
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Lock movement and wait for standstill. Currently this is used only by M505, so we lock all movement systems.
		case SbcRequest::LockMovementAndWaitForStandstill:
		{
			const GCodeChannel channel = transfer.ReadCodeChannel();
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet))
				{
					break;
				}

				if (gb->IsRecordPending())
				{
					packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
					break;
				}

				MutexLocker locker(gb->mutex, SbcYieldTimeout);
				if (locker.IsAcquired() && reprap.GetGCodes().LockAllMovementSystemsAndWaitForStandstill(*gb))
				{
					transfer.WriteLocked(channel, ChannelEpochTag(ChannelEpochOf(packet->resendPacketId)));		// the tag of the request without the marker
				}
				else
				{
					packetAcknowledged = false;
				}
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Unlock everything
		case SbcRequest::Unlock:
		{
			const GCodeChannel channel = transfer.ReadCodeChannel();
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet))
				{
					break;
				}

				if (gb->IsRecordPending())
				{
					packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
					break;
				}

				MutexLocker locker(gb->mutex, SbcYieldTimeout);
				if (locker.IsAcquired())
				{
					reprap.GetGCodes().UnlockAll(*gb);
				}
				else
				{
					packetAcknowledged = false;
				}
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Write the first chunk of the IAP binary
		case SbcRequest::WriteIap:
		{
			reprap.PrepareToLoadIap();
			ReceiveAndStartIap(transfer.ReadData(packet->length), packet->length);
			break;
		}

		// Assign filament (deprecated)
		// Return a file chunk (deprecated)
		case SbcRequest::AssignFilament_deprecated:
		case SbcRequest::FileChunk_deprecated:
			(void)transfer.ReadData(packet->length);		// skip the packet content
			break;

		// Evaluate an expression
		case SbcRequest::EvaluateExpression:
		{
			String<MaxSbcExpressionLength> expression;
			const GCodeChannel channel = transfer.ReadEvaluateExpression(packet->length, expression.GetRef());
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet))
				{
					break;
				}

				if (gb->IsRecordPending())
				{
					packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
					break;
				}

				const uint16_t answerTag = ChannelEpochTag(ChannelEpochOf(packet->resendPacketId));		// the tag of the request without the marker
				try
				{
					// Evaluate the expression and send the result to DSF
					MutexLocker lock(gb->mutex, SbcYieldTimeout);
					if (lock.IsAcquired())
					{
						ReadLocker lifetimeLocker(ObjectModel::lifetimeLock);		// the result may point into an object model object, so Main must not delete one until we have sent it
						ExpressionParser parser(gb, expression.c_str());
						const ExpressionValue val = parser.Parse();
						parser.CheckForExtraCharacters();
						if (val.GetType() == TypeCode::HeapArray || val.GetType() == TypeCode::ObjectModelArray)
						{
							// Write arrays as JSON
							OutputBuffer *json;
							if (!MakeJsonAnswer(json, val, sizeof(EvaluationResultHeader) + expression.strlen()))
							{
								packetAcknowledged = false;
							}
							else if (json == nullptr)
							{
								packetAcknowledged = transfer.WriteEvaluationError(channel, expression.c_str(), ValueTooLongForSbc, answerTag);
							}
							else
							{
								packetAcknowledged = transfer.WriteEvaluationResult(channel, expression.c_str(), json, answerTag);
							}
						}
						else
						{
							// Write plain result
							packetAcknowledged = transfer.WriteEvaluationResult(channel, expression.c_str(), val, answerTag);
						}
					}
					else
					{
						packetAcknowledged = false;
					}
				}
				catch (const GCodeException& e)
				{
					// Get the error message and send it back to DSF
					String<StringLength100> errorMessage;
					e.GetMessage(errorMessage.GetRef(), nullptr);
					packetAcknowledged = transfer.WriteEvaluationError(channel, expression.c_str(), errorMessage.c_str(), answerTag);
				}
				burstModeStartTime = millis();
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Send a firmware message, typically a response to a command that has been passed to DSF.
		// These responses can get quite long (e.g. responses to M20) so receive it into an OutputBuffer.
		case SbcRequest::Message:
		{
			OutputBuffer *buf;
			if (OutputBuffer::Allocate(buf))
			{
				MessageType type;
				if (transfer.ReadMessage(packet->length, type, buf))
				{
					// Check if this is a targeted reply to a single channel (e.g. a response to M121 retransmitted by DSF)
					GCodeBuffer *gb = nullptr;
					const Bitmap<uint32_t> destBits((uint32_t)type & (uint32_t)DestinationsMask);
					for (size_t channel = 0; channel < NumGCodeChannels; channel++)
					{
						if (destBits.IsOnlyBitSet(channel))
						{
							gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(channel));
							break;
						}
					}

					// Such a reply to a code that is executing on the SBC carries the channel epoch of that code. Drop it if it belongs to another epoch
					if (gb != nullptr && (packet->resendPacketId & ChannelEpochTagged) != 0 && IsDroppedByEpoch(*gb, *packet))
					{
						OutputBuffer::ReleaseAll(buf);
						break;
					}

					// If the code of that channel is executing on the SBC, mark the GB as finished
					if ((type & PushFlag) == 0 && gb != nullptr && gb->IsExecutingOnSbc())
					{
						if (gb->IsRecordPending())
						{
							packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
						}
						else
						{
							// The main task may be spinning this channel, so take its mutex. If we can't get it, we will get the message again
							MutexLocker locker(gb->mutex, SbcYieldTimeout);
							if (!locker.IsAcquired())
							{
								packetAcknowledged = false;
							}
							else if (gb->IsExecutingOnSbc())
							{
								gb->SetFinished(true);
							}
						}
					}

					if (packetAcknowledged)
					{
						// Output message to the target
						reprap.GetPlatform().Message(type, buf);
					}
					else
					{
						OutputBuffer::ReleaseAll(buf);
					}
				}
				else
				{
					// Not enough memory for reading the whole message, try again later
					OutputBuffer::ReleaseAll(buf);
					packetAcknowledged = false;
				}
			}
			else
			{
				// No output memory available, skip the packet content and try again later
				(void)transfer.ReadData(packet->length);
				packetAcknowledged = false;
			}
			break;
		}

		// Macro file has been started
		case SbcRequest::MacroStarted:
		{
			const GCodeChannel channel = transfer.ReadCodeChannel();
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				if (IsDroppedByEpoch(*gb, *packet))
				{
					break;
				}

				if (gb->IsWaitingForMacro() && !gb->IsMacroRequestPending())
				{
					// File exists and is open, but no code has arrived yet
					gb->ResolveMacroRequest(false, false);
#ifdef TRACK_FILE_CODES
					if (gb->IsFileChannel())
					{
						fileMacrosRunning++;
					}
#endif
				}
				else if (channel != GCodeChannel::Daemon)
				{
					reprap.GetPlatform().MessageF(WarningMessage, "Macro file has been started on channel %s but none was requested\n", channel.ToString());
				}
				else
				{
					// dameon.g is running, now the OM may report the file is being executed
					reprap.InputsUpdated();
				}
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Invalidate all files and codes on a given channel
		case SbcRequest::InvalidateChannel:
		{
			const GCodeChannel channel = transfer.ReadCodeChannel();
			if (channel.IsValid())
			{
				GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
				if (gb == nullptr)
				{
					REPORT_INTERNAL_ERROR;
					break;
				}

				// DSF starts a new epoch of the channel with this request. One whose epoch does not follow that of the channel is a repeat,
				// e.g. of a transfer that was processed twice, and is ignored. An untagged one always acts
				const uint16_t tag = packet->resendPacketId;
				if ((tag & ChannelEpochTagged) != 0)
				{
					if (gb->IsChannelEpochKnown() && !ChannelEpochFollows(tag & ChannelEpochMask, gb->GetChannelEpoch()))
					{
						numRepeatedAborts++;
						break;
					}
					gb->SetChannelEpoch(tag & ChannelEpochMask);
				}
				gb->SetAbortGate(false);

				// DSF has dropped every code it has sent on this channel
				InvalidateBufferedCodes(channel);

				// The replies of a code from the SBC that is still being executed are surplus. Flag a code that requested a macro before the main task
				// wakes up and reports the macro as not found, unless its replies carry its epoch. The main task waits, so the stack does not change
				if (gb->IsWaitingForMacro() && gb->IsMacroStartedByCode())
				{
					gb->MarkReplyVoid();
				}
				RecordChannelAbort(*gb, false);
			}
			else
			{
				REPORT_INTERNAL_ERROR;
			}
			break;
		}

		// Set the content of a variable
		case SbcRequest::SetVariable:
		{
			bool createVariable;
			String<MaxVariableNameLength> varName;
			String<MaxGCodeStringLength> expression;
			const GCodeChannel channel = transfer.ReadSetVariable(createVariable, varName.GetRef(), expression.GetRef());

			// Make sure we can access the gb safely...
			if (!channel.IsValid())
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
			if (gb == nullptr)
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			if (IsDroppedByEpoch(*gb, *packet))
			{
				break;
			}

			if (gb->IsRecordPending())
			{
				packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
				break;
			}

			MutexLocker lock(gb->mutex, SbcYieldTimeout);
			if (!lock.IsAcquired())
			{
				packetAcknowledged = false;
				break;
			}

			// The value and the index expressions may point into an object model object, so Main must not delete one until we have stored and sent the value.
			// Take this lock before the lock on the global variables, because Main may read a global variable while it holds this lock for writing.
			ReadLocker lifetimeLocker(ObjectModel::lifetimeLock);

			// Get the variable set
			const uint16_t answerTag = ChannelEpochTag(ChannelEpochOf(packet->resendPacketId));		// the tag of the request without the marker
			const bool isGlobal = StringStartsWith(varName.c_str(), "global.");
			if (!isGlobal && !StringStartsWith(varName.c_str(), "var."))
			{
				packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), "expected a global or local variable", answerTag);
				break;
			}
			WriteLockedPointer<VariableSet> vset = (isGlobal) ? reprap.GetGlobalVariablesForWriting() : WriteLockedPointer<VariableSet>(nullptr, &gb->GetVariables());

			// Make a copy of the variable name excluding prefix so that we can terminate the name at the first '[' if necessary
			String<MaxVariableNameLength> shortVarName;
			shortVarName.copy(varName.c_str() + strlen(isGlobal ? "global." : "var."));

			// Check for index expressions after the variable name. DSF will have stripped out any spaces except for those within index expressions.
			uint32_t indices[MaxExpressionArrayIndices];
			size_t numIndices = 0;
			if (!createVariable)
			{
				const char* indexStart = strchr(shortVarName.c_str(), '[');
				if (indexStart != nullptr)
				{
					const size_t firstIndexOffset = indexStart - shortVarName.c_str();
					bool hadError = false;
					do
					{
						if (numIndices == MaxExpressionArrayIndices)
						{
							expression.printf("too many array indices in '%s'", varName.c_str());
							hadError = true;
							break;
						}

						try
						{
							ExpressionParser indexParser(gb, indexStart + 1, shortVarName.c_str() + shortVarName.strlen());
							const uint32_t indexExpr = indexParser.ParseUnsigned();
							indexStart = indexParser.GetEndptr();
							if (*indexStart != ']')
							{
								expression.printf("missing ']' in '%s'", varName.c_str());
								hadError = true;
								break;
							}

							indices[numIndices++] = indexExpr;
							++indexStart;								// skip the ']'
						}
						catch (const GCodeException& e)
						{
							e.GetMessage(expression.GetRef(), nullptr);
							hadError = true;
							break;
						}
					} while (*indexStart == '[');

					if (hadError)
					{
						packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), expression.c_str(), answerTag);
						break;
					}

					shortVarName[firstIndexOffset] = 0;					// terminate the short variable name at the first '['
				}
			}

			// Check if the variable is valid
			Variable * const v = vset->Lookup(shortVarName.c_str(), false);
			if (createVariable && v != nullptr)
			{
				// For now we don't allow an existing variable to be reassigned using a 'var' or 'global' statement. We may need to allow it for 'global' statements.
				// Save memory by re-using 'expression' to capture the error message
				expression.printf("variable '%s' already exists", varName.c_str());
				packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), expression.c_str(), answerTag);
				break;
			}
			if (!createVariable && v == nullptr)
			{
				// Save memory by re-using 'expression' to capture the error message
				expression.printf("unknown variable '%s'", varName.c_str());
				packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), expression.c_str(), answerTag);
				break;
			}

			// Evaluate the expression, make the answer and assign the value. The answer comes first, because the SBC sends a request that is not acknowledged
			// again: a value whose answer can never be sent is refused, and a value is assigned only when its answer fits into this transfer, so that it is assigned once
			OutputBuffer *json = nullptr;
			try
			{
				ExpressionParser parser(gb, expression.c_str());
				ExpressionValue ev = parser.Parse();
				if (ev.GetType() == TypeCode::HeapArray || ev.GetType() == TypeCode::ObjectModelArray)
				{
					// Write arrays as JSON
					if (!MakeJsonAnswer(json, ev, sizeof(EvaluationResultHeader) + varName.strlen()))
					{
						packetAcknowledged = false;
						break;
					}
					if (json == nullptr)
					{
						packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), ValueTooLongForSbc, answerTag);
						break;
					}
				}
				if (!((json != nullptr) ? transfer.CanWriteSetVariableResult(varName.c_str(), json) : transfer.CanWriteSetVariableResult(varName.c_str(), ev)))
				{
					OutputBuffer::ReleaseAll(json);
					packetAcknowledged = false;
					break;
				}

				if (v == nullptr)
				{
					// DSF doesn't provide indent values but instructs RRF to delete local variables when the current block ends
					vset->InsertNew(shortVarName.c_str(), ev, 0);
				}
				else if (numIndices == 0)
				{
					v->Assign(ev);
				}
				else
				{
					v->AssignIndexed(ev, numIndices, indices);
				}

				// Write the answer, which fits
				OutputBuffer * const answer = json;
				json = nullptr;
				packetAcknowledged = (answer != nullptr) ? transfer.WriteSetVariableResult(channel, varName.c_str(), answer, answerTag)
										: transfer.WriteSetVariableResult(channel, varName.c_str(), ev, answerTag);

				if (isGlobal)
				{
					reprap.GlobalUpdated();
				}
			}
			catch (const GCodeException& e)
			{
				// Get the error message and send it back to DSF
				// Save memory by re-using 'expression' to capture the error message
				OutputBuffer::ReleaseAll(json);
				e.GetMessage(expression.GetRef(), nullptr);
				packetAcknowledged = transfer.WriteSetVariableError(channel, varName.c_str(), expression.c_str(), answerTag);
			}
			burstModeStartTime = millis();
			break;
		}

		// Delete a local variable
		case SbcRequest::DeleteLocalVariable:
		{
			String<MaxVariableNameLength> varName;
			const GCodeChannel channel = transfer.ReadDeleteLocalVariable(varName.GetRef());

			// Make sure we can access the gb safely...
			if (!channel.IsValid())
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
			if (gb == nullptr)
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			if (IsDroppedByEpoch(*gb, *packet))
			{
				break;
			}

			if (gb->IsRecordPending())
			{
				packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
				break;
			}

			MutexLocker lock(gb->mutex, SbcYieldTimeout);
			if (!lock.IsAcquired())
			{
				packetAcknowledged = false;
				break;
			}

			// Try to delete the variable again
			WriteLockedPointer<VariableSet> vset = WriteLockedPointer<VariableSet>(nullptr, &gb->GetVariables());
			vset.Ptr()->Delete(varName.c_str());
			burstModeStartTime = millis();
			break;
		}

		// Result of a file exists check
		case SbcRequest::CheckFileExistsResult:
		{
			bool success = transfer.ReadBoolean();
			if (fileOperation == FileOperation::checkFileExists)
			{
				fileSuccess = success;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			break;
		}

		// Result of a deletion request
		case SbcRequest::FileDeleteResult:
		{
			bool success = transfer.ReadBoolean();
			if (fileOperation == FileOperation::deleteFileOrDirectory
				|| fileOperation == FileOperation::deleteFileOrDirectoryRecursively
				|| fileOperation == FileOperation::secureDeleteFile)
			{
				fileSuccess = success;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			break;
		}

		// Result of a file open request
		case SbcRequest::OpenFileResult:
		{
			FileHandle handle = transfer.ReadOpenFileResult(fileOffset);
			if (fileOperation == FileOperation::openRead ||
				fileOperation == FileOperation::openWrite ||
				fileOperation == FileOperation::openAppend)
			{
				fileHandle = handle;
				fileSuccess = (fileHandle != noFileHandle);
				fileOperation = FileOperation::none;
				if (fileSuccess)
				{
					numOpenFiles++;
				}
				fileSemaphore.Give();
			}
			break;
		}

		// Result of a file read request
		case SbcRequest::FileReadResult:
		{
			if (fileOperation == FileOperation::read)
			{
				int bytesRead = transfer.ReadFileData(packet->length, fileReadBuffer, fileBufferLength);
				fileSuccess = bytesRead >= 0;
				fileOffset = fileSuccess ? bytesRead : 0;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			else
			{
				(void)transfer.ReadData(packet->length);		// late reply to a request that timed out, its buffer may have been released
			}
			break;
		}

		// Result of a directory listing request
		case SbcRequest::FileListResult:
		{
			if (fileOperation == FileOperation::getFileList)
			{
				fileBufferLength = transfer.ReadFileList(packet->length, fileReadBuffer, fileBufferLength, fileListEndOfList);
				fileSuccess = true;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			else
			{
				(void)transfer.ReadData(packet->length);		// late reply to a request that timed out, its buffer may have been released
			}
			break;
		}

		// Result of a file write request
		case SbcRequest::FileWriteResult:
		{
			bool success = transfer.ReadBoolean();
			if (fileOperation == FileOperation::write)
			{
				fileSuccess = success;
				if (!success || fileBufferLength == 0)
				{
					fileOperationPending = false;
					fileOperation = FileOperation::none;
					fileSemaphore.Give();
				}
				else
				{
					fileOperationPending = true;
				}
			}
			else if (fileOperation == FileOperation::writeAsync)
			{
				if (!success || asyncWriteLength == 0)
				{
					fileOperationPending = false;
					FinishAsyncWrite(success);
				}
				else
				{
					fileOperationPending = true;
				}
			}
			break;
		}

		// Result of a file seek request
		case SbcRequest::FileSeekResult:
		{
			bool success = transfer.ReadBoolean();
			if (fileOperation == FileOperation::seek)
			{
				fileSuccess = success;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			break;
		}

		// Result of a file seek request
		case SbcRequest::FileTruncateResult:
		{
			bool success = transfer.ReadBoolean();
			if (fileOperation == FileOperation::truncate)
			{
				fileSuccess = success;
				fileOperation = FileOperation::none;
				fileSemaphore.Give();
			}
			break;
		}

		// Request to update the last G-code result
		case SbcRequest::SetLastCodeResult:
		{
			GCodeResult result;
			const GCodeChannel channel = transfer.ReadSetLastCodeResult(result);

			// Make sure we can access the gb safely...
			if (!channel.IsValid())
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
			if (gb == nullptr)
			{
				REPORT_INTERNAL_ERROR;
				break;
			}

			if (IsDroppedByEpoch(*gb, *packet))
			{
				break;
			}

			if (gb->IsRecordPending())
			{
				packetAcknowledged = false;			// keep off the GB until the main task has applied the record of its channel
				break;
			}

			MutexLocker lock(gb->mutex, SbcYieldTimeout);
			if (!lock.IsAcquired())
			{
				packetAcknowledged = false;
				break;
			}

			gb->SetLastResult(result);
			break;
		}

		// Called when keys provided exclusively by DSF in SBC mode have changed
		case SbcRequest::ObjectModelKeyChanged:
		{
			String<StringLength20> key;
			transfer.ReadObjectModelKeyChanged(packet->length, key.GetRef());
			if (StringEqualsIgnoreCase(key.c_str(), "network"))
			{
				reprap.NetworkUpdated();
			}
			else if (StringEqualsIgnoreCase(key.c_str(), "volumes"))
			{
				reprap.VolumesUpdated();
			}
			break;
		}

		// Activate capabilities of the SPI link for the current connection (Meltingplot)
		case SbcRequest::ActivateLinkCapabilities:
		{
			const char *data = transfer.ReadData(packet->length);
			if (packet->length >= sizeof(uint32_t))
			{
				transfer.ActivateLinkCapabilities(*reinterpret_cast<const uint32_t *>(data));
			}
			break;
		}

		// Invalid request
		default:
			(void)transfer.ReadData(packet->length);		// skip the packet content
#ifdef DEBUG
			// Report this error only in debug builds. We may get here when the SBC sends a file response but the connection was reset
			REPORT_INTERNAL_ERROR;
#endif
			break;
		}

		// Request the packet again if no response could be sent back
		if (!packetAcknowledged)
		{
			transfer.ResendPacket(packet);
		}
	}

	// Check if we can wait a short moment to reduce CPU load on the SBC
	const bool inBurstMode = (burstModeStartTime != 0 && millis() - burstModeStartTime < burstModeWindow);
	if (!inBurstMode && numEvents < numMaxEvents && !fileOperationPending && fileOperation == FileOperation::none)
	{
		// Normal mode: wait the full delay
		delaying = true;
		if (!TaskBase::TakeIndexed(NotifyIndices::SbcInterface, maxDelayBetweenTransfers))
		{
			delaying = false;
		}
	}
	else if (inBurstMode && numEvents < numMaxEvents && !fileOperationPending && fileOperation == FileOperation::none)
	{
		// Burst mode with no pending events: use a short delay to avoid busy-waiting
		delaying = true;
		if (!TaskBase::TakeIndexed(NotifyIndices::SbcInterface, burstModeDelay))
		{
			delaying = false;
		}
	}
	// else: events pending or file operation in progress, proceed immediately
	numEvents = 0;
	if (burstModeStartTime != 0 && millis() - burstModeStartTime >= burstModeWindow)
	{
		burstModeStartTime = 0;
	}

	// Send code replies and generic messages
	WriteQueuedCodeReplies();

	// Notify DSF about the available buffer space
	DefragmentBufferedCodes();
	{
		TaskCriticalSectionLocker locker;
		if (!codeBufferAvailable || sendBufferUpdate)
		{
			const uint16_t bufferSpace = (txEnd == 0) ? max<uint16_t>(rxPointer, SbcCodeBufferSize - txPointer) : rxPointer - txPointer;
			sendBufferUpdate = !transfer.WriteCodeBufferUpdate(bufferSpace);
		}
	}

	// Perform the next file operation if requested
	if (fileOperationPending.load(std::memory_order_acquire))
	{
		switch (fileOperation)
		{
		case FileOperation::checkFileExists:
			fileOperationPending = !transfer.WriteCheckFileExists(filePath);
			break;

		case FileOperation::deleteFileOrDirectory:
			fileOperationPending = !transfer.WriteDeleteFileOrDirectory(filePath);
			break;
		case FileOperation::deleteFileOrDirectoryRecursively:
			fileOperationPending = !transfer.WriteDeleteFileOrDirectory(filePath, true);
			break;
		case FileOperation::secureDeleteFile:
			fileOperationPending = !transfer.WriteSecureDeleteFile(filePath);
			break;

		case FileOperation::getFileList:
			fileOperationPending = !transfer.WriteGetFileList(filePath, fileOffset, fileBufferLength);
			break;

		case FileOperation::openRead:
		case FileOperation::openWrite:
		case FileOperation::openAppend:
			fileOperationPending = !transfer.WriteOpenFile(filePath, fileOperation == FileOperation::openWrite || fileOperation == FileOperation::openAppend, fileOperation == FileOperation::openAppend, filePreAllocSize);
			break;

		case FileOperation::read:
			fileOperationPending = !transfer.WriteReadFile(fileHandle, fileBufferLength);
			break;

		case FileOperation::write:
		{
			const size_t bytesNotWritten = fileBufferLength;
			fileOperationPending = !transfer.WriteFileData(fileHandle, fileWriteBuffer, fileBufferLength);
			if (!fileOperationPending)
			{
				// File data sent, move forwards in the buffer
				fileWriteBuffer += bytesNotWritten - fileBufferLength;
			}
			break;
		}

		case FileOperation::writeAsync:
		{
			const size_t bytesNotWritten = asyncWriteLength;
			fileOperationPending = !transfer.WriteFileData(asyncWriteHandle, asyncWriteData, asyncWriteLength);
			if (!fileOperationPending)
			{
				asyncWriteData += bytesNotWritten - asyncWriteLength;
			}
			break;
		}

		case FileOperation::seek:
			fileOperationPending = !transfer.WriteSeekFile(fileHandle, fileOffset);
			break;

		case FileOperation::truncate:
			fileOperationPending = !transfer.WriteTruncateFile(fileHandle);
			break;

		case FileOperation::close:
			fileOperationPending = !transfer.WriteCloseFile(fileHandle);
			if (!fileOperationPending)
			{
				// Close requests don't get a result back, so they can be resolved as soon as they are sent to the SBC
				fileOperation = FileOperation::none;
				numOpenFiles--;
				fileSemaphore.Give();
			}
			break;

		default:
			fileOperationPending = false;
			REPORT_INTERNAL_ERROR;
			break;
		}
	}

	// Nothing of a channel whose abort is recorded is sent before the main task has applied it, because it belongs to the work that DSF has dropped
	// and the apply voids it. A macro wait that the main task began after the record ends here with an error, as the record ends one. This comes
	// before the hold below, so that such a wait ends in the next exchange, also before the SBC's first packet of a new connection
	bool fileAbortRecorded = false;
	for (size_t i = 0; i < NumGCodeChannels; i++)
	{
		GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(i));
		if (gb != nullptr && gb->IsAbortRecorded())
		{
			if (gb->IsWaitingForMacro())
			{
				gb->MacroRequestSent();
				gb->ResolveMacroRequest(true, false);
			}
			if (gb->IsFileChannel())
			{
				fileAbortRecorded = true;
			}
		}
	}

	// Nothing that belongs to a channel is written before the SBC task has read a packet of the SBC in this connection. So the first requests of
	// a channel, e.g. that of config.g, go out once it is known whether the SBC tags, with the epoch of its first marker if it does. They are held,
	// not dropped
	if (!sbcPacketRead)
	{
		return;
	}

	// Deal with code channel requests
	for (size_t i = 0; i < NumGCodeChannels; i++)
	{
		const GCodeChannel channel(i);
		GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(channel);
		if (gb == nullptr || gb->IsAbortRecorded())
		{
			// Skip GBs that are not available due to the build configuration, and those whose abort is recorded (see above)
			continue;
		}

		// Invalidate buffered codes if required. It may take multiple transfers before a
		// print is actually paused, so make sure no more job codes are accepted until then
		if (gb->IsInvalidated())
		{
			InvalidateBufferedCodes(channel);
			if (!reportPause || (channel != GCodeChannel::File && channel != GCodeChannel::File2))
			{
				gb->Invalidate(false);
			}
		}

		// Deal with macro files being closed
		if (gb->IsMacroFileClosed() && transfer.WriteMacroFileClosed(channel, gb->GetChannelTag()))
		{
			// Note this is only sent when a macro file has finished successfully
			gb->MacroFileClosedSent();
		}

		// Handle blocking macro requests. One of a code that has outlived the epoch of its channel is sent as a system macro request (IsMacroRequestOfCode)
		if (gb->IsWaitingForMacro() && gb->IsMacroRequestPending())
		{
			const char * const requestedMacroFile = gb->GetRequestedMacroFile();
			const bool fromCode = gb->IsMacroRequestOfCode();
			if (transfer.WriteMacroRequest(channel, requestedMacroFile, fromCode, gb->GetChannelTag()))
			{
				if (reprap.Debug(Module::SbcInterface))
				{
					debugPrintf("Requesting macro file '%s' (channel %d, fromCode %s)\n", requestedMacroFile, (int)i, fromCode ? "true" : "false");
				}
				gb->MacroRequestSent();
				gb->Invalidate();
			}
		}

		// Deal with other requests unless we are still waiting in a semaphore
		if (!gb->IsWaitingForMacro())
		{
			MutexLocker gbLock(gb->mutex, SbcYieldTimeout);
			if (gbLock.IsAcquired())
			{
				if (gb->GetChannel() != GCodeChannel::Daemon && (gb->IsMacroRequestPending() || gb->HasJustStartedMacro()))
				{
					burstModeStartTime = millis();
				}

				// Handle file abort requests
				if (gb->IsAbortRequested())
				{
					// The SBC attributes a single file abort to the first code it has buffered for this channel and cancels all of them when
					// all files are aborted, so every queued reply must go out before it
					WriteQueuedCodeReplies();
					if (gcodeReply.IsEmpty() && transfer.WriteAbortFileRequest(channel, gb->IsAbortAllRequested(), gb->IsJobCancelled(), gb->GetChannelTag()))
					{
						// DSF answers an abort of all files of its current epoch with InvalidateChannel. Until then the packets of the channel are dropped
						if (gb->IsAbortAllRequested() && gb->GetChannelTag() != 0)
						{
							gb->SetAbortGate(true);
						}

#ifdef TRACK_FILE_CODES
						if (gb->IsFileChannel())
						{
							if (gb->IsAbortAllRequested())
							{
								fileCodesRead = fileCodesHandled = fileMacrosRunning = fileMacrosClosing = 0;
							}
							else
							{
								fileMacrosClosing++;
							}
						}
#endif
						// Send back a final code reply for codes that started the last macros, else the corresponding code will never finish.
						// Not for a code of a connection that has ended, which the SBC does not know
						if (!gb->IsAbortAllRequested() && gb->GetState() == GCodeState::normal && (!gb->LatestMachineState().lastCodeFromSbc || gb->LatestMachineState().macroStartedByCode)
							&& !IsReplyToCodeOfEndedConnection(gb->GetResponseMessageType()))
						{
							OutputBuffer *dummy = nullptr;
							if (!transfer.WriteCodeReply(gb->GetResponseMessageType(), dummy))
							{
								// Cannot send an empty code reply now, do it later
								HandleGCodeReply(gb->GetResponseMessageType(), dummy);
							}
						}
						if (gb->IsAbortAllRequested() && gb->LatestMachineState().lastCodeFromSbc && !gb->IsCompletelyIdle())
						{
							// The SBC drops all codes of this channel, so it does not expect a reply to the one that is still being executed, unless that carries its epoch
							gb->MarkReplyVoid();
						}
						gb->FileAbortSent();
						gb->Invalidate();
					}
				}

				// Handle blocking messages and their results
				if (gb->LatestMachineState().waitingForAcknowledgement && gb->IsMessagePromptPending())
				{
					// The SBC attributes this request to the first code it has buffered for this channel, so every queued reply
					// must go out before it. Holding gb->mutex stops the GCodes task from adding more while we write them
					WriteQueuedCodeReplies();
					if (gcodeReply.IsEmpty() && transfer.WriteWaitForAcknowledgement(channel, gb->GetChannelTag()))
					{
						gb->MessagePromptSent();
						gb->Invalidate();
					}
				}
				else if (gb->IsMessageAcknowledged() && transfer.WriteMessageAcknowledged(channel, gb->GetChannelTag()))
				{
					// Note this is only sent when a message was acknowledged in a regular way (i.e. by M292)
					gb->MessageAcknowledgementSent();
				}

				// Handle non-blocking macro requests (e.g. daemon.g)
				if (gb->IsMacroRequestPending())
				{
					const char * const requestedMacroFile = gb->GetRequestedMacroFile();
					const bool fromCode = gb->IsMacroRequestOfCode();
					if (transfer.WriteMacroRequest(channel, requestedMacroFile, fromCode, gb->GetChannelTag()))
					{
						if (reprap.Debug(Module::SbcInterface))
						{
							debugPrintf("Requesting non-blocking macro file '%s' (channel %i, fromCode %s)\n", requestedMacroFile, (int)i, fromCode ? "true" : "false");
						}
						gb->MacroRequestSent();
						gb->Invalidate();
					}
				}

				// Send pending firmware codes
				if (gb->IsSendRequested())
				{
					if (gb->HadExplicitLineNumber())
					{
						// Unfortunately, the explicit line number is stripped from the G-code data when we get here.
						// That means we need to prepend it again before the full code is sent over to the SBC
						String<MaxGCodeStringLength> code;
						code.printf("N%" PRIu32 " %s", gb->GetExplicitLineNumber(), gb->DataStart());
						if (transfer.WriteDoCode(channel, code.c_str(), code.strlen(), gb->GetChannelTag()))
						{
							gb->SentToSbc();
						}
					}
					else
					{
						if (transfer.WriteDoCode(channel, gb->DataStart(), gb->DataLength(), gb->GetChannelTag()))
						{
							gb->SentToSbc();
						}
					}
				}
			}
		}
	}

	// Send pause notification on demand, but not while the abort of a print file channel is recorded, because DSF aborts the print for it.
	// The SBC cancels all codes of the job when it receives it, so every queued reply must go out before it. It carries the epoch of the File channel
	if (reportPause && !fileAbortRecorded)
	{
		WriteQueuedCodeReplies();
		if (gcodeReply.IsEmpty() && transfer.WritePrintPaused(pauseFilePosition, pauseFilePosition2, pauseReason, reprap.GetGCodes().GetGCodeBuffer(GCodeChannel::File)->GetChannelTag()))
		{
			reportPause = false;
		}
	}
}

[[noreturn]] void SbcInterface::ReceiveAndStartIap(const char *iapChunk, size_t length) noexcept
{
	char *iapWritePointer = reinterpret_cast<char *>(IAP_IMAGE_START);
	for(;;)
	{
		// Write the next IAP chunk
		if (iapChunk != nullptr)
		{
			uint32_t *dst = reinterpret_cast<uint32_t *>(iapWritePointer);
			const uint32_t *src = reinterpret_cast<const uint32_t *>(iapChunk);
			memcpyu32(dst, src, length / sizeof(uint32_t));
			iapWritePointer += length;
			iapChunk = nullptr;
		}

		// Get the next IAP chunk
		transfer.StartNextTransfer();
		bool transferComplete = false;
		do
		{
			switch (transfer.DoTransfer())
			{
#if SAME5x
			case TransferState::connectionTimeout:
#endif
			case TransferState::connectionReset:
				// Perform a firmware reset, we're in an unsafe state to resume regular operation
				SoftwareReset(SoftwareResetReason::user);
				break;
			case TransferState::finished:
				transferComplete = true;
				break;
			default:
				// do nothing
				break;
			}
		}
		while (!transferComplete);

		// Process only IAP-related packets
		for (size_t i = 0; i < transfer.PacketsToRead(); i++)
		{
			const PacketHeader * const packet = transfer.ReadPacket();
			if (packet == nullptr)
			{
				break;
			}

			switch ((SbcRequest)packet->request)
			{
			case SbcRequest::WriteIap:	// Write another IAP chunk. It's always bound on a 4-byte boundary
			{
				iapChunk = transfer.ReadData(packet->length);
				length = packet->length;
				break;
			}
			case SbcRequest::StartIap:	// Start the IAP binary
#if SUPPORTS_SBC_OVER_USB
				// Cleanly disconnect USB before IAP brings up its own bare-metal stack. All IAP chunks
				// have arrived by now, so the link is no longer needed and the host gets a clean detach
				if (transfer.GetTransportType() == SbcTransportType::usb)
				{
					reprap.GetPlatform().DisconnectUsb();
					StopUsbTask();
				}
#endif
				reprap.StartIap(nullptr);
				break;
			default:						// Other packet types are not supported while IAP is being written
				// do nothing
				break;
			}
		}
	}
}

void SbcInterface::InvalidateResources() noexcept
{
	sbcPacketRead = false;
	txEnd = 0;
	txPointer = 0;
	rxPointer = 0;
	sendBufferUpdate = true;

	if (fileOperation != FileOperation::none)
	{
		fileOperationPending = false;
		if (fileOperation == FileOperation::writeAsync)
		{
			FinishAsyncWrite(false);
		}
		else
		{
			// Resolve the request as failed, as FinishAsyncWrite does for a background write. Otherwise the waiting task reads the result of the operation before
			fileSuccess = false;
			fileHandle = noFileHandle;
			fileOffset = 0;
			fileOperation = FileOperation::none;
			fileSemaphore.Give();
		}
	}
	MassStorage::InvalidateAllFiles();
	numOpenFiles = 0;

	// End the work of every channel. Only the main task changes the stack of a GB, so the abort of every channel is recorded here and the main task
	// applies it at the start of its next spin, as it applies InvalidateChannel. There it runs after the emergency stop that the caller has requested,
	// which runs AbortPrint for every GB. The epoch of each channel is unknown until the SBC tags a packet of the channel again, and the epochs of
	// the codes on the stacks are voided
	for (size_t i = 0; i < NumGCodeChannels; i++)
	{
		GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(i));
		if (gb != nullptr)											// skip GBs that are not available due to the build configuration
		{
			gb->ResetChannelEpoch(false);
			RecordChannelAbort(*gb, true);
		}
	}

	// Don't cache any messages if they cannot be sent. This comes after the record, so that a reply of a code of the ended connection that the
	// main task queues meanwhile is either released here or dropped by HandleGCodeReply
	{
		MutexLocker lock(gcodeReplyMutex);
		gcodeReply.ReleaseAll();
	}

	// Abort the print (if applicable)
	printAborted = true;

	// Turn off all the heaters
	reprap.GetHeat().SwitchOffAll(true);

	// The main task runs the disconnect script on the SBC channel, and only after it has applied the records above (see FillBuffer)
	disconnectScriptPending = true;
}

// Record the abort of a channel: when the SBC aborts the channel (InvalidateChannel) and for every channel when the connection is lost
// (InvalidateResources). The main task may be in the middle of changing the GB, so it applies the abort at the start of its next spin
// (ApplyRecordedAborts). So the abort is never refused, and nothing of the channel is sent to the SBC until then. The codes that the SBC sends
// from now on are kept, even if a macro request invalidated the GB. A lost connection also voids the epochs of the codes on the stack
void SbcInterface::RecordChannelAbort(GCodeBuffer& gb, bool connectionLost) noexcept
{
	gb.Invalidate(false);
	gb.SetAbortRecorded(true);
	if (connectionLost)
	{
		// The codes on the stack belong to the connection that has ended: their epochs count as invalid and none of their replies is written
		// to the SBC from now on, whatever connection is up when they reply (IsReplyToCodeOfEndedConnection)
		gb.SetConnectionEndRecorded();
	}
	whenAbortRecorded = millis();
	reprap.GetGCodes().ChannelAbortRecorded();

	// End a macro wait with an error, so that the main task gets to the start of its next spin. A request that has not gone out yet is void
	// as well, as in GCodeBuffer::Reset
	if (gb.IsWaitingForMacro())
	{
		gb.MacroRequestSent();
		gb.ResolveMacroRequest(true, false);
	}
}

// End everything of a channel that the SBC has dropped, so that nothing of it is reported to the SBC afterwards. Called by the main task when it
// applies a recorded abort, with the GB mutex held, after the record has ended a macro wait and after the apply has voided what the SBC task reads
// without the GB mutex. A code that is still being executed at the base level is neither stopped nor reset, and its state machine goes on with
// its next step
void SbcInterface::InvalidateChannel(GCodeBuffer& gb) noexcept
{
	gb.MacroRequestSent();											// a macro request that has not gone out yet is void
	if (gb.IsSendRequested() || gb.IsExecutingOnSbc())
	{
		gb.SetFinished(true);										// so is a code to be executed by the SBC, sent or not
	}

	// Note that we do not call StopPrint here or set any other variables; DSF already does that
	GCodes& gcodes = reprap.GetGCodes();
	const bool pauseCommitted = gcodes.PauseSequenceAborted(gb);	// don't get stuck in "pausing" if this abort tears down the pause sequence
	gcodes.AbortStateMachine(gb);
	gb.AbortFile(true);
	if (pauseCommitted)
	{
		gcodes.UnlockAll(gb);										// the discarded frame would have released the movement locks it took for the pause, and resuming needs them
	}
	gb.FileAbortSent();												// DSF has aborted its files itself
	gb.SetFailedMacroPending(false);								// AbortFile has popped a macro that failed on the SBC as well

	// Close a message box left at the base level as cancelled, without the abort flag that would make the main task stop the print
	gb.MessageAcknowledged(true, false, 0, ExpressionValue());
	gb.MessagePromptSent();
	gb.MessageAcknowledgementSent();

	// Release the locks of an idle GB. Those of a code that is still being executed stay until it has finished, e.g. G28 still needs its axes
	if (gb.IsCompletelyIdle())
	{
		gcodes.UnlockAll(gb);
	}
}

// Write an array value as JSON for an answer to the SBC whose other data is otherDataLength bytes long. Return false if fewer output buffers are free
// than an answer as long as a transfer needs, so the request must wait. Else return true, with the JSON in json, or null if the answer is too long for a transfer
bool SbcInterface::MakeJsonAnswer(OutputBuffer *_ecv_null &json, const ExpressionValue& val, size_t otherDataLength) THROWS(GCodeException)
{
	if (OutputBuffer::GetFreeBuffers() < MinimumBuffersForSbcJson || !OutputBuffer::Allocate(json))
	{
		json = nullptr;
		return false;
	}

	try
	{
		ObjectExplorationContext context;
		if (val.GetType() == TypeCode::HeapArray)
		{
			ReportHeapArrayAsJson(json, context, nullptr, val.ahVal, "");
		}
		else
		{
			// Object model arrays need to be output differently
			context.AddIndex(val.param >> 8);
			val.omVal->ReportItemAsJsonFull(json, context, nullptr, val, "");
		}
	}
	catch (const GCodeException&)
	{
		OutputBuffer::ReleaseAll(json);
		throw;
	}

	// With MinimumBuffersForSbcJson buffers free, the JSON overflows them only if it is longer than a transfer
	if (json->HadOverflow() || otherDataLength + json->Length() > MaxSbcAnswerDataLength)
	{
		OutputBuffer::ReleaseAll(json);
	}
	return true;
}

// Apply the channel epoch to a packet of the SBC that belongs to the work of a channel, before anything of the packet is done. While the epoch
// of the channel is unknown, a tagged packet sets it. Return true if the packet must be dropped, because the abort gate of the channel is set
// or the packet is tagged with another epoch. A dropped packet gets no answer and is not requested again, because the SBC has ended its work
bool SbcInterface::IsDroppedByEpoch(GCodeBuffer& gb, const PacketHeader& packet) noexcept
{
	const uint16_t tag = packet.resendPacketId;
	const bool tagged = (tag & ChannelEpochTagged) != 0;
	const uint8_t epoch = tag & ChannelEpochMask;
	if (tagged && !gb.IsChannelEpochKnown())
	{
		gb.SetChannelEpoch(epoch);
	}

	EpochDrop drop;
	if (gb.IsAbortGateSet())
	{
		numGatedPackets++;
		drop = EpochDrop::gated;
	}
	else if (tagged && epoch != gb.GetChannelEpoch())
	{
		if (ChannelEpochFollows(epoch, gb.GetChannelEpoch()))
		{
			numAheadPackets++;
			drop = EpochDrop::ahead;
		}
		else
		{
			numStalePackets++;
			drop = EpochDrop::stale;
		}
	}
	else
	{
		return false;
	}

	lastDrop = drop;
	lastDropChannel = gb.GetChannel().RawValue();
	lastDropRequest = packet.request;
	return true;
}

// Apply the channel aborts and the ends of connections that the SBC task has recorded. This is called by the main task at the start of its spin.
// A macro that failed on the SBC is popped by the main task in SpinGCodeBuffer, unless the abort of its channel pops it first
void SbcInterface::ApplyRecordedAborts() noexcept
{
	for (size_t i = 0; i < NumGCodeChannels; i++)
	{
		GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(i));
		if (gb != nullptr && (gb->IsAbortRecorded() || gb->IsConnectionEndRecorded()))
		{
			MutexLocker locker(gb->mutex);

			// The SBC task records without the GB mutex. Take the record before applying it, so that a record that comes in meanwhile stays set and
			// is applied in the next spin. Both flags are taken at once, because InvalidateResources records an abort and the end of the connection
			// together. The SBC task keeps off the GB while the abort is recorded, but it reads a few flags of the GB without the mutex, so those
			// are voided here too: a closal that has not gone out yet (DSF has dropped its macro files), the invalidation of the GB (the event that
			// set it is void) and the pause report of a print file channel (DSF aborts the print when it aborts that channel)
			bool aborted, connectionLost;
			{
				TaskCriticalSectionLocker lock;
				aborted = gb->IsAbortRecorded();
				connectionLost = gb->IsConnectionEndRecorded();
				gb->SetAbortRecorded(false);
				gb->ConnectionEndApplied();
				if (aborted)
				{
					gb->MacroFileClosedSent();
					gb->Invalidate(false);
					if (gb->IsFileChannel())
					{
						reportPause = false;
					}
				}
			}

			if (aborted)
			{
				InvalidateChannel(*gb);

				// A code from the SBC that is still being executed now replies on the level that AbortFile has left. DSF has dropped it, so its replies
				// are surplus unless they carry its epoch. None of the replies of a code of a lost connection is written anyway (IsCodeOfEndedConnection)
				if (!connectionLost && gb->LatestMachineState().lastCodeFromSbc && !gb->IsCompletelyIdle())
				{
					gb->MarkReplyVoid();
				}

				const uint32_t applyDelay = millis() - whenAbortRecorded;
				if (applyDelay > maxAbortApplyDelay)
				{
					maxAbortApplyDelay = applyDelay;
				}
			}

			// The connection has been lost. Only the main task changes the stack, so it applies that to the levels of the codes on it here
			if (connectionLost)
			{
				gb->EndConnectionOfCodes();
			}
		}
	}
}

void SbcInterface::Diagnostics(const StringRef& reply) noexcept
{
	reply.copy( "=== SBC interface ===");
	if (isConnected)
	{
		transfer.Diagnostics(reply);
	}
	else
	{
		reply.lcat("Not connected");
	}
	reply.lcatf("State: %d, disconnects: %" PRIu32 ", timeouts: %" PRIu32 " total, %" PRIu32 " by SBC", (int)state, numDisconnects, numTimeouts, numSbcTimeouts);
	reply.lcatf("Buffer RX/TX: %d/%d-%d, open files: %u", (int)rxPointer, (int)txPointer, (int)txEnd, numOpenFiles);
	reply.lcatf("Channel epochs: dropped %" PRIu32 " stale, %" PRIu32 " ahead, %" PRIu32 " gated, %" PRIu32 " repeated aborts, longest abort apply %" PRIu32 "ms",
					numStalePackets, numAheadPackets, numGatedPackets, numRepeatedAborts, maxAbortApplyDelay);
	if (lastDrop != EpochDrop::none)
	{
		reply.catf(", last dropped %s request %u on channel %s",
					(lastDrop == EpochDrop::stale) ? "stale" : (lastDrop == EpochDrop::ahead) ? "ahead" : "gated", (unsigned int)lastDropRequest, GCodeChannel(lastDropChannel).ToString());
	}
#ifdef TRACK_FILE_CODES
	reply.lcatf("File codes read/handled: %d/%d, file macros open/closing: %d %d", (int)fileCodesRead, (int)fileCodesHandled, (int)fileMacrosRunning, (int)fileMacrosClosing);
#endif
}

GCodeResult SbcInterface::HandleM576(GCodeBuffer& gb, const StringRef& reply) THROWS(GCodeException)
{
	if (gb.GetCommandFraction() == 1)
	{
#if SUPPORTS_SBC_OVER_USB
		if (IsConnected())
		{
			reply.copy("SBC interface already connected");
			return GCodeResult::error;
		}
		if (!gb.Seen('P'))
		{
			reply.copy("Protocol version parameter P required");
			return GCodeResult::error;
		}
		const uint16_t protocolVersion = (uint16_t)gb.GetUIValue();
		if (protocolVersion != SbcProtocolVersion)
		{
			reply.printf("Unsupported protocol version %u (expected %u)", protocolVersion, SbcProtocolVersion);
			return GCodeResult::error;
		}
		return reprap.SwitchToUsbSbcMode(gb, reply);
#else
		reply.copy("USB SBC mode not supported on this board");
		return GCodeResult::error;
#endif
	}

	if (gb.GetCommandFraction() == 2)
	{
		String<StringLength256> script;
		bool seenScript = false;
		gb.TryGetQuotedString('P', script.GetRef(), seenScript, true);
		if (seenScript)
		{
			char *_ecv_array _ecv_null newScript = nullptr;
			if (!script.IsEmpty())
			{
				newScript = new char[script.strlen() + 1];
				strcpy(newScript, script.c_str());
			}
			ReplaceObject(disconnectScript, newScript);
		}
		else if (disconnectScript != nullptr)
		{
			reply.printf("SBC disconnect script \"%s\"", disconnectScript);
		}
		else
		{
			reply.copy("No SBC disconnect script set");
		}
		return GCodeResult::ok;
	}

	bool seen = false;

	if (gb.Seen('S'))
	{
		uint32_t sParam = gb.GetUIValue();
		if (sParam > SbcConnectionTimeout)
		{
			reply.printf("SBC transfer delay must not exceed %" PRIu32 "ms", SbcConnectionTimeout);
			return GCodeResult::error;
		}
		maxDelayBetweenTransfers = sParam;
		seen = true;
	}

	if (gb.Seen('P'))
	{
		numMaxEvents = gb.GetUIValue();
		seen = true;
	}

	if (gb.Seen('B'))
	{
		burstModeWindow = gb.GetUIValue();
		seen = true;
	}

	if (gb.Seen('D'))
	{
		burstModeDelay = gb.GetUIValue();
		seen = true;
	}

	if (!seen)
	{
		reply.printf("Max delay between full SBC transfers %" PRIu32 "ms, max events before skip: %" PRIu32 ", burst window: %" PRIu32 "ms, burst delay: %" PRIu32 "ms",
			maxDelayBetweenTransfers, numMaxEvents, burstModeWindow, burstModeDelay);
	}
	return GCodeResult::ok;
}

#if SUPPORTS_SBC_OVER_USB

void SbcInterface::RequestUsbSwitch(SerialCDC *dev, unsigned int usbDevIndex) noexcept
{
	pendingUsbDevice = dev;
	usbDeviceIndex = usbDevIndex;
	sbcTask->Give(NotifyIndices::SbcInterface);		// wake the SBC task directly, bypassing IsConnected() check in EventOccurred
}

// Freeze the SBC task so a deliberate USB teardown isn't undone by its connection-loss recovery,
// which would EndDirectMode and ReinitUsbDevice and so re-attach the device. No-op when the SBC
// task itself is the caller, as it cannot suspend itself
void SbcInterface::Suspend() noexcept
{
	if (sbcTask != nullptr && TaskBase::GetCallerTaskHandle() != sbcTask)
	{
		sbcTask->Suspend();
	}
}

#endif

bool SbcInterface::FillBuffer(GCodeBuffer &gb) noexcept
{
	if (gb.IsInvalidated() || gb.IsMacroFileClosed() || gb.IsMessageAcknowledged() || gb.IsFailedMacroPending() ||
		gb.IsAbortRequested() || (reportPause && gb.IsFileChannel()) ||
		(gb.LatestMachineState().waitingForAcknowledgement && gb.IsMessagePromptPending()))
	{
		// Don't process codes that are supposed to be suspended...
		return false;
	}

	// The abort that InvalidateResources has recorded must be applied before the script starts
	if (gb.GetChannel() == GCodeChannel::SBC && !gb.IsRecordPending() && disconnectScriptPending.exchange(false) && disconnectScript != nullptr)
	{
		gb.PutAndDecode(disconnectScript);
		return true;
	}

	bool gotCommand = false, needBuffer = false;
	{
		// The whole walk must be atomic: readPointer is a cursor into variable-length records, so a concurrent defragment would invalidate it.
		// The codes of a channel whose abort or failed macro is recorded wait until the main task has applied it. This is checked here, because
		// the SBC task records either before it stores the next code
		TaskCriticalSectionLocker locker;
		if (!gb.IsRecordPending() && (rxPointer != txPointer || txEnd != 0))
		{
			bool updateRxPointer = true;
			uint16_t readPointer = rxPointer;
			do
			{
				BufferedCodeHeader *bufHeader = reinterpret_cast<BufferedCodeHeader*>(codeBuffer + readPointer);
				readPointer += sizeof(BufferedCodeHeader);
				const CodeHeader *codeHeader = reinterpret_cast<const CodeHeader*>(codeBuffer + readPointer);
				readPointer += bufHeader->length;

				RRF_ASSERT(bufHeader->length > 0);
				RRF_ASSERT(readPointer <= SbcCodeBufferSize);

				if (bufHeader->isPending)
				{
					if (gb.GetChannel().RawValue() == codeHeader->channel)
					{
						if (!gb.HasBuffer())
						{
							needBuffer = true;			// cannot allocate with the scheduler suspended
							break;
						}

#ifdef TRACK_FILE_CODES
						if (gb.IsFileChannel() && gb.GetCommandLetter() != 'Q')
						{
							fileMacrosRunning -= fileMacrosClosing;
							fileMacrosClosing = 0;
							if (fileCodesRead > fileCodesHandled + fileMacrosRunning)
							{
								// Note that we cannot use MessageF here because the task scheduler is suspended
								OutputBuffer *buf;
								if (OutputBuffer::Allocate(buf))
								{
									String<StringLength100> codeString;
									gb.PrintCommand(codeString.GetRef());
									buf->printf("Code %s did not return a code result, delta %d, running macros %d\n", codeString.c_str(), fileCodesRead - fileCodesHandled - fileMacrosRunning, fileMacrosRunning);
									gcodeReply.Push(buf, WarningMessage);
								}
								fileCodesRead = fileCodesHandled - fileMacrosRunning;
							}
							fileCodesRead++;
						}
#endif

						// Process the next binary G-code
						gb.PutBinary(reinterpret_cast<const uint32_t *>(codeHeader), bufHeader->length / sizeof(uint32_t), bufHeader->codeEpoch);
						bufHeader->isPending = false;

						// Check if we can reset the ring buffer pointers
						if (updateRxPointer)
						{
							sendBufferUpdate = true;
							if (readPointer == txPointer && txEnd == 0)
							{
								// Buffer completely read, reset RX/TX pointers
								txPointer = 0;
								rxPointer = 0;
							}
							else if (readPointer == txEnd)
							{
								// Read last code before overlapping, restart from the beginning
								txEnd = 0;
								rxPointer = 0;
							}
							else
							{
								// Code has been read, move on to the next one
								rxPointer = readPointer;
							}
						}

						gotCommand = true;
						break;
					}
					updateRxPointer = false;
				}

				if (readPointer == txEnd)
				{
					if (updateRxPointer)
					{
						// Skipped non-pending codes, restart from the beginning
						txEnd = 0;
						rxPointer = 0;
						sendBufferUpdate = true;
					}

					// About to overlap, continue from the start
					readPointer = 0;
				}
			} while (readPointer != txPointer);
		}
	}

	if (needBuffer)
	{
		gb.AllocateBinaryBuffer();			// the code stays pending for the next call
	}

	if (gotCommand)
	{
		gb.DecodeCommand();
		return true;
	}
	return false;
}

bool SbcInterface::FileExists(const char *filename) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	filePath = filename;
	if (!DoFileOperation(FileOperation::checkFileExists))
	{
		reprap.GetPlatform().MessageF(ErrorMessage, "Timeout while trying to check if file %s exists\n", filename);
		return false;
	}

	// Return the result
	return fileSuccess;
}

bool SbcInterface::DeleteFileOrDirectory(const char *fileOrDirectory, bool recursive) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	filePath = fileOrDirectory;
	if (!DoFileOperation(recursive ? FileOperation::deleteFileOrDirectoryRecursively : FileOperation::deleteFileOrDirectory))
	{
		reprap.GetPlatform().MessageF(ErrorMessage, "Timeout while trying to delete %s\n", fileOrDirectory);
		return false;
	}

	// Return the result
	return fileSuccess;
}

bool SbcInterface::SecureDeleteFile(const char *filename) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	filePath = filename;
	if (!DoFileOperation(FileOperation::secureDeleteFile))
	{
		reprap.GetPlatform().MessageF(ErrorMessage, "Timeout while trying to securely delete %s\n", filename);
		return false;
	}

	// Return the result
	return fileSuccess;
}

// Read part of a directory listing into the given buffer, returning the number of bytes read.
// endOfList is set when the returned data includes the final entry of the directory
size_t SbcInterface::GetFileList(const char *directory, uint32_t startIndex, char *buffer, size_t bufferLength, bool& endOfList) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		endOfList = true;
		return 0;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	filePath = directory;
	fileOffset = startIndex;
	fileReadBuffer = buffer;
	fileBufferLength = bufferLength;
	if (!DoFileOperation(FileOperation::getFileList))
	{
		reprap.GetPlatform().MessageF(ErrorMessage, "Timeout while trying to list %s\n", directory);
		endOfList = true;
		return 0;
	}

	// Return the result
	endOfList = fileListEndOfList;
	return fileSuccess ? fileBufferLength : 0;
}

FileHandle SbcInterface::OpenFile(const char *filename, OpenMode mode, FilePosition& fileLength, uint32_t preAllocSize) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	filePath = filename;
	filePreAllocSize = preAllocSize;
	FileOperation op;
	switch (mode)
	{
	case OpenMode::read:
		op = FileOperation::openRead;
		break;

	case OpenMode::write:
	case OpenMode::writeWithCrc:
		op = FileOperation::openWrite;
		break;

	case OpenMode::append:
		op = FileOperation::openAppend;
		break;

	default:
		filePath = nullptr;
		REPORT_INTERNAL_ERROR;
		return noFileHandle;
	}

	if (!DoFileOperation(op))
	{
		fileLength = 0;
		reprap.GetPlatform().MessageF(ErrorMessage, "Timeout while trying to open file %s\n", filename);
		return noFileHandle;
	}

	// Update the file length and return the handle
	fileLength = fileOffset;
	return fileHandle;
}

int SbcInterface::ReadFile(FileHandle handle, char *buffer, size_t bufferLength) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	fileHandle = handle;
	fileReadBuffer = buffer;
	fileBufferLength = bufferLength;
	if (!DoFileOperation(FileOperation::read))
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to read from file\n");
		return -1;
	}

	// Return the number of bytes read
	return fileSuccess ? (int)fileOffset : -1;
}

bool SbcInterface::WriteFile(FileHandle handle, const char *buffer, size_t bufferLength) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	fileHandle = handle;
	fileWriteBuffer = buffer;
	fileBufferLength = bufferLength;
	if (!DoFileOperation(FileOperation::write))
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to write to file\n");
		return false;
	}

	// Return the result
	return fileSuccess;
}

// Hand a full write buffer to the SBC task to be written in the background. The SBC task releases the buffer when the write
// is complete and sets errorFlag if it failed. Returns false if the request could not be posted, in which case the caller keeps the buffer
bool SbcInterface::WriteFileAsync(FileHandle handle, FileWriteBuffer *buffer, std::atomic<bool>& errorFlag) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	if (!WaitForFileSlot())
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to write to file\n");
		return false;
	}

	asyncWriteBuffer = buffer;
	asyncWriteHandle = handle;
	asyncWriteData = buffer->Data();
	asyncWriteLength = buffer->BytesStored();
	asyncWriteErrorFlag = &errorFlag;
	PostFileOperation(FileOperation::writeAsync);
	return true;
}

void SbcInterface::WaitForAsyncWrite() noexcept
{
	MutexLocker locker(fileMutex);
	(void)WaitForFileSlot();
}

bool SbcInterface::SeekFile(FileHandle handle, FilePosition offset) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	fileHandle = handle;
	fileOffset = offset;
	if (!DoFileOperation(FileOperation::seek))
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to seek in file\n");
		return false;
	}

	// Return the result
	return fileSuccess;
}

bool SbcInterface::TruncateFile(FileHandle handle) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return false;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);

	fileHandle = handle;
	if (!DoFileOperation(FileOperation::truncate))
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to truncate file\n");
		return false;
	}

	// Return the result
	return fileSuccess;
}

void SbcInterface::CloseFile(FileHandle handle) noexcept
{
	// Don't do anything if the SBC is not connected
	if (!IsConnected())
	{
		return;
	}

	// Set up the request content
	MutexLocker locker(fileMutex);
	fileHandle = handle;

	if (!DoFileOperation(FileOperation::close))
	{
		reprap.GetPlatform().Message(ErrorMessage, "Timeout while trying to close file\n");
	}
}

// Wait until the file operation slot is no longer occupied by a background write
// Return false if we timed out waiting for it. Caller must own fileMutex
bool SbcInterface::WaitForFileSlot() noexcept
{
	// Every file operation of another task may wait for the SBC task from here on. The SBC task takes the locks of the object model when it
	// answers DSF, so it would wait for a write lock of the caller until the caller's request has timed out
	if (TaskBase::GetCallerWriteLocksHeld() != 0)
	{
		REPORT_INTERNAL_ERROR;
	}

	// The semaphore may still be signalled from an earlier write nobody waited for, so loop until the slot is actually free
	while (fileOperation == FileOperation::writeAsync)
	{
		if (!asyncWriteSemaphore.Take(SbcMaxRequestTime))
		{
			return false;
		}
	}
	return true;
}

// Hand a file operation to the SBC task. Caller must own fileMutex and set up the appropriate parameters before calling this
void SbcInterface::PostFileOperation(FileOperation f) noexcept
{
	fileOperation = f;
	fileOperationPending.store(true, std::memory_order_release);

	// Let the SBC task process this request as quickly as possible
	const bool isDelaying = delaying.exchange(false);
	if (isDelaying)
	{
		sbcTask->Give(NotifyIndices::SbcInterface);
	}
}

// Ask the SBC task to do a file operation and wait for it to finish
// Return true if the SBC task gave us a response, false if we timed out waiting for it
// Caller must own fileMutex and set up the appropriate parameters before calling this
bool SbcInterface::DoFileOperation(FileOperation f) noexcept
{
	if (!WaitForFileSlot())
	{
		return false;
	}

	PostFileOperation(f);
	const bool rslt = fileSemaphore.Take(SbcMaxRequestTime);
	if (!rslt)
	{
		fileOperation = FileOperation::none;
		fileOperationPending.store(false, std::memory_order_release);
		return fileSemaphore.Take(0);		// a reply that came in before fileOperation was cleared still answers this request
	}
	return rslt;
}

// Called by the SBC task when a background write has finished or been abandoned
void SbcInterface::FinishAsyncWrite(bool success) noexcept
{
	if (!success)
	{
		*asyncWriteErrorFlag = true;
	}
	MassStorage::ReleaseWriteBuffer(asyncWriteBuffer);
	asyncWriteBuffer = nullptr;
	fileOperation = FileOperation::none;
	asyncWriteSemaphore.Give();
}

void SbcInterface::HandleGCodeReply(MessageType mt, const char *reply) noexcept
{
	if (!IsConnected())
	{
		return;
	}

#ifdef TRACK_FILE_CODES
	if ((mt & ((1u << GCodeChannel::File) | (1u << GCodeChannel::File2))) != 0)
	{
		fileCodesHandled++;
	}
#endif

	MutexLocker lock(gcodeReplyMutex);
	if (IsReplyToCodeOfEndedConnection(mt))
	{
		return;
	}

	OutputBuffer *buffer = gcodeReply.GetLastItem();
	if (buffer != nullptr && mt == gcodeReply.GetLastItemType() && (mt & PushFlag) != 0 && !buffer->IsReferenced())
	{
		// Try to save some space by combining segments that have the Push flag set
		buffer->cat(reply);
	}
	else if (reply[0] != 0 && OutputBuffer::Allocate(buffer))
	{
		// Attempt to allocate one G-code buffer per non-empty output message
		buffer->cat(reply);
		gcodeReply.Push(buffer, mt);
	}
	else
	{
		// Store nullptr to indicate an empty response. This way many OutputBuffer references can be saved
		gcodeReply.Push(nullptr, mt);
	}
	EventOccurred();
}

void SbcInterface::HandleGCodeReply(MessageType mt, OutputBuffer *buffer) noexcept
{
	if (!IsConnected())
	{
		OutputBuffer::ReleaseAll(buffer);
		return;
	}

#ifdef TRACK_FILE_CODES
	if ((mt & ((1u << GCodeChannel::File) | (1u << GCodeChannel::File2))) != 0)
	{
		fileCodesHandled++;
	}
#endif

	MutexLocker lock(gcodeReplyMutex);
	if (IsReplyToCodeOfEndedConnection(mt))
	{
		OutputBuffer::ReleaseAll(buffer);
		return;
	}

	gcodeReply.Push(buffer, mt);
	EventOccurred();
}

// Check if a message is a reply to a code from the SBC that belongs to a connection that has ended (GCodeBuffer::IsCodeOfEndedConnection). None of
// its replies is written to the SBC, whatever connection is up when it replies. Every code reply to the SBC passes here or, for the reply that the
// write phase sends for an aborted macro, is checked here before it is written. When called from HandleGCodeReply, the caller holds gcodeReplyMutex,
// which InvalidateResources takes after it has recorded the end of the connection, so no such reply is queued after the queue has been released
bool SbcInterface::IsReplyToCodeOfEndedConnection(MessageType mt) const noexcept
{
	if ((mt & BinaryCodeReplyFlag) != 0)
	{
		const uint32_t destinations = (uint32_t)mt & (uint32_t)DestinationsMask;
		for (size_t c = 0; c < NumGCodeChannels; c++)
		{
			if (destinations == (1u << c))
			{
				const GCodeBuffer * const gb = reprap.GetGCodes().GetGCodeBuffer(GCodeChannel(c));
				return gb != nullptr && gb->IsCodeOfEndedConnection();
			}
		}
	}
	return false;
}

void SbcInterface::EventOccurred(bool timeCritical) noexcept
{
	if (!IsConnected())
	{
		return;
	}

	// Increment the number of events
	if (timeCritical)
	{
		numEvents = numMaxEvents;
	}
	else
	{
		numEvents++;
	}

	// Stop delaying if the next transfer is time-critical
	if (numEvents >= numMaxEvents)
	{
		const bool isDelaying = delaying.exchange(false);
		if (isDelaying)
		{
			sbcTask->Give(NotifyIndices::SbcInterface);
		}
	}
}

void SbcInterface::DefragmentBufferedCodes() noexcept
{
	TaskCriticalSectionLocker locker;
	if (rxPointer != txPointer || txEnd != 0)
	{
		const uint16_t bufferSpace = (txEnd == 0) ? max<uint16_t>(rxPointer, SbcCodeBufferSize - txPointer) : rxPointer - txPointer;
		if (bufferSpace > MaxGCodeBinaryLength)
		{
			// There is still enough space left for at least one more code, don't worry about fragmentation yet
			return;
		}

		if (txEnd == 0)
		{
			// Ring buffer data is sequential (rxPointer..txPointer, txEnd=0)
			(void)DefragmentCodeBlock(rxPointer, txPointer);
		}
		else
		{
			// Ring buffer overlapped (rxPointer..txEnd, 0..txPointer)
			const bool tailDefragmented = DefragmentCodeBlock(rxPointer, txEnd);
			if (txEnd == rxPointer)
			{
				// The tail block contained no pending codes so DefragmentCodeBlock left txEnd == rxPointer, which is not a valid encoding.
				// Return to sequential mode, else the buffer walks in FillBuffer and InvalidateBufferedCodes would run off the end of the buffer
				rxPointer = 0;
				txEnd = 0;
				sendBufferUpdate = true;
			}
			else if (!tailDefragmented &&
				!DefragmentCodeBlock(0, txPointer) &&
				SbcCodeBufferSize - (size_t)txEnd > MaxGCodeBinaryLength)
			{
				size_t endBufferSize = txEnd - rxPointer;
				memmoveu32(reinterpret_cast<uint32_t*>(codeBuffer + SbcCodeBufferSize - endBufferSize), reinterpret_cast<uint32_t*>(codeBuffer + rxPointer), endBufferSize / sizeof(uint32_t));
				rxPointer = SbcCodeBufferSize - endBufferSize;
				txEnd = SbcCodeBufferSize;
				sendBufferUpdate = true;
			}
		}
	}
}

// Defragment a specific block of the code buffer and update the end of it
bool SbcInterface::DefragmentCodeBlock(uint16_t start, volatile uint16_t &end) noexcept
{
	char *gapStart = nullptr;
	for (uint16_t readPointer = start; readPointer != end;)
	{
		BufferedCodeHeader *bufHeader = reinterpret_cast<BufferedCodeHeader *>(codeBuffer + readPointer);
		size_t bufSize = sizeof(BufferedCodeHeader) + bufHeader->length;
		readPointer += bufSize;

		if (bufHeader->isPending)
		{
			if (gapStart != nullptr)
			{
				size_t gapSize = reinterpret_cast<const char *>(bufHeader) - gapStart;
				if (gapSize >= bufSize)
				{
					// Gap size is big enough to accommodate the next code
					memcpyu32(reinterpret_cast<uint32_t*>(gapStart), reinterpret_cast<uint32_t *>(bufHeader), bufSize / sizeof(uint32_t));		// requires incrementing copy order
					gapStart += bufSize;
				}
				else
				{
					// Gap size is too small. Move the remaining buffer but only once per run
					memcpyu32(reinterpret_cast<uint32_t*>(gapStart), reinterpret_cast<uint32_t *>(bufHeader), (codeBuffer + end - reinterpret_cast<const char *>(bufHeader)) / sizeof(uint32_t));
					readPointer = (uint16_t)(gapStart - codeBuffer + bufSize);
					gapStart = nullptr;
					end -= gapSize;
					sendBufferUpdate = true;
					return true;
				}
			}
		}
		else if (gapStart == nullptr)
		{
			gapStart = reinterpret_cast<char *>(bufHeader);
		}
	}

	if (gapStart != nullptr)
	{
		end = (uint16_t)(gapStart - codeBuffer);
		sendBufferUpdate = true;
		return true;
	}
	return false;
}

void SbcInterface::InvalidateBufferedCodes(GCodeChannel channel) noexcept
{
	TaskCriticalSectionLocker locker;
	if (rxPointer != txPointer || txEnd != 0)
	{
		bool updateRxPointer = true;
		uint16_t readPointer = rxPointer;
		do
		{
			BufferedCodeHeader *bufHeader = reinterpret_cast<BufferedCodeHeader *>(codeBuffer + readPointer);
			if (bufHeader->isPending)
			{
				const CodeHeader *codeHeader = reinterpret_cast<const CodeHeader*>(codeBuffer + readPointer + sizeof(BufferedCodeHeader));
				if (codeHeader->channel == channel.RawValue())
				{
					bufHeader->isPending = false;
				}
				else
				{
					updateRxPointer = false;
				}
			}
			readPointer += sizeof(BufferedCodeHeader) + bufHeader->length;

			if (updateRxPointer)
			{
				sendBufferUpdate = true;
				if (readPointer == txPointer && txEnd == 0)
				{
					// Buffer is empty again, reset the pointers
					txPointer = 0;
					rxPointer = 0;
					break;
				}
				else if (readPointer == txEnd)
				{
					// Invalidated last code before overlapping, continue from the beginning
					readPointer = 0;
					txEnd = 0;
					rxPointer = 0;
				}
				else
				{
					// Invalidated next code
					rxPointer = readPointer;
				}
			}
			else if (readPointer == txEnd)
			{
				// About to overlap, continue from the start
				readPointer = 0;
			}
		} while (readPointer != txPointer);
	}
}

#endif
