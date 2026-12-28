# Host test of M0/M1/M2 on a paused or held print: the real text of that branch of GCodes::HandleMcode and of the start of M24 (src/GCodes/GCodes2.cpp),
# of GCodes::DiscardJobReadAhead (src/GCodes/GCodes3.cpp) and of the state startingCancel (src/GCodes/GCodes4.cpp), extracted at build time, with the
# parts of GCodeBuffer, Move, Heat and RepRap they use played in cancel_print_test.cpp. Run with make in WSL (g++ 13).
#
#   make              build build/cancel-print-test
#   make asan         the same with AddressSanitizer and UBSan, build/asan-cancel-print-test
#   make check        build both and run them

RRF ?= ../..
SRC := $(RRF)/src

GCODES2_CPP ?= $(SRC)/GCodes/GCodes2.cpp
GCODES3_CPP ?= $(SRC)/GCodes/GCodes3.cpp
GCODES4_CPP ?= $(SRC)/GCodes/GCodes4.cpp

CXX ?= g++
CXXFLAGS ?= -O1 -g
BASEFLAGS := -std=gnu++17 -fno-rtti -Wall -Wextra -Wno-unused-parameter -Igen
ASANFLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

GEN := gen/M0Cancel.inc gen/M24.inc gen/DiscardJobReadAhead.inc gen/StartingCancel.inc
EXTRACT = @mkdir -p gen && awk -v part=$(1) -f extract.awk $(abspath $<) > $@.tmp && mv $@.tmp $@

.PHONY: all asan check clean
all: build/cancel-print-test
asan: build/asan-cancel-print-test

gen/M0Cancel.inc: $(GCODES2_CPP) extract.awk
	$(call EXTRACT,m0)

gen/M24.inc: $(GCODES2_CPP) extract.awk
	$(call EXTRACT,m24)

gen/DiscardJobReadAhead.inc: $(GCODES3_CPP) extract.awk
	$(call EXTRACT,discard)

gen/StartingCancel.inc: $(GCODES4_CPP) extract.awk
	$(call EXTRACT,state)

build/cancel-print-test: cancel_print_test.cpp $(GEN) Makefile
	@mkdir -p build
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) cancel_print_test.cpp -o $@

build/asan-cancel-print-test: cancel_print_test.cpp $(GEN) Makefile
	@mkdir -p build
	$(CXX) $(BASEFLAGS) $(CXXFLAGS) $(ASANFLAGS) cancel_print_test.cpp -o $@

check: all asan
	build/cancel-print-test
	build/asan-cancel-print-test

clean:
	rm -rf build gen
