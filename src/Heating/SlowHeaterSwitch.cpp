/*
 * SlowHeaterSwitch.cpp
 */

#include "SlowHeaterSwitch.h"
#include <GCodes/GCodeBuffer/GCodeBuffer.h>

void MainsLoad::Read(GCodeBuffer& gb) THROWS(GCodeException)
{
	float values[] = { 0.0, 230.0, 0.4, 1.0 };								// by default the reference impedance of EN 61000-3-3 for one phase to neutral
	size_t length = ARRAY_SIZE(values);
	gb.GetFloatArray(values, length, false);
	const float power = values[0], voltage = values[1], impedance = values[2];
	if (power < 0.0 || voltage < 220.0 || voltage > 440.0 || impedance < 0.1 || impedance > 2.0)
	{
		throw GCodeException(&gb, -1, "mains power, voltage or impedance out of range");
	}

	// One digit for a heater from phase to neutral, two different digits for a heater between two phases
	phases = 0;
	const uint32_t phase = (values[3] >= 1.0 && values[3] <= 32.0) ? (uint32_t)values[3] : 0;
	const uint32_t first = phase/10, second = phase % 10;
	if ((float)phase != values[3] || second < 1 || second > NumPhases || first == second)
	{
		throw GCodeException(&gb, -1, "mains phase must be 1, 2, 3, 12, 13 or 23");
	}
	phases = (1u << (second - 1)) | ((first != 0) ? 1u << (first - 1) : 0);
	voltageChange = 100.0 * impedance * power/(voltage * voltage);			// the load is resistive, so the reactance hardly matters
}

// EN 61000-3-3 estimates Pst as (sum of the flicker impression times in the window/window)^(1/3.2)
static constexpr float FlickerExponent = 3.2;

uint32_t SlowHeaterSwitch::phasePeriods[MainsLoad::NumPhases] = { 0 };
volatile uint32_t SlowHeaterSwitch::lastPhaseEdges[MainsLoad::NumPhases] = { 0 };

SlowHeaterSwitch::SlowHeaterSwitch(const MainsLoad& load) noexcept
	: flickerTime(GetFlickerTime(load.voltageChange)),
	  ownPeriod((uint32_t)lrintf(min<float>(flickerTime/powf(MaxFlicker, FlickerExponent), 1.0e6) * SecondsToMillis)),
	  phases(load.phases)
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { phasePeriods[i] += ownPeriod; }
	}
}

SlowHeaterSwitch::~SlowHeaterSwitch()
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { phasePeriods[i] -= ownPeriod; }
	}
}

uint32_t SlowHeaterSwitch::GetPeriod() const noexcept
{
	uint32_t period = MinPeriod;
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { period = max<uint32_t>(period, phasePeriods[i]); }
	}
	return period;
}

// Return true if no heater on our phase was switched in the last second
bool SlowHeaterSwitch::IsPhaseQuiet(uint32_t now) const noexcept
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if ((phases & (1u << i)) && now - lastPhaseEdges[i] < MinEdgeDistance) { return false; }
	}
	return true;
}

// Return the flicker impression time in seconds of switching on and off once
/*static*/ float SlowHeaterSwitch::GetFlickerTime(float voltageChange) noexcept
{
	return 2 * 2.3 * powf(voltageChange, FlickerExponent);
}

