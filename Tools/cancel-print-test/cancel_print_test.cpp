// Host test of M0/M1/M2 on a paused or held print, compiled from the real text that the Makefile extracts: the cancel branch of M0 and the start of M24
// in GCodes::HandleMcode (src/GCodes/GCodes2.cpp), GCodes::DiscardJobReadAhead (src/GCodes/GCodes3.cpp) and case GCodeState::startingCancel of
// GCodes::RunStateMachine (src/GCodes/GCodes4.cpp). See README.md. The test plays the parts of GCodeBuffer, Move, Heat and RepRap that this text uses and
// records what it calls, in order.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#define HAS_SBC_INTERFACE 1

enum class PauseState : uint8_t { notPaused = 0, pausing, paused, resuming, cancelling };
enum class GCodeState : uint8_t { normal, startingCancel, cancelling };
enum class GCodeResult : uint8_t { notFinished, ok, warning, error };
enum class StopPrintReason : uint8_t { normalCompletion, userCancelled, abort };

static std::string calls;							// what the text has called, in order
static void Called(const std::string& name) { calls += (calls.empty() ? "" : " ") + name; }

struct Mutex { };
struct MutexLocker { explicit MutexLocker(Mutex&) noexcept { } ~MutexLocker() { } };

struct Reply { void copy(const char *s) noexcept { text = s; } std::string text; };

struct GCodeMachineState { bool doingFileMacro = false, lastCodeFromSbc = false; };

class GCodeBuffer
{
public:
	explicit GCodeBuffer(const char *n) : name(n), frames(1) { }
	GCodeMachineState& LatestMachineState() noexcept { return frames.back(); }
	bool PopState(bool) noexcept { Called(name + ".Pop"); frames.pop_back(); return true; }
	void AbortFile(bool abortAll, bool cancelled) noexcept { Called(name + ".AbortFile" + (abortAll ? "+all" : "") + (cancelled ? "+cancelled" : "")); }
	void Invalidate() noexcept { }
	void Init() noexcept { }
	void SetReplyVoid(bool) noexcept { }
	GCodeState GetState() const noexcept { return state; }
	void SetState(GCodeState s) noexcept { state = s; }

	std::string name;
	std::vector<GCodeMachineState> frames;
	GCodeState state = GCodeState::normal;
	Mutex mutex;
};

struct Move { bool IsFeedHoldActive() const noexcept { return held; } bool held = false; };
struct PrintMonitor { bool IsPrinting() const noexcept { return printing; } bool printing = true; };
struct Heat { void SwitchOffAll(bool) noexcept { Called("HeatersOff"); } };
struct RepRap
{
	Move& GetMove() noexcept { return move; }
	PrintMonitor& GetPrintMonitor() noexcept { return monitor; }
	Heat& GetHeat() noexcept { return heat; }
	bool UsingSbcInterface() const noexcept { return sbc; }
	Move move; PrintMonitor monitor; Heat heat; bool sbc = true;
};
static RepRap reprap;

struct MovementState { int number; int GetNumber() const noexcept { return number; } };

class GCodes
{
public:
	bool M0(GCodeBuffer& gb, Reply& reply, GCodeResult& result) noexcept;		// false if M0 has to be tried again
	bool M24(Reply& reply, GCodeResult& result) noexcept;						// true if M24 carries on to resume or start the print
	void StartingCancel(GCodeBuffer& gb) noexcept;
	void DiscardJobReadAhead() noexcept;

	void DiscardQueuedMotion() noexcept { Called("DiscardMotion"); reprap.move.held = false; }
	void AbortStateMachine(GCodeBuffer&) noexcept { }
	void UnlockAll(GCodeBuffer&) noexcept { }
	GCodeBuffer *GetFileGCode(int n) noexcept { return (n == 0) ? &file : &file2; }
	bool LockAllMovementSystemsAndWaitForStandstill(GCodeBuffer&) noexcept { Called("Wait"); return standstill; }
	bool IsSimulating() const noexcept { return simulating; }
	void StopPrint(GCodeBuffer *, StopPrintReason r) noexcept { Called((r == StopPrintReason::userCancelled) ? "StopPrint" : "StopPrint?"); pauseState = PauseState::notPaused; simulating = false; reprap.monitor.printing = false; }
	bool DoFileMacro(GCodeBuffer&, const char *f, bool, int) noexcept { Called(f); return cancelExists ? true : (stopExists && f == std::string(STOP_G)); }

	static constexpr const char *CANCEL_G = "cancel.g", *STOP_G = "stop.g";
	static constexpr int SystemHelperMacroCode = 0;
	MovementState moveStates[2] = { { 0 }, { 1 } };
	GCodeBuffer file{"File"}, file2{"File2"};
	PauseState pauseState = PauseState::notPaused;
	bool standstill = true, simulating = false, cancelExists = true, stopExists = true;
};

