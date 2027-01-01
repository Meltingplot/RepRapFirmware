// Test stand-in for CoreN2G CoreTypes.h: the real header declares a __fp16 type, which g++ supports on ARM only
#pragma once
#include <cstdint>
typedef uint16_t PwmFrequency;
typedef uint8_t CanAddress;
typedef float float16_t;							// only in CAN messages, not used here
