// Test stand-in: heater faults end up in the test
#pragma once
#include <RRF3Common.h>
namespace CanInterface { inline CanAddress GetCanAddress() noexcept { return 0; } }
namespace Event { void AddEventV(EventType type, uint16_t param, CanAddress board, uint8_t device, const char *format, va_list vargs) noexcept; }