#include "DiscardJobReadAhead.inc"

bool GCodes::M0(GCodeBuffer& gb, Reply& reply, GCodeResult& result) noexcept
{
#include "M0Cancel.inc"
	return true;
}

bool GCodes::M24(Reply& reply, GCodeResult& result) noexcept
{
#include "M24.inc"
	else
	{
		return true;
	}
	return false;
}

void GCodes::StartingCancel(GCodeBuffer& gb) noexcept
{
	switch (gb.GetState())
	{
#include "StartingCancel.inc"
	default:
		break;
	}
}

static int failures = 0, passes = 0;
static void Check(const char *name, bool ok)
{
	(ok ? passes : failures)++;
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, ok ? "" : ": ", ok ? "" : calls.c_str());
}

int main()
{
	const auto run = [](const char *name, bool sbc, bool held, PauseState before, bool standstill, bool simulating, const char *expectedCalls, bool done, PauseState after, GCodeState state, GCodeResult expectedResult)
	{
		GCodes g; GCodeBuffer gb("HTTP"); Reply reply; GCodeResult result = GCodeResult::ok;
		reprap = RepRap(); reprap.sbc = sbc; reprap.move.held = held;
		g.pauseState = before; g.standstill = standstill; g.simulating = simulating;
		calls.clear();
		const bool finished = g.M0(gb, reply, result);
		Check(name, calls == expectedCalls && finished == done && g.pauseState == after && gb.state == state && result == expectedResult);
	};
	using P = PauseState; using S = GCodeState; using R = GCodeResult;
	const char *const reported = "File.AbortFile+all+cancelled File2.AbortFile+all+cancelled StopPrint";
	run("held print is stopped and reported without a wait", true, true, P::notPaused, false, false, (std::string("DiscardMotion ") + reported).c_str(), true, P::cancelling, S::startingCancel, R::ok);
	run("held jog of a paused print", true, true, P::paused, false, false, (std::string("DiscardMotion ") + reported).c_str(), true, P::cancelling, S::startingCancel, R::ok);
	run("held print, standalone", false, true, P::notPaused, false, false, "DiscardMotion StopPrint", true, P::cancelling, S::startingCancel, R::ok);
	run("paused print that still moves is left alone", true, false, P::paused, false, false, "Wait", false, P::paused, S::normal, R::ok);
	run("paused print is stopped and reported", true, false, P::paused, true, false, (std::string("Wait ") + reported).c_str(), true, P::cancelling, S::startingCancel, R::ok);
	run("paused print, standalone", false, false, P::paused, true, false, "Wait StopPrint", true, P::cancelling, S::startingCancel, R::ok);
	run("simulated print runs no macros", true, false, P::paused, true, true, (std::string("Wait ") + reported).c_str(), true, P::notPaused, S::normal, R::ok);
	run("running print is refused", true, false, P::notPaused, true, false, "", true, P::notPaused, S::normal, R::error);
	run("resuming print is refused", true, false, P::resuming, true, false, "", true, P::resuming, S::normal, R::error);

	{
		GCodes g;
		reprap = RepRap();
		g.file.frames.push_back({ true, true });
		g.file.frames.push_back({ true, true });
		calls.clear();
		g.DiscardJobReadAhead();
		Check("macros go before the job file", calls == "File.Pop File.Pop File.AbortFile+all+cancelled File2.AbortFile+all+cancelled");
	}

	const auto start = [](const char *name, bool standstill, bool cancelExists, bool stopExists, const char *expectedCalls, S state)
	{
		GCodes g; GCodeBuffer gb("HTTP");
		gb.state = S::startingCancel; g.pauseState = P::cancelling;
		g.standstill = standstill; g.cancelExists = cancelExists; g.stopExists = stopExists;
		calls.clear();
		g.StartingCancel(gb);
		Check(name, calls == expectedCalls && gb.state == state && g.pauseState == P::cancelling);
	};
	start("macros wait for standstill", false, true, true, "Wait", S::startingCancel);
	start("cancel.g", true, true, true, "Wait cancel.g", S::cancelling);
	start("stop.g without cancel.g", true, false, true, "Wait cancel.g stop.g", S::cancelling);
	start("heaters off without both", true, false, false, "Wait cancel.g stop.g HeatersOff", S::cancelling);

	const auto m24 = [](const char *name, P state, bool carriesOn, R expected)
	{
		GCodes g; Reply reply; R result = R::ok;
		g.pauseState = state;
		Check(name, g.M24(reply, result) == carriesOn && result == expected);
	};
	m24("M24 while cancelling is refused", P::cancelling, false, R::error);
	m24("M24 of a paused print goes on", P::paused, true, R::ok);
	m24("M24 while resuming is ignored", P::resuming, false, R::ok);

	printf("%d passed, %d failed\n", passes, failures);
	return failures != 0;
}
