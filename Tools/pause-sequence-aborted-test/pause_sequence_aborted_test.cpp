// Host test of an aborted pause sequence in SBC mode (finding PA1 of DSF design/open-findings.md), compiled from the real text that the Makefile
// extracts: GCodes::PauseSequenceAborted and GCodes::ReportPauseToSbc (src/GCodes/GCodes.cpp).
//
// An abort of a channel (InvalidateChannel from the SBC, SbcInterface::InvalidateChannel, or GCodes::AbortPrint) calls PauseSequenceAborted
// before AbortFile(true) pops every frame but the base one. If the abort discards a frame in pausing2, eventPausing2 or filamentChangePause2
// while the pause state is pausing, PauseSequenceAborted settles the pause to paused (upstream 711d21892) and reports it to the SBC as the end of
// pausing2 and eventPausing2 does (src/GCodes/GCodes4.cpp, reportPause). A frame at the base level survives the abort and goes on with the pause
// itself. The abort of a file channel ends the print, so the frames of its pause sequence go to normal and nothing is settled or reported. A
// resume sequence that is aborted goes back to paused, at any level. The return value says whether the print is paused by the call; the callers
// then release the locks of the channel (src/GCodes/GCodes.cpp AbortPrint, src/SBC/SbcInterface.cpp InvalidateChannel).
//
// The test plays the parts of GCodeBuffer, GCodeMachineState, RepRap and SbcInterface that this text uses, with counters for what it calls, and
// checks that a report invalidates File and File2 in the same critical section.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <vector>

#define HAS_SBC_INTERFACE 1
#define SUPPORT_ASYNC_MOVES 1		// Pins_Duet3_MB6HC.h
#define _ecv_null

// src/GCodes/GCodes.h:70-78
enum class PauseState : uint8_t { notPaused = 0, pausing, paused, resuming, cancelling };

// The states of enum class GCodeState (src/GCodes/GCodeMachineState.h:18-149) that the text or the cases use. Only the names matter
enum class GCodeState : uint8_t
{
	normal, pausing1, pausing2, eventPausing1, eventPausing2, filamentChangePause1, filamentChangePause2, resuming1, resuming2, resuming3, processingEvent
};

// RRFLibraries src/RTOSIface/RTOSIface.h:395, which stops task switching while it exists
static unsigned int criticalSectionDepth = 0;

class TaskCriticalSectionLocker
{
public:
	TaskCriticalSectionLocker() noexcept { ++criticalSectionDepth; }
	~TaskCriticalSectionLocker() noexcept { --criticalSectionDepth; }
};

// What the text uses of a stack frame (src/GCodes/GCodeMachineState.h:220, :224)
class GCodeMachineState
{
public:
	GCodeMachineState(GCodeState s, GCodeMachineState *_ecv_null p) noexcept : state(s), previous(p) { }
	GCodeState GetState() const noexcept { return state; }
	void SetState(GCodeState newState) noexcept { state = newState; }
	GCodeMachineState *_ecv_null GetPrevious() const noexcept { return previous; }

private:
	GCodeState state;
	GCodeMachineState *_ecv_null previous;
};

// What the text uses of a GCodeBuffer (src/GCodes/GCodeBuffer/GCodeBuffer.h:247-248, :289-295 and LatestMachineState)
class GCodeBuffer
{
public:
	explicit GCodeBuffer(bool isFileChannel) noexcept : fileChannel(isFileChannel) { }

	// Build the stack of frames from the base frame up
	void SetFrames(std::initializer_list<GCodeState> states) noexcept
	{
		frames.clear();
		frames.reserve(states.size());						// no reallocation, so that the previous pointers stay valid
		for (GCodeState s : states)
		{
			frames.emplace_back(s, frames.empty() ? nullptr : &frames.back());
		}
	}

	GCodeMachineState& LatestMachineState() noexcept { return frames.back(); }
	bool HasFrames(std::initializer_list<GCodeState> states) const noexcept
	{
		return std::equal(frames.begin(), frames.end(), states.begin(), states.end(),
							[](const GCodeMachineState& ms, GCodeState s) noexcept { return ms.GetState() == s; });
	}
	bool IsFileChannel() const noexcept { return fileChannel; }
	void Invalidate(bool i = true) noexcept
	{
		invalidated = i;
		invalidatedInCriticalSection = (criticalSectionDepth != 0);
	}

