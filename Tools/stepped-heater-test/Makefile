# Host test of stepped heater power (M950 H C W): the real files of src/Heating, compiled unchanged, with a simulated bed.
# Run with make in WSL (g++ 13).
#
#   make              build build/stepped-heater-test
#   make asan         the same with AddressSanitizer and UBSan, build/asan-stepped-heater-test
#   make check        build both and run them

RRF ?= ../..
RRFLIBS ?= $(RRF)/../RRFLibraries
CANLIB ?= $(RRF)/../CANlib
SRC := $(RRF)/src

CXX ?= g++
CXXFLAGS ?= -O2 -g
# -DHEAT_H: the files get class Heat from shim/Platform/RepRap.h instead of src/Heating/Heat.h. -include cstdio: as in ../gcode-exception-test
BASEFLAGS := -std=gnu++20 -fno-rtti -fexceptions -Wall -Wextra -Wno-unused-parameter -Wno-expansion-to-defined -Wno-format -DHEAT_H -DTEMPERATURESENSOR_H -include cstdio
INC := -Ishim -I$(SRC) -I$(RRFLIBS)/src -I$(CANLIB)/src
ASANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer

SOURCES := stepped_heater_test.cpp $(addprefix $(SRC)/Heating/,LocalHeater.cpp SteppedHeaterPower.cpp Heater.cpp HeaterMonitor.cpp FOPDT.cpp) \
	$(CANLIB)/src/HeaterModel.cpp $(RRFLIBS)/src/Math/DeviationAccumulator.cpp \
	$(addprefix $(RRFLIBS)/src/General/,StringRef.cpp SafeVsnprintf.cpp Strnlen.cpp StringFunctions.cpp SimpleMath.cpp NamedEnum.cpp)
OBJECTS := $(notdir $(SOURCES:.cpp=.o))
DEPS := $(shell find shim -name '*.h') $(wildcard $(SRC)/Heating/*.h) Makefile
vpath %.cpp $(sort $(dir $(SOURCES)))

.PHONY: all asan check clean
all: build/stepped-heater-test
asan: build/asan-stepped-heater-test

build/plain/%.o: %.cpp $(DEPS)
	@mkdir -p $(@D)
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) $(INC) -c $< -o $@

build/asan/%.o: %.cpp $(DEPS)
	@mkdir -p $(@D)
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) $(ASANFLAGS) $(INC) -c $< -o $@

build/stepped-heater-test: $(addprefix build/plain/,$(OBJECTS))
	$(CXX) $^ -o $@

build/asan-stepped-heater-test: $(addprefix build/asan/,$(OBJECTS))
	$(CXX) $(ASANFLAGS) $^ -o $@

check: all asan
	build/stepped-heater-test
	build/asan-stepped-heater-test

clean:
	rm -rf build
