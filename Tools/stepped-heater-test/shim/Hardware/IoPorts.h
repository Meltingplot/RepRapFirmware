// Test stand-in: records what is written to the heater port
#pragma once
enum class PinUsedBy : uint8_t { heater };
enum class PinAccess : uint8_t { pwm };
class PwmPort;
typedef PwmPort IoPort;
class PwmPort
{
public:
	static bool AssignPorts(const char *, const StringRef&, PinUsedBy, size_t, IoPort *_ecv_from const ports[], const PinAccess[]) noexcept { ports[0]->valid = true; return true; }
	bool AssignPort(const char *, const StringRef&, PinUsedBy, PinAccess) noexcept { valid = true; return true; }
	void Release() noexcept { valid = false; }
	bool IsValid() const noexcept { return valid; }
	void SetFrequency(PwmFrequency f) noexcept { frequency = f; if (valid) { portFrequency = f; } }
	void WriteAnalog(float pwm) const noexcept { if (valid) { portValue = pwm; portMilliHz = frequency * 1000; } }
	void WriteAnalogMilliHz(float pwm, uint32_t milliHz) const noexcept { if (valid) { portValue = pwm; portMilliHz = milliHz; } }
	float GetActualFrequencyMilliHz(uint32_t milliHz) const noexcept { return (slowPin) ? 17.9 : milliHz * 0.001; }
	void AppendPinName(const StringRef& s) const noexcept { s.cat("out7"); }
	void AppendFrequency(const StringRef& s) const noexcept { s.catf(" frequency %uHz", frequency); }
	static float portValue;
	static PwmFrequency portFrequency;
	static uint32_t portMilliHz;									// the frequency of the last write
	static bool slowPin;											// true if the pin can't produce 33.33Hz
private:
	bool valid = false;
	PwmFrequency frequency = 0;
};
