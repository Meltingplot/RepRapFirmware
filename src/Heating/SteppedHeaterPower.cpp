/*
 * SteppedHeaterPower.cpp
 */

#include "SteppedHeaterPower.h"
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

uint32_t SteppedHeaterPower::phaseVoltageChanges[MainsLoad::NumPhases] = { 0 };

SteppedHeaterPower::SteppedHeaterPower(const MainsLoad& load) noexcept
	: voltageChange((uint32_t)lrintf(min<float>(load.voltageChange, 1000.0) * 10000.0)), phases(load.phases)
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { phaseVoltageChanges[i] += voltageChange; }
	}
}

SteppedHeaterPower::~SteppedHeaterPower()
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i)) { phaseVoltageChanges[i] -= voltageChange; }
	}
}

// The patterns of several heaters may coincide, so we add up their voltage changes
bool SteppedHeaterPower::IsFlickerTooHigh() const noexcept
{
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if ((phases & (1u << i)) && phaseVoltageChanges[i] > (uint32_t)(MaxVoltageChange * 10000.0)) { return true; }
	}
	return false;
}

float SteppedHeaterPower::Control(uint32_t now, float temperature, float derivative, float target, float temperatureLimit, float expectedPwm, float heatingRate, float deadTime) noexcept
{
	expectedPwm = constrain<float>(expectedPwm, 0.0, 1.0);
	target = min<float>(target, temperatureLimit - TargetMargin);
	if (level == FullLevel)
	{
		fullPowerRate = min<float>(max<float>(derivative, fullPowerRate), MaxRateRatio * heatingRate);
	}

	if (phase == Phase::stopped || target != lastTarget)
	{
		lastTarget = target;
		if (temperature < target - MaxUndershoot)
		{
			phase = Phase::heating;
		}
		else if (temperature > target + MaxOvershoot)
		{
			phase = Phase::cooling;
		}
		else if (phase == Phase::stopped)
		{
			StartHolding(now, derivative, expectedPwm, heatingRate);
		}
	}

	// The temperature goes on changing for the dead time after we change the power
	const float expectedTemperature = temperature + derivative * deadTime;
	const bool nearLimit = max<float>(temperature, expectedTemperature) >= temperatureLimit - LimitMargin;

	if (phase == Phase::holding)
	{
		if (temperature > target + MaxOvershoot)
		{
			phase = Phase::cooling;
		}
		else if (temperature < target - MaxUndershoot)
		{
			phase = Phase::heating;
		}
	}

	if (   (phase == Phase::heating && max<float>(temperature, expectedTemperature) >= target)
		|| (phase == Phase::cooling && min<float>(temperature, expectedTemperature) <= target)
	   )
	{
		StartHolding(now, derivative, expectedPwm, heatingRate);
	}

	unsigned int wantedLevel;
	if (phase == Phase::holding)
	{
		temperatureSum += temperature;
		++numTemperatures;
		if (now - periodStart >= ControlPeriod)
		{
			// The mean over the period doesn't contain the ripple that we cause ourselves
			const float gain = ProportionalFactor/(GetResponseRate(heatingRate) * (float)ControlPeriod * MillisToSeconds);
			const float correction = gain * (target - temperatureSum/(float)numTemperatures);
			integral = constrain<float>(integral + IntegralFactor * correction, -expectedPwm, 1.0 - expectedPwm);
			StartPeriod(now, expectedPwm + integral + correction);
		}
		wantedLevel = (nearLimit) ? 0 : GetHoldingLevel(now);
	}
	else
	{
		wantedLevel = (phase == Phase::heating && !nearLimit) ? FullLevel : 0;
	}

	// Increase the power one level at a time
	const unsigned int currentLevel = level;
	if (wantedLevel > currentLevel)
	{
		wantedLevel = (now - lastChangeTime >= MinLevelTime) ? currentLevel + 1 : currentLevel;
	}
	return (float)wantedLevel/(float)FullLevel;
}

// Start with the power that stops the present temperature change. It can be far from what is needed in the long term, because a cold bed plate draws heat from the heater mat.
void SteppedHeaterPower::StartHolding(uint32_t now, float derivative, float expectedPwm, float heatingRate) noexcept
{
	const float pwm = constrain<float>((float)level/(float)FullLevel - derivative/GetResponseRate(heatingRate), 0.0, 1.0);
	integral = pwm - expectedPwm;
	phase = Phase::holding;
	StartPeriod(now, pwm);
}

void SteppedHeaterPower::StartPeriod(uint32_t now, float pwm) noexcept
{
	periodStart = now;
	temperatureSum = 0.0;
	numTemperatures = 0;

	holdingPwm = constrain<float>(pwm, 0.0, 1.0);
	const unsigned int lowLevel = min<unsigned int>((unsigned int)(holdingPwm * FullLevel), FullLevel - 1);
	uint32_t highTime = (uint32_t)lrintf((holdingPwm * FullLevel - (float)lowLevel) * (float)ControlPeriod);
	highTime = (highTime < MinLevelTime/2) ? 0
				: (highTime > ControlPeriod - MinLevelTime/2) ? ControlPeriod
					: constrain<uint32_t>(highTime, MinLevelTime, ControlPeriod - MinLevelTime);

	// Start with the level that we have, so that there is only one change per period
	const bool highFirst = (level > lowLevel);
	firstLevel = (highFirst) ? lowLevel + 1 : lowLevel;
	secondLevel = (highFirst) ? lowLevel : lowLevel + 1;
	firstLevelTime = (highFirst) ? highTime : ControlPeriod - highTime;
}

void SteppedHeaterPower::SetOutput(float power) noexcept
{
	const unsigned int newLevel = (power >= 1.0) ? FullLevel : (unsigned int)lrintf(power * FullLevel);
	if (newLevel != level)
	{
		level = newLevel;
		lastChangeTime = millis();
	}
}

void SteppedHeaterPower::AppendDetails(const StringRef& reply) const noexcept
{
	reply.cat(" mains phase ");
	uint32_t phaseTotal = 0;
	for (size_t i = 0; i < MainsLoad::NumPhases; ++i)
	{
		if (phases & (1u << i))
		{
			reply.catf("%u", i + 1);
			phaseTotal = max<uint32_t>(phaseTotal, phaseVoltageChanges[i]);
		}
	}
	reply.catf(", voltage change %.2f%% (all heaters on this phase %.2f%%, limit %.2f%%), power level %u/%u",
				(double)((float)voltageChange * 0.0001), (double)((float)phaseTotal * 0.0001), (double)MaxVoltageChange, (unsigned int)level, FullLevel);
}

// End
