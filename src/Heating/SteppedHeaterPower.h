/*
 * SteppedHeaterPower.h
 *
 * Control of a powerful mains heater in steps of a third of its power, to limit the flicker it causes (M950 H C W).
 */

#ifndef SRC_HEATING_STEPPEDHEATERPOWER_H_
#define SRC_HEATING_STEPPEDHEATERPOWER_H_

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

	bool NeedsSteps() const noexcept { return voltageChange >= MinVoltageChange; }
	void Read(GCodeBuffer& gb) THROWS(GCodeException);						// Read power:voltage:impedance:phase after the parameter letter has been seen
};

// The heater gets 0, 1/3, 2/3 or all of its power. For 1/3 and 2/3 the port has a PWM period of exactly three half waves of 50Hz mains, so that a zero crossing
// solid state relay passes one or two of every three half waves. The eye hardly sees these 33.33Hz. At other frequencies, even at 33Hz, the pattern
// moves against the mains, which gives visible slow changes. Between two neighbouring levels we change at most twice every ControlPeriod.
// Only the Heat task calls Control(). Any task and the tick ISR may switch the heater off, so SetOutput(0.0) must do no more than record it.
class SteppedHeaterPower
{
public:
	static constexpr uint32_t PatternMilliHz = 33333;						// three half waves of 50Hz

	explicit SteppedHeaterPower(const MainsLoad& load) noexcept;
	~SteppedHeaterPower();
	SteppedHeaterPower(const SteppedHeaterPower&) = delete;

	bool IsFlickerTooHigh() const noexcept;									// Return true if the heaters on one of our phases together change the voltage too much

	// Return the power that the heater should have. expectedPwm is what the model says is needed to hold the target temperature.
	float Control(uint32_t now, float temperature, float derivative, float target, float temperatureLimit, float expectedPwm, float heatingRate, float deadTime) noexcept;
	void Stop() noexcept { phase = Phase::stopped; integral = 0.0; }		// The heater is off, start afresh next time
	void SetOutput(float power) noexcept;									// Record what was written to the heater port

	bool IsHeatingUp() const noexcept { return phase == Phase::heating && level != 0; }
	bool IsHolding() const noexcept { return phase == Phase::holding; }
	float GetHoldingPwm() const noexcept { return holdingPwm; }				// The mean PWM over the current period
	float GetIntegral() const noexcept { return integral; }
	void AppendDetails(const StringRef& reply) const noexcept;

private:
	enum class Phase : uint8_t { stopped, heating, cooling, holding };

	static constexpr unsigned int FullLevel = 3;
	static constexpr uint32_t ControlPeriod = 10 * 1000;
	static constexpr uint32_t MinLevelTime = 2000;							// how long we stay at a level at least, except when switching off
	static constexpr float MaxVoltageChange = 1.35;							// percent per phase, 1785W at 230V and 0.4 ohms. At 1760W the simulated Pst is 0.57 to 0.64 (limits: Pst 1, Plt 0.65).
	static constexpr float MaxOvershoot = 4.0;								// switch off if we are this much too hot
	static constexpr float MaxUndershoot = 6.0;								// use full power if we are this much too cold
	static constexpr float LimitMargin = 1.0;								// switch off this far below the temperature at which a heater monitor triggers
	static constexpr float TargetMargin = 2.0;								// hold a temperature at least this far below it, to leave room for the ripple
	static constexpr float MaxRateRatio = 6.0;								// the highest ratio of the temperature rise we see to that of the model. It limits the effect of a wrong reading.
	static constexpr float ProportionalFactor = 0.35;						// how much of an error we correct in one period
	static constexpr float IntegralFactor = 0.3;							// integral gain per period relative to the proportional gain

	float GetResponseRate(float heatingRate) const noexcept { return (fullPowerRate > 0.0) ? max<float>(fullPowerRate, heatingRate) : 2 * heatingRate; }
	void StartHolding(uint32_t now, float derivative, float expectedPwm, float heatingRate) noexcept;
	void StartPeriod(uint32_t now, float pwm) noexcept;
	unsigned int GetHoldingLevel(uint32_t now) const noexcept { return (now - periodStart < firstLevelTime) ? firstLevel : secondLevel; }

	const uint32_t voltageChange;											// in units of 0.0001%, an integer so that the sums below stay exact
	const uint8_t phases;
	static uint32_t phaseVoltageChanges[MainsLoad::NumPhases];				// the sum for the heaters on each phase

	uint32_t periodStart = 0;
	uint32_t firstLevelTime = 0;											// a period has two parts with neighbouring levels
	unsigned int firstLevel = 0, secondLevel = 0;
	float holdingPwm = 0.0;
	float integral = 0.0;													// what the model gets wrong, as a PWM value
	float lastTarget = 0.0;
	float fullPowerRate = 0.0;												// the fastest temperature rise we have seen at full power. A sensor near the heater mat rises faster than the model says.
	float temperatureSum = 0.0;												// for the mean temperature of this period
	uint32_t numTemperatures = 0;
	volatile uint32_t lastChangeTime = 0;
	volatile unsigned int level = 0;										// the power that the port has, in thirds
	Phase phase = Phase::stopped;
};

#endif
