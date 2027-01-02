/*
 * MainsSync.h
 *
 *  Follows the half waves of 50Hz mains by means of the ripple that the power supply leaves on VIN
 */

#ifndef SRC_HEATING_MAINSSYNC_H_
#define SRC_HEATING_MAINSSYNC_H_

#include <RepRapFirmware.h>

// The phases in this class are fractions of a half wave of the mains (10ms) in units of 1/2^32, so they wrap round by themselves.
class MainsSync
{
public:
	static constexpr unsigned int PatternLength = 3;			// how many half waves the patterns of the heaters have
	static constexpr float MaxOffset = 2.5;						// ms. Beyond this the zero crossing comes near the time when the outputs change.

	bool Tick(uint16_t vinReading) noexcept;					// Call this every millisecond. Returns true if the number of the half wave has changed.
	unsigned int GetHalfWave() const noexcept { return halfWave; }	// The number of the half wave that starts next, 0 to PatternLength - 1
	bool IsLocked() const noexcept { return locked; }
	float GetMainsFrequency() const noexcept;					// The mains frequency by the clock of this board, valid if we are locked
	void SetHeaterOn(bool on) noexcept { heaterOn = on; }		// Tell whether the heaters take power in the half wave that starts next
	bool IsOffsetValid() const noexcept { return offsetValid; }
	float GetOffset() const noexcept { return offset; }			// How many ms after the highest VIN the power of the heaters starts, -4 to 6, as seen on VIN

private:
	void EndWindow() noexcept;
	void MeasureOffset() noexcept;

	static constexpr unsigned int WindowLength = 300;			// ms. Whole cycles of the 100Hz ripple, of 50Hz and of the pattern of the heaters, so they don't disturb each other.
	static constexpr uint32_t NominalIncrement = 429496730;		// the phase change per millisecond at 50Hz
	static constexpr int32_t MaxIncrementChange = 5153961;		// 1.2%, 49.4 to 50.6Hz. A wider range could make it lock to a wrong frequency.
	static constexpr int32_t MaxPhaseError = 429496730;			// 1ms. A window without a usable signal has any error up to 5ms.
	static constexpr unsigned int WindowsToLock = 10;			// 3 seconds. Noise passes with a probability of 1 in 10 million.
	static constexpr unsigned int WindowsToUnlock = 10;			// more bad windows than good ones

	// The output changes at this phase, 5.5 to 6.5ms after the highest VIN. On the CHX350 the mains cross zero at -0.1 to 2ms, so a zero crossing relay
	// sees a steady signal there. This time depends on the power supply, a Mean Well UHP-500-24. GetOffset() gives -0.1 to 0.4ms there.
	static constexpr uint32_t SwitchPhase = 2362232012;			// 0.55
	static constexpr float MeanSwitchTime = 6.5;				// ms after the highest VIN. The mean is 6.0ms, but VIN and the output are only read every 1ms.
	static constexpr unsigned int OffsetWindows = 100;			// 30 seconds at 1/3 or 2/3 of the power

	int32_t sumCos = 0, sumSin = 0;								// the 100Hz component of VIN in this window
	unsigned int windowPos = 0;
	uint32_t ripplePhase = 0;									// the phase since the highest VIN
	uint32_t increment = NominalIncrement;						// how much the phase changes per millisecond
	uint32_t outputPhase = 0;									// the phase that we use, which is ripplePhase if we are locked
	unsigned int goodWindows = 0, badWindows = 0;
	unsigned int halfWave = 0;
	bool locked = false;

	// The heaters load the mains at 1/3 and 2/3 of their power with the pattern of 3 half waves. We see that on VIN, so we know which half waves the relay passes.
	int32_t vinCos = 0, vinSin = 0, heaterCos = 0, heaterSin = 0;	// the components of VIN and of the heater output with the period of the pattern
	float loadCos = 0.0, loadSin = 0.0, loadPower = 0.0;		// the sums over the windows
	unsigned int loadWindows = 0;
	float offset = 0.0;
	bool heaterOn = false;
	bool offsetValid = false;
};

#endif /* SRC_HEATING_MAINSSYNC_H_ */
