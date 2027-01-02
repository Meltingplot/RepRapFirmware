// Test stand-in: records what is written to the heater port
#pragma once
enum class PinUsedBy : uint8_t { heater };
enum class PinAccess : uint8_t { pwm };
class PwmPort;
enum class TcOutput { none, tioa8 };
struct PinDescription { TcOutput tc; };
inline const PinDescription *AppGetPinDescription(int) noexcept { static const PinDescription out7 = { TcOutput::tioa8 }; return &out7; }
typedef PwmPort IoPort;
class PwmPort
{
public:
	static bool AssignPorts(const char *, const StringRef&, PinUsedBy, size_t, IoPort *_ecv_from const ports[], const PinAccess[]) noexcept { ports[0]->valid = true; return true; }
	bool AssignPort(const char *, const StringRef&, PinUsedBy, PinAccess) noexcept { valid = true; return true; }
	void Release() noexcept { valid = false; }
	int GetPin() const noexcept { return 0; }
	bool IsValid() const noexcept { return valid; }
	void SetFrequency(PwmFrequency f) noexcept { frequency = f; if (valid) { portFrequency = f; } }
	void WriteAnalog(float pwm) const noexcept { if (valid) { portValue = pwm; pinHigh = (pwm >= 0.5); } }
	void WriteDigital(bool high) const noexcept { if (valid) { pinHigh = high; } }
	void AppendPinName(const StringRef& s) const noexcept { s.cat("out7"); }
	void AppendFrequency(const StringRef& s) const noexcept { s.catf(" frequency %uHz", frequency); }
	static float portValue;											// the power: the last value from WriteAnalog, or what Rig::Tick finds
	static bool pinHigh;
	static PwmFrequency portFrequency;
private:
	bool valid = false;
	PwmFrequency frequency = 0;
};
