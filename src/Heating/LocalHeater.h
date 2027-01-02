/*
 * Pid.h
 *
 *  Created on: 21 Jul 2016
 *      Author: David
 */

#ifndef SRC_LOCALHEATER_H_
#define SRC_LOCALHEATER_H_

/**
 * This class implements a PID controller for the heaters
 */

#include "Heater.h"
#include "FOPDT.h"
#include "TemperatureError.h"
#include "MainsSync.h"
#include <Hardware/IoPorts.h>

#define CHECK_HEATER_PWM		(0)			// this check has been disabled except on TOOLINDX

class HeaterMonitor;

class LocalHeater : public Heater
{
	static const size_t NumPreviousTemperatures = 4;						// How many samples we average the temperature derivative over

	// A powerful mains heater gets its power in steps, which are patterns of half waves, and uses two neighbouring steps in each period
	static constexpr unsigned int NumPowerSteps = MainsSync::PatternLength;
	static constexpr unsigned int StepPeriodSamples = 10000/HeatSampleIntervalMillis;	// the length of a period at 50Hz mains

public:
	explicit LocalHeater(unsigned int heaterNum, bool p_stepped = false) noexcept;
	~LocalHeater() override;

	GCodeResult ConfigurePortAndSensor(const char *_ecv_array portName, PwmFrequency freq, unsigned int sn, int ambientSn, const StringRef& reply) override;
	GCodeResult SetPwmFrequency(PwmFrequency freq, const StringRef& reply) noexcept override;
	GCodeResult ReportDetails(const StringRef& reply) const noexcept override;

	void Spin() noexcept override;											// Called in a tight loop to keep things running
	void SwitchOff() noexcept override;										// Not even standby - all heater power off
	GCodeResult ResetFault(const StringRef& reply) noexcept override;		// Reset a fault condition - only call this if you know what you are doing
	float GetTemperature() const noexcept override;							// Get the latest temperature
	float GetAveragePWM() const noexcept override;							// Return the running average PWM to the heater. Answer is a fraction in [0, 1].
	float GetAccumulator() const noexcept override;							// Return the integral accumulator
	void Suspend(bool sus) noexcept override;								// Suspend the heater to conserve power or while doing Z probing
	void SetFanFeedForwardPwm(float fanPwmChange) noexcept override;
	bool StartHalfWave(unsigned int halfWave) noexcept;						// Called from the tick ISR before each half wave of the mains, returns true if the heater is on in it and its power is stepped
	GCodeResult SetDefaultModel(HeaterFunction func) noexcept override;		// set a default model depending on the heater type

#if SUPPORT_CAN_EXPANSION
	bool IsLocal() const noexcept override { return true; }
	void UpdateRemoteStatus(CanAddress src, const CanHeaterReport& report) noexcept override { }
	void UpdateHeaterTuning(CanAddress src, const CanMessageHeaterTuningReport& msg) noexcept override { }
#endif

#if SUPPORT_REMOTE_COMMANDS
	GCodeResult TuningCommand(const CanMessageHeaterTuningCommand& msg, const StringRef& reply) noexcept override;
	GCodeResult ApplyFeedForward(const CanMessageHeaterFeedForwardV1& msg, const StringRef& reply) noexcept override;
	void SetDefaultHeaterModel(CanMessageBuffer& buf) noexcept override;		// set and return the default heater model

	static bool GetTuningCycleData(CanMessageHeaterTuningReport& msg) noexcept;	// get a heater tuning cycle report, if we have one
#endif

protected:
	void ResetHeater() noexcept override;
	HeaterMode GetMode() const noexcept override { return mode; }
	GCodeResult SwitchOn(const StringRef& reply) noexcept override;				// Turn the heater on and set the mode
	GCodeResult UpdateRemoteModel(const StringRef& reply) noexcept override;	// Called when the heater model has been changed
	GCodeResult UpdateFaultDetectionParameters(const StringRef& reply) noexcept override { return GCodeResult::ok; }
	GCodeResult UpdateHeaterMonitors(const StringRef& reply) noexcept override { return GCodeResult::ok; }
	GCodeResult StartAutoTune(const StringRef& reply, bool seenA, float ambientTemp) noexcept override;
																				// Start an auto tune cycle for this heater
	void ApplyExtrusionFeedForward(float newExtrusionPwmBoost, float newTempBoost, bool isNonPrintingMove) noexcept override;

private:
	void SetHeater(float power) noexcept;						// Power is a fraction in [0,1]
	TemperatureError ReadTemperature() noexcept;				// Read and store the temperature of this heater
	void DoTuningStep() noexcept;								// Called on each temperature sample when auto tuning
	float GetExpectedHeatingRate(float voltage) const noexcept;	// Get the minimum heating rate we expect
	float GetSteppedPwm(float pwm) noexcept;					// Convert the PID output to steps that change rarely
	void RaiseHeaterFault(HeaterFaultType type, const char *_ecv_array format, ...) noexcept;
	void UpdateHeaterMode(float targetTemperature) noexcept;	// Determine and if necessary change the current heater mode

	PwmPort ports[MaxPortsPerHeater];							// The port(s) that drive the heater
	float temperature;											// The current temperature
	float ambientTemperature;									// the temperature of the ambient sensor
	float previousTemperatures[NumPreviousTemperatures]; 		// The temperatures of the previous NumDerivativeSamples measurements, used for calculating the derivative
	size_t previousTemperatureIndex;							// Which slot in previousTemperature we fill in next
	float iAccumulator;											// The integral LocalHeater component
	float lastPwm;												// The last PWM value set for this heater
	float averagePWM;											// The running average of the PWM, after scaling.
	float lastTemperatureValue;									// the last temperature we recorded while heating up
	float lastExtrusionTemperatureBoost;						// the value of the feedforward temperature boost in the previous PID controller iteration
	uint32_t lastTemperatureMillis;								// when we recorded the last temperature
	uint32_t timeSetHeating;									// When we turned on the heater
	uint32_t lastSampleTime;									// Time when the temperature was last sampled by Spin()

	uint16_t heaterExcursionFaultCount;							// Count of questionable heater temperature excursions
#if CHECK_HEATER_PWM
	uint16_t heaterPwmFaultCount;								// Count of questionable PWM values
#endif

	uint8_t previousTemperaturesGood;							// Bitmap indicating which previous temperature were good readings
	HeaterMode mode;											// Current state of the heater
	uint8_t badTemperatureCount;								// Count of sequential dud readings

	// The following are used only if the power is stepped
	float stepPwmSum;											// The sum of the PID outputs in this step period
	float stepPwm;												// The average PWM that we produce in this step period
	float soakPwm;												// The additional PWM that the bed plate takes until it is as warm as the heater
	float highestHeatingRate;									// The highest heating rate at full power since the heater was switched on
	unsigned int stepPeriod;									// The length of this step period in samples
	unsigned int stepSamples;									// How many samples of this step period have gone
	bool stepHighFirst;											// True if this step period starts with the higher step
	bool mainsWarningSent;										// True if we have warned about the present deviation of the mains frequency
	bool offsetWarningSent = false;								// True if we have warned about the offset of the mains
	const bool stepped;											// True if the power is stepped
	volatile uint8_t outputStep;								// The step that the ports have now, used by the tick ISR

	static_assert(sizeof(previousTemperaturesGood) * 8 >= NumPreviousTemperatures, "too few bits in previousTemperaturesGood");
};

#endif /* SRC_LOCALHEATER_H_ */
