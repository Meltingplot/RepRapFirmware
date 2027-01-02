// Test stand-in for GCodeBuffer: parameters set by the test
#pragma once
#include <map>
#include <vector>
#include <GCodes/GCodeException.h>
class GCodeBuffer
{
public:
	std::map<char, float> params;
	std::vector<float> array;												// what GetFloatArray returns, if not empty
	bool Seen(char c) noexcept { last = c; return params.count(c) != 0; }
	void MustSee(char c) { if (!Seen(c)) { throw GCodeException(); } }
	float GetFValue() { return params.at(last); }
	float GetPositiveFValue() { return GetFValue(); }
	uint32_t GetUIValue() { return (uint32_t)GetFValue(); }
	float GetLimitedFValue(char c, float lo, float hi) { const float v = params.at(c); if (v < lo || v > hi) { throw GCodeException(); } return v; }
	int32_t GetLimitedIValue(char c, int32_t, int32_t) { return (int32_t)params.at(c); }
	uint32_t GetLimitedUIValue(char c, uint32_t, uint32_t = 0) { return (uint32_t)params.at(c); }
	void GetFloatArray(float *p, size_t& n, bool)
	{
		if (array.empty()) { p[0] = GetFValue(); n = 1; return; }
		if (array.size() > n) { throw GCodeException(); }
		for (size_t i = 0; i < array.size(); ++i) { p[i] = array[i]; }
		n = array.size();
	}
	bool TryGetFValue(char c, float& v, bool& seen) { if (!Seen(c)) { return false; } v = GetFValue(); seen = true; return true; }
	bool TryGetIValue(char c, int32_t& v, bool& seen) { if (!Seen(c)) { return false; } v = (int32_t)GetFValue(); seen = true; return true; }
	bool TryGetNonNegativeFValue(char c, float& v, bool& seen) { return TryGetFValue(c, v, seen); }
	bool TryGetLimitedUIValue(char c, uint32_t& v, bool& seen, uint32_t) { if (!Seen(c)) { return false; } v = GetUIValue(); seen = true; return true; }
private:
	char last = 0;
};