	bool invalidated = false, invalidatedInCriticalSection = false;

private:
	bool fileChannel;
	std::vector<GCodeMachineState> frames;
};

// src/SBC/SbcInterface.h:211-214: sets reportPause, which makes the SBC task write PrintPaused with the positions saved when the pause started
class SbcInterface
{
public:
	void ReportPause() noexcept
	{
		++reports;
		reportedInCriticalSection = (criticalSectionDepth != 0);
	}

	unsigned int reports = 0;
	bool reportedInCriticalSection = false;
};

class RepRap
{
public:
	bool UsingSbcInterface() const noexcept { return usingSbc; }
	SbcInterface& GetSbcInterface() noexcept { return sbc; }
	void StateUpdated() noexcept { ++stateUpdates; }

	bool usingSbc = true;
	unsigned int stateUpdates = 0;
	SbcInterface sbc;
};

static RepRap reprap;

// The members of GCodes that the text uses (src/GCodes/GCodes.h:650, :662 and the declarations of the two functions)
class GCodes
{
public:
	bool PauseSequenceAborted(GCodeBuffer& gb) noexcept;
	void ReportPauseToSbc() noexcept;

	GCodeBuffer *_ecv_null FileGCode() const noexcept { return file; }
	GCodeBuffer *_ecv_null File2GCode() const noexcept { return file2; }

	PauseState pauseState = PauseState::notPaused;
	GCodeBuffer *file = nullptr, *file2 = nullptr;
};

#include "PauseSequenceAborted.inc"
#include "ReportPauseToSbc.inc"

static unsigned int failures = 0, checks = 0;

static void Check(bool ok, const char *caseName, const char *what) noexcept
{
	++checks;
	if (!ok)
	{
		++failures;
		printf("FAIL %s: %s\n", caseName, what);
	}
}

static const char *PauseStateName(PauseState s) noexcept
{
	switch (s)
	{
	case PauseState::notPaused:		return "notPaused";
	case PauseState::pausing:		return "pausing";
	case PauseState::paused:		return "paused";
	case PauseState::resuming:		return "resuming";
	case PauseState::cancelling:	return "cancelling";
	}
	return "?";
}

struct Case
{
	const char *name;
	bool sbc;										// SBC mode
	bool fileChannel;								// the aborted channel is File or File2
	PauseState before;
	std::initializer_list<GCodeState> frames;		// from the base frame up
	PauseState after;
	bool reported;									// RRF tells the SBC about the pause
	std::initializer_list<GCodeState> framesAfter;	// from the base frame up
};

static void Run(const Case& c) noexcept
{
	reprap = RepRap();
	reprap.usingSbc = c.sbc;
	GCodeBuffer file(true), file2(true), gb(c.fileChannel);
	gb.SetFrames(c.frames);

	GCodes gcodes;
	gcodes.file = &file;
	gcodes.file2 = &file2;
	gcodes.pauseState = c.before;
	const bool settled = gcodes.PauseSequenceAborted(gb);

	char what[160];
	snprintf(what, sizeof(what), "pause state %s, expected %s", PauseStateName(gcodes.pauseState), PauseStateName(c.after));
	Check(gcodes.pauseState == c.after, c.name, what);
	Check(settled == (c.after != c.before), c.name, settled ? "returned true without settling the pause" : "returned false although it settled the pause");
	Check(gb.HasFrames(c.framesAfter), c.name, "wrong states of the stack frames afterwards");
	snprintf(what, sizeof(what), "%u pause reports, expected %u", reprap.sbc.reports, c.reported ? 1u : 0u);
	Check(reprap.sbc.reports == (c.reported ? 1u : 0u), c.name, what);
	Check(file.invalidated == c.reported && file2.invalidated == c.reported, c.name, c.reported ? "File and File2 not invalidated" : "File or File2 invalidated");
	if (c.reported)
	{
		Check(reprap.sbc.reportedInCriticalSection && file.invalidatedInCriticalSection && file2.invalidatedInCriticalSection, c.name,
				"the report and the invalidation of File and File2 are not in one critical section");
	}
	Check(criticalSectionDepth == 0, c.name, "critical section left open");
	snprintf(what, sizeof(what), "%u state updates, expected %u", reprap.stateUpdates, (c.after != c.before) ? 1u : 0u);
	Check(reprap.stateUpdates == ((c.after != c.before) ? 1u : 0u), c.name, what);
}

