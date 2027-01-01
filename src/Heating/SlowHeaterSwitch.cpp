/*
 * SlowHeaterSwitch.cpp
 */

#include "SlowHeaterSwitch.h"

// EN 61000-3-3 estimates Pst as (sum of the flicker impression times in the window/window)^(1/3.2)
static constexpr float FlickerExponent = 3.2;

SlowHeaterSwitch::SlowHeaterSwitch(float power) noexcept
	: flickerTime(GetFlickerTime(power)),
	  period((uint32_t)lrintf(max<float>(flickerTime/powf(MaxFlicker, FlickerExponent), MinPeriod) * SecondsToMillis))
{
}

// Return the flicker impression time in seconds of switching on and off once
/*static*/ float SlowHeaterSwitch::GetFlickerTime(float power) noexcept
{
	constexpr float ReferenceResistance = 0.4, MainsVoltage = 230.0;		// one phase to neutral. The load is resistive, so the reactance hardly matters.
	const float voltageChangePercent = 100.0 * ReferenceResistance * power/(MainsVoltage * MainsVoltage);
	return 2 * 2.3 * powf(voltageChangePercent, FlickerExponent);
}

bool SlowHeaterSwitch::Control(uint32_t now, float temperature, float derivative, float target, float temperatureLimit, float expectedPwm, float heatingRate, float deadTime) noexcept
{
	while (numSwitchOns != 0 && now - GetSwitchOnTime(numSwitchOns - 1) >= Window)
	{
		--numSwitchOns;
	}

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
	return now - periodStart < onTime && (outputOn || now == periodStart);
}

// Correct the integral term by the mean temperature since the period started
void SlowHeaterSwitch::Learn(float target, float expectedPwm, float heatingRate) noexcept
{
	lastMean = temperatureSum/(float)numTemperatures;
	integral = constrain<float>(integral + 0.25 * (target - lastMean)/(heatingRate * (float)period * MillisToSeconds), -expectedPwm, 1.0 - expectedPwm);
}

void SlowHeaterSwitch::StartPeriod(uint32_t now, float pwm) noexcept
{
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
	return now - lastSwitchOffTime >= MinPhaseTime
		&& (numSwitchOns == 0 || (now - GetSwitchOnTime(0) >= period && numSwitchOns < GetMaxSwitchOns()));
}

void SlowHeaterSwitch::SetOutput(bool on) noexcept
{
	if (on != outputOn)
	{
		outputOn = on;
		if (on)
		{
			switchOnTimes[nextSwitchOn] = millis();
			nextSwitchOn = (nextSwitchOn + 1) % MaxSwitchOns;
			if (numSwitchOns < MaxSwitchOns)
			{
				++numSwitchOns;
			}
		}
		else
		{
			lastSwitchOffTime = millis();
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
	reply.catf(" switching period %.1fs, switched on %u times in the last 600s (limit %u, estimated Pst %.2f)",
				(double)((float)period * MillisToSeconds), count, GetMaxSwitchOns(), (double)flicker);
	if (count >= 2)
	{
		reply.catf(", last two %.1fs apart", (double)((float)(GetSwitchOnTime(0) - GetSwitchOnTime(1)) * MillisToSeconds));
	}
}

// End
