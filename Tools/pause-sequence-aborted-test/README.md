# Aborted pause sequence host test

This test runs RRF's real handling of an aborted pause sequence on a PC. The Makefile copies two functions out of `src/GCodes/GCodes.cpp`
at build time, as `Tools/feed-hold-m24-test` does:
- `GCodes::PauseSequenceAborted` (upstream 711d21892, "Fixed deadlock when aborting pause.g unexpectedly");
- `GCodes::ReportPauseToSbc`.

`pause_sequence_aborted_test.cpp` gives them stand-ins for the parts of `GCodeBuffer`, `GCodeMachineState`, `RepRap`, `SbcInterface` and
`TaskCriticalSectionLocker` they use, with counters for what they call.

## What is tested and why

An abort of a channel calls `PauseSequenceAborted` before `AbortFile(true)` pops every frame but the base one: `SbcInterface::InvalidateChannel`
when the SBC aborts the files of the channel, and `GCodes::AbortPrint`. The function returns true if it left the print paused; the callers then
release the locks of the channel. The behaviour is the one of upstream 3.7-ch (sync of 2026-12-27), which fixed PA1 the same way as the fork
did (finding PA1 of DSF `design/open-findings.md`) and went further for resume sequences and file channels:

| Case | Expected |
|---|---|
| M25 in a macro, in a nested macro, before pause.g has started; `eventPausing2` and `filamentChangePause2` above the base frame | paused, one report, File and File2 invalidated in the same critical section |
| the same in standalone mode | paused, no report |
| M25 and `eventPausing2` at the base level: the frame survives, completes the pause and reports it itself | still pausing, no report |
| a pause sequence of a file channel, at any level: the print goes with the abort (`StopPrint` in `AbortPrint`, the job abort in DSF) | nothing settled or reported, the frames of the sequence go to `normal` |
| `resuming1` to `resuming3` at any level | back to paused, no report, that frame goes to `normal` |
| no frame of the sequence, already paused, not paused, resuming by another channel | unchanged, no report |

Each case also checks the return value and the states of the frames, that the state is updated once when the pause state changes and that no
critical section is left open.

## Running

```
make check
make check GCODES_CPP=/path/to/GCodes.cpp	# another text, e.g. from before the fix
make clean
```
