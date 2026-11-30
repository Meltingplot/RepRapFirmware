# Host test of an aborted pause sequence in SBC mode (finding PA1 of DSF design/open-findings.md): the real text of GCodes::PauseSequenceAborted
# and GCodes::ReportPauseToSbc (src/GCodes/GCodes.cpp), extracted at build time, with the parts of GCodeBuffer, GCodeMachineState, RepRap and
# SbcInterface they use played in pause_sequence_aborted_test.cpp. Run with make in WSL (g++ 13).
#
#   make              build build/pause-sequence-aborted-test
#   make asan         the same with AddressSanitizer and UBSan, build/asan-pause-sequence-aborted-test
#   make check        build both and run them
#
# GCODES_CPP selects the file under test, for example a copy from before the fix.

RRF ?= ../..
SRC := $(RRF)/src

GCODES_CPP ?= $(SRC)/GCodes/GCodes.cpp

CXX ?= g++
CXXFLAGS ?= -O1 -g
BASEFLAGS := -std=gnu++17 -fno-rtti -Wall -Wextra -Wno-unused-parameter -Igen
ASANFLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

GEN := gen/PauseSequenceAborted.inc gen/ReportPauseToSbc.inc
EXTRACT = @mkdir -p gen && awk -v part=$(1) -f extract.awk $(abspath $<) > $@.tmp && mv $@.tmp $@

.PHONY: all asan check clean
all: build/pause-sequence-aborted-test
asan: build/asan-pause-sequence-aborted-test

gen/PauseSequenceAborted.inc: $(GCODES_CPP) extract.awk
	$(call EXTRACT,aborted)

gen/ReportPauseToSbc.inc: $(GCODES_CPP) extract.awk
	$(call EXTRACT,report)

build/pause-sequence-aborted-test: pause_sequence_aborted_test.cpp $(GEN) Makefile
	@mkdir -p build
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) pause_sequence_aborted_test.cpp -o $@

build/asan-pause-sequence-aborted-test: pause_sequence_aborted_test.cpp $(GEN) Makefile
	@mkdir -p build
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) $(ASANFLAGS) pause_sequence_aborted_test.cpp -o $@

check: all asan
	build/pause-sequence-aborted-test
	build/asan-pause-sequence-aborted-test

clean:
	rm -rf build gen
