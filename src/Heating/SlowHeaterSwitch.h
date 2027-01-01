/*
 * SlowHeaterSwitch.h
 *
 * Time-proportioning control of a mains heater that may be switched on only rarely, to limit the flicker it causes (M950 H C W).
 */

#ifndef SRC_HEATING_SLOWHEATERSWITCH_H_
#define SRC_HEATING_SLOWHEATERSWITCH_H_

#include <RepRapFirmware.h>

class GCodeBuffer;

// What a heater does to the mains when it is switched, from the W parameter of M950
struct MainsLoad
{
	static constexpr size_t NumPhases = 3;
	static constexpr float MinVoltageChange = 0.151;						// 200W at 230V and 0.4 ohms. Below this Pst is less than 0.6 at any switching frequency:
																			// the eye is most sensitive to 1052 changes/min, where 0.276% gives Pst 1.
	float voltageChange = 0.0;												// percent, zero if not known
	uint8_t phases = 0;														// bitmap of the phases that the heater is connected to

	bool NeedsSlowSwitching() const noexcept { return voltageChange >= MinVoltageChange; }
	void Read(GCodeBuffer& gb) THROWS(GCodeException);						// Read power:voltage:impedance:phase after the parameter letter has been seen
};

// The heater is on or off, never pulsed. It heats up without a break, then it holds the temperature with one on phase and one off phase per period.
// Two switch-ons are always at least one period apart, so that no window of 10 minutes sees more than GetMaxSwitchOns() of them.
// Only the Heat task calls Control(). Any task and the tick ISR may switch the heater off, so SetOutput(false) must do no more than record it.
class SlowHeaterSwitch
{
public:
	explicit SlowHeaterSwitch(const MainsLoad& load) noexcept;
	~SlowHeaterSwitch();
	SlowHeaterSwitch(const SlowHeaterSwitch&) = delete;

	// The flicker of all heaters on the same phase adds up, so they share the period, which gets longer with each of them
	uint32_t GetPeriod() const noexcept;									// milliseconds
	bool IsPeriodTooLong() const noexcept { return GetPeriod() > MaxPeriod; }

	// Decide whether the heater should be on. expectedPwm is what the model says is needed to hold the target temperature.
	bool Control(uint32_t now, float temperature, float derivative, float target, float temperatureLimit, float expectedPwm, float heatingRate, float deadTime) noexcept;
	void Stop() noexcept { phase = Phase::stopped; integral = 0.0; }		// The heater is off, start afresh next time
	void SetOutput(bool on) noexcept;										// Record what was written to the heater port

	bool IsOutputOn() const noexcept { return outputOn; }
	bool IsHolding() const noexcept { return phase == Phase::holding; }
	float GetHoldingPwm() const noexcept { return min<float>((float)onTime/(float)GetPeriod(), 1.0); }	// The mean PWM over the current period
	float GetIntegral() const noexcept { return integral; }
	float GetMeanTemperature(float temperature) const noexcept { return (IsHolding() && haveMean) ? lastMean : temperature; }
	void AppendDetails(const StringRef& reply) const noexcept;

private:
	enum class Phase : uint8_t { stopped, heating, cooling, holding };

	static constexpr uint32_t MinPeriod = 5 * 1000, MaxPeriod = 120 * 1000;
	static constexpr uint32_t MinEdgeDistance = 1000;						// the flicker formula holds for voltage changes at least 1 second apart
	static constexpr float MaxFlicker = 0.576;								// the Pst that we choose the period for. The limit of Plt is 0.65, and the formula is only good to 10%.

	static constexpr uint32_t Window = 600 * 1000;							// EN 61000-3-3 observes the short term flicker for 10 minutes
	static constexpr uint32_t MinPhaseTime = 2000;							// shorter on and off phases are carried into the next period
	static constexpr size_t MaxSwitchOns = Window/MinPeriod;
	static constexpr float MaxOvershoot = 4.0;								// switch off early if we are this much too hot
	static constexpr float MaxUndershoot = 6.0;								// return to continuous heating if we are this much too cold
	static constexpr float LimitMargin = 1.0;								// how far we stay below the temperature at which a heater monitor triggers

	static float GetFlickerTime(float voltageChange) noexcept;
	size_t GetMaxSwitchOns() const noexcept { return (Window - 1)/GetPeriod() + 1; }
	uint32_t GetSwitchOnTime(size_t age) const noexcept { return switchOnTimes[(nextSwitchOn + MaxSwitchOns - 1 - age) % MaxSwitchOns]; }
	bool CanSwitchOn(uint32_t now) const noexcept;
	bool IsPhaseQuiet(uint32_t now) const noexcept;
	void Learn(float target, float expectedPwm, float heatingRate) noexcept;
	void StartPeriod(uint32_t now, float pwm) noexcept;

	const float flickerTime;												// seconds of flicker impression time per switch-on and the switch-off that follows
	const uint32_t ownPeriod;												// the period in milliseconds if no other heater is on the same phase
	const uint8_t phases;
	static uint32_t phasePeriods[MainsLoad::NumPhases];						// the sum of ownPeriod of the heaters on each phase
	static volatile uint32_t lastPhaseEdges[MainsLoad::NumPhases];			// when one of these heaters was last switched on or off
	uint32_t periodStart = 0;
	uint32_t onTime = 0;													// how long the heater is on in this period
	int32_t carriedTime = 0;												// on time that was too short to be used, or that we gave in excess
	uint32_t lastSwitchOffTime = 0;
	float integral = 0.0;													// what the model gets wrong, as a PWM value. Kept while we heat up again.
	float lastTarget = 0.0;
	float temperatureSum = 0.0;												// for the mean temperature of this period
	float lastMean = 0.0;													// mean temperature of the last complete period
	uint32_t numTemperatures = 0;
	size_t nextSwitchOn = 0;
	size_t numSwitchOns = 0;												// how many of switchOnTimes are in the window
	uint32_t switchOnTimes[MaxSwitchOns];
	Phase phase = Phase::stopped;
	bool haveMean = false;
	volatile bool outputOn = false;
};

#endif
