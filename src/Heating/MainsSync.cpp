/*
 * MainsSync.cpp
 */

#include "MainsSync.h"

// Called from the tick ISR
bool MainsSync::Tick(uint16_t vinReading) noexcept
{
	// 64 * cos and sin for 100Hz. They add up to zero, so the mean of VIN has no effect.
	static constexpr int8_t Cosine[10] = { 64, 52, 20, -20, -52, -64, -52, -20, 20, 52 };
	static constexpr int8_t Sine[10] = { 0, 38, 61, 61, 38, 0, -38, -61, -61, -38 };

	ripplePhase += increment;
	sumCos += (int32_t)vinReading * Cosine[windowPos % 10];
	sumSin += (int32_t)vinReading * Sine[windowPos % 10];
	++windowPos;
	if (windowPos == WindowLength)
	{
		EndWindow();
		sumCos = sumSin = 0;
		windowPos = 0;
	}

	const uint32_t lastPhase = outputPhase - SwitchPhase;
	outputPhase = (locked) ? ripplePhase : outputPhase + NominalIncrement;
	const uint32_t newPhase = outputPhase - SwitchPhase;
	if (newPhase < lastPhase && lastPhase - newPhase > 0x80000000u)
	{
		halfWave = (halfWave + 1) % PatternLength;
		return true;
	}
	return false;
}

// Compare the phase of the ripple in this window with our phase and correct ours
void MainsSync::EndWindow() noexcept
{
	// The component gives the time of the highest VIN nearest to the middle of the window, which is (WindowLength - 1)/2 ms after its start and as much before now
	const float phaseOfMaximum = atan2f((float)sumSin, (float)sumCos)/TwoPi;
	const uint32_t phaseInMiddle = (uint32_t)(int64_t)((((WindowLength - 1) % 20) * 0.05 - phaseOfMaximum) * 4294967296.0);
	const uint32_t measuredPhase = phaseInMiddle + increment * ((WindowLength - 1)/2) + increment/2;
	const int32_t error = (int32_t)(measuredPhase - ripplePhase);
	const bool good = (error < MaxPhaseError && error > -MaxPhaseError);

	if (!locked)
	{
		// Take over the phase and learn the frequency quickly. This has no effect on the output yet.
		ripplePhase = measuredPhase;
		increment += error/(int32_t)(WindowLength * 3);
		goodWindows = (good) ? goodWindows + 1 : 0;
		if (goodWindows >= WindowsToLock)
		{
			locked = true;
			badWindows = 0;
		}
	}
	else if (good)
	{
		ripplePhase += error/2;
		increment += error/(int32_t)(WindowLength * 8);
		if (badWindows != 0)
		{
			--badWindows;										// one in five windows of noise is good too
		}
	}
	else
	{
		++badWindows;											// ignore this window, something else disturbed VIN
		if (badWindows >= WindowsToUnlock)
		{
			locked = false;
			goodWindows = 0;
		}
	}
	increment = constrain<uint32_t>(increment, NominalIncrement - MaxIncrementChange, NominalIncrement + MaxIncrementChange);
}

float MainsSync::GetMainsFrequency() const noexcept
{
	return (float)increment * (1000.0/2.0/4294967296.0);		// two half waves per cycle
}

// End
