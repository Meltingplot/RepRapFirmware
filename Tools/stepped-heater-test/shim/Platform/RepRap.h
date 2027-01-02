// Test stand-in for the parts of RepRap, Platform, Heat, FansManager and GCodes that the heater code calls
#pragma once
#include <RepRapFirmware.h>
#include <TemperatureError.h>
#include <Heating/HeaterMonitor.h>
#include <Heating/MainsSync.h>

class FileStore;

class Platform
{
public:
	void Message(MessageType, const char *text) noexcept;
	void MessageF(MessageType, const char *fmt, ...) noexcept;
	void AtxPowerOff() noexcept { }
};

class Heat
{
public:
	float GetSensorTemperature(int sensor, TemperatureError& err) const noexcept;
	HeaterFunction GetHeaterFunction(int) const noexcept { return HeaterFunction::bed; }
	void SwitchOffAll(bool) noexcept;
	struct FoundSensor { bool IsNull() const noexcept { return false; } };
	FoundSensor FindSensor(int) const noexcept { return FoundSensor(); }
	const MainsSync& GetMainsSync() const noexcept { return mainsSync; }
	MainsSync mainsSync;
};

class FansManager { public: void SetFansValue(FansBitmap, float) noexcept { } };
class GCodes { public: bool SawM501InConfigFile() const noexcept { return false; } };

class RepRap
{
public:
	Platform& GetPlatform() noexcept { return platform; }
	Heat& GetHeat() noexcept { return heat; }
	FansManager& GetFansManager() noexcept { return fans; }
	GCodes& GetGCodes() noexcept { return gcodes; }
	bool Debug(Module) const noexcept { return false; }
	void HeatUpdated() noexcept { }
private:
	Platform platform;
	Heat heat;
	FansManager fans;
	GCodes gcodes;
};
extern RepRap reprap;