int main()
{
	using S = GCodeState;
	using P = PauseState;

	const Case cases[] =
	{
		// The abort discards the frame of the pause sequence on a channel other than File and File2
		{ "M25 in a macro (HTTP M98, filament-error.g)",	true, false, P::pausing, { S::normal, S::pausing2, S::normal }, P::paused, true, { S::normal, S::pausing2, S::normal } },
		{ "M25 in a nested macro",						true, false, P::pausing, { S::normal, S::normal, S::pausing2, S::normal, S::normal }, P::paused, true, { S::normal, S::normal, S::pausing2, S::normal, S::normal } },
		{ "eventPausing2 above the base frame",			true, false, P::pausing, { S::processingEvent, S::eventPausing2, S::normal }, P::paused, true, { S::processingEvent, S::eventPausing2, S::normal } },
		{ "filamentChangePause2 above the base frame",	true, false, P::pausing, { S::normal, S::filamentChangePause2, S::normal }, P::paused, true, { S::normal, S::filamentChangePause2, S::normal } },
		{ "pause.g not started yet",					true, false, P::pausing, { S::normal, S::pausing2 }, P::paused, true, { S::normal, S::pausing2 } },
		{ "standalone mode",							false, false, P::pausing, { S::normal, S::pausing2, S::normal }, P::paused, false, { S::normal, S::pausing2, S::normal } },

		// The base frame survives the abort and completes and reports the pause itself
		{ "M25 at the base level",						true, false, P::pausing, { S::pausing2, S::normal }, P::pausing, false, { S::pausing2, S::normal } },
		{ "eventPausing2 at the base level",			true, false, P::pausing, { S::eventPausing2, S::normal }, P::pausing, false, { S::eventPausing2, S::normal } },

		// The print goes with the abort of a file channel, so its pause must not complete
		{ "M25 in a macro of a file channel",			true, true, P::pausing, { S::normal, S::pausing2, S::normal }, P::pausing, false, { S::normal, S::normal, S::normal } },
		{ "M25 at the base level of a file channel",	true, true, P::pausing, { S::pausing1 }, P::pausing, false, { S::normal } },
		{ "M600 at the base level of a file channel",	true, true, P::pausing, { S::filamentChangePause2, S::normal }, P::pausing, false, { S::normal, S::normal } },

		// An aborted resume sequence leaves the print paused, and DSF has not been told that it was resumed
		{ "resume.g at the base level",					true, false, P::resuming, { S::resuming2, S::normal }, P::paused, false, { S::normal, S::normal } },
		{ "resume.g above the base frame",				true, false, P::resuming, { S::normal, S::resuming1, S::normal }, P::paused, false, { S::normal, S::normal, S::normal } },
		{ "moving back after resume.g",					true, false, P::resuming, { S::resuming3 }, P::paused, false, { S::normal } },
		{ "resuming, by another channel",				true, false, P::resuming, { S::normal, S::pausing2, S::normal }, P::resuming, false, { S::normal, S::pausing2, S::normal } },

		{ "no frame of the pause sequence",				true, false, P::pausing, { S::normal, S::normal }, P::pausing, false, { S::normal, S::normal } },
		{ "already paused",								true, false, P::paused, { S::normal, S::pausing2, S::normal }, P::paused, false, { S::normal, S::pausing2, S::normal } },
		{ "not paused",									true, false, P::notPaused, { S::normal, S::pausing2, S::normal }, P::notPaused, false, { S::normal, S::pausing2, S::normal } },
	};

	for (const Case& c : cases)
	{
		Run(c);
	}

	printf("%u of %u checks passed\n", checks - failures, checks);
	return (failures == 0) ? 0 : 1;
}
