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
	// The same for 33.333Hz
	static constexpr int8_t PatternCosine[30] = { 64, 63, 58, 52, 43, 32, 20, 7, -7, -20, -32, -43, -52, -58, -63, -64, -63, -58, -52, -43, -32, -20, -7, 7, 20, 32, 43, 52, 58, 63 };
	static constexpr int8_t PatternSine[30] = { 0, 13, 26, 38, 48, 55, 61, 64, 64, 61, 55, 48, 38, 26, 13, 0, -13, -26, -38, -48, -55, -61, -64, -64, -61, -55, -48, -38, -26, -13 };

	ripplePhase += increment;
	sumCos += (int32_t)vinReading * Cosine[windowPos % 10];
	sumSin += (int32_t)vinReading * Sine[windowPos % 10];
	const int32_t patternCosine = PatternCosine[windowPos % 30], patternSine = PatternSine[windowPos % 30];
	vinCos += (int32_t)vinReading * patternCosine;
	vinSin += (int32_t)vinReading * patternSine;
	if (heaterOn)
	{
		heaterCos += patternCosine;
		heaterSin += patternSine;
	}
	++windowPos;
	if (windowPos == WindowLength)
	{
		EndWindow();
		MeasureOffset();
		sumCos = sumSin = vinCos = vinSin = heaterCos = heaterSin = 0;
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

// Compare the pattern that the heaters leave on VIN with the one that we give them. This only tells the time, it has no effect on the output.
void MainsSync::MeasureOffset() noexcept
{
	if (!locked)
	{
		offsetValid = false;
		loadCos = loadSin = loadPower = 0.0;
		loadWindows = 0;
		return;
	}

	const float hc = heaterCos, hs = heaterSin;
	if (hc * hc + hs * hs < 6.0e6)
	{
		return;													// no pattern in most of this window. A pattern in all of it gives 2.8e7.
	}

	// VIN falls when the heaters take power. The angle of this product is how much later that happens than we switched them on.
	const float c = -(vinCos * hc + vinSin * hs), s = vinCos * hs - vinSin * hc;
	loadCos += c;
	loadSin += s;
	loadPower += c * c + s * s;
	++loadWindows;
	if (loadWindows == OffsetWindows)
	{
		// Noise gives a different angle in each window, then the sum is much smaller than the single products let expect
		offsetValid = (loadCos * loadCos + loadSin * loadSin > loadPower * (0.5 * OffsetWindows));
		offset = atan2f(loadSin, loadCos) * (30.0/TwoPi) + MeanSwitchTime - 10.0;
		loadCos = loadSin = loadPower = 0.0;
		loadWindows = 0;
	}
}

float MainsSync::GetMainsFrequency() const noexcept
{
	return (float)increment * (1000.0/2.0/4294967296.0);		// two half waves per cycle
}

// End
