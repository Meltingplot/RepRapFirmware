// Test stand-in for src/RepRapFirmware.h: what the real files of src/Heating need, built for a board without CAN expansion
#ifndef SLOW_HEATER_TEST_REPRAPFIRMWARE_H
#define SLOW_HEATER_TEST_REPRAPFIRMWARE_H

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <ecv_duet3d.h>
#undef array
#undef value
#undef from
#undef yield
#ifndef THROWS
# define THROWS(...)
#endif

#define SAME70					1
#define SUPPORT_CAN_EXPANSION	0
#define SUPPORT_REMOTE_COMMANDS	0
#define HAS_VOLTAGE_MONITOR		0
#define HAS_MASS_STORAGE		0
#define HAS_SBC_INTERFACE		0
#define DEGREE_SYMBOL			"\xC2\xB0"


#include <General/SimpleMath.h>
#include <General/String.h>
#include <General/StringFunctions.h>
#include <General/Bitmap.h>
#include <RRF3Common.h>
#include <GCodeResult.h>
#include <Config/Configuration.h>

constexpr float SecondsToMillis = 1000.0;
constexpr float TwoPi = 3.141592653589793 * 2.0;
constexpr float MillisToSeconds = 0.001;
constexpr size_t MaxPortsPerHeater = 3;								// src/Config/Pins_Duet3_MB6HC.h
constexpr size_t MaxMonitorsPerHeater = 3;
constexpr size_t MaxSensors = 65;
typedef Bitmap<uint32_t> FansBitmap;
class GCodeBuffer;

enum class Module : uint8_t { Heat };
enum MessageType { GenericMessage, WarningMessage, ErrorMessage, LoggedGenericMessage };

uint32_t millis() noexcept;											// the simulated clock

class TaskCriticalSectionLocker { public: TaskCriticalSectionLocker() noexcept { } ~TaskCriticalSectionLocker() { } };

#endif