bool SlowHeaterSwitch::Control(uint32_t now, float temperature, float derivative, float target, float temperatureLimit, float expectedPwm, float heatingRate, float deadTime) noexcept
{
	while (numSwitchOns != 0 && now - GetSwitchOnTime(numSwitchOns - 1) >= Window)
	{
		--numSwitchOns;
	}

	const uint32_t period = GetPeriod();
	expectedPwm = constrain<float>(expectedPwm, 0.0, 1.0);
	if (phase == Phase::stopped || target != lastTarget)
	{
		// A small change of the target doesn't interrupt the period
		if (target - temperature > TemperatureCloseEnough)
		{
			phase = Phase::heating;
		}
		else if (phase == Phase::stopped || temperature - target > TemperatureCloseEnough)
		{
			phase = Phase::cooling;
		}
		lastTarget = target;
		temperatureSum = 0.0;
		numTemperatures = 0;
		haveMean = false;
	}

	// The temperature goes on rising for the dead time after we switch off
	const float expectedPeak = temperature + max<float>(derivative, 0.0) * deadTime;
	if (expectedPeak >= temperatureLimit - LimitMargin)
	{
		phase = Phase::cooling;
		return false;
	}

	if (phase == Phase::holding)
	{
		temperatureSum += temperature;
		++numTemperatures;
		if (temperature > target + MaxOvershoot)
		{
			Learn(target, expectedPwm, heatingRate);
			phase = Phase::cooling;
		}
		else if (temperature < target - MaxUndershoot)
		{
			Learn(target, expectedPwm, heatingRate);
			phase = Phase::heating;
		}
	}

	if (phase == Phase::heating)
	{
		if (expectedPeak < target)
		{
			return outputOn || CanSwitchOn(now);
		}
		phase = Phase::cooling;
	}

	const float holdingPwm = constrain<float>(expectedPwm + integral, 0.0, 1.0);
	if (phase == Phase::cooling)
	{
		// Start the first period at the temperature at which the heater is switched on when the periods have settled
		const float halfRipple = 0.5 * holdingPwm * (1.0 - holdingPwm) * heatingRate * (float)period * MillisToSeconds;
		if (temperature > target - halfRipple + holdingPwm * heatingRate * deadTime || !CanSwitchOn(now))
		{
			return false;
		}
		phase = Phase::holding;
		carriedTime = 0;
		haveMean = false;
		StartPeriod(now, holdingPwm);
	}
	else if (now - periodStart >= period && (outputOn || CanSwitchOn(now)))
	{
		// The mean over the period doesn't contain the ripple that we cause ourselves
		Learn(target, expectedPwm, heatingRate);
		haveMean = true;
		StartPeriod(now, expectedPwm + integral + 0.5 * (target - lastMean)/(heatingRate * (float)period * MillisToSeconds));
	}

	// If something else switched the heater off during the on phase then it stays off until the next period
	// At the end of the on phase we may stay on for a moment to keep a distance to another heater on the same phase
	return (now - periodStart < onTime) ? (outputOn || now == periodStart) : (outputOn && !IsPhaseQuiet(now));
}

// Correct the integral term by the mean temperature since the period started
void SlowHeaterSwitch::Learn(float target, float expectedPwm, float heatingRate) noexcept
{
	lastMean = temperatureSum/(float)numTemperatures;
	integral = constrain<float>(integral + 0.25 * (target - lastMean)/(heatingRate * (float)GetPeriod() * MillisToSeconds), -expectedPwm, 1.0 - expectedPwm);
}

void SlowHeaterSwitch::StartPeriod(uint32_t now, float pwm) noexcept
{
	const uint32_t period = GetPeriod();
	periodStart = now;
	temperatureSum = 0.0;
	numTemperatures = 0;

	const int32_t wantedTime = lrintf(constrain<float>(pwm, 0.0, 1.0) * (float)period) + carriedTime;
	onTime = (wantedTime < (int32_t)MinPhaseTime) ? 0
			: (wantedTime > (int32_t)(period - MinPhaseTime)) ? period
				: (uint32_t)wantedTime;
	carriedTime = wantedTime - (int32_t)onTime;
}

bool SlowHeaterSwitch::CanSwitchOn(uint32_t now) const noexcept
{
	return now - lastSwitchOffTime >= MinPhaseTime && IsPhaseQuiet(now)
		&& (numSwitchOns == 0 || (now - GetSwitchOnTime(0) >= GetPeriod() && numSwitchOns < GetMaxSwitchOns()));
}

void SlowHeaterSwitch::SetOutput(bool on) noexcept
{
	if (on != outputOn)
	{
		const uint32_t now = millis();
		outputOn = on;
		for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
		{
			if (phases & (1u << i)) { lastPhaseEdges[i] = now; }
		}
		if (on)
		{
			switchOnTimes[nextSwitchOn] = now;
			nextSwitchOn = (nextSwitchOn + 1) % MaxSwitchOns;
			if (numSwitchOns < MaxSwitchOns)
			{
				++numSwitchOns;
			}
		}
		else
		{
			lastSwitchOffTime = now;
		}
	}
}

void SlowHeaterSwitch::AppendDetails(const StringRef& reply) const noexcept
{
	const uint32_t now = millis();
	size_t count = 0;
	while (count < numSwitchOns && now - GetSwitchOnTime(count) < Window)
	{
		++count;
	}
	const float flicker = powf((float)count * flickerTime * (SecondsToMillis/(float)Window), 1.0/FlickerExponent);
	reply.cat(" mains phase ");
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { reply.catf("%u", i + 1); }
	}
	reply.catf(", switching period %.1fs, switched on %u times in the last 600s (limit %u, estimated Pst %.2f)",
				(double)((float)GetPeriod() * MillisToSeconds), count, GetMaxSwitchOns(), (double)flicker);
	if (count >= 2)
	{
		reply.catf(", last two %.1fs apart", (double)((float)(GetSwitchOnTime(0) - GetSwitchOnTime(1)) * MillisToSeconds));
	}
}

// End
