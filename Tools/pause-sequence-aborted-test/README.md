# Aborted pause sequence host test

This test runs RRF's real handling of an aborted pause sequence on a PC. The Makefile copies two functions out of `src/GCodes/GCodes.cpp`
at build time, as `Tools/feed-hold-m24-test` does:
- `GCodes::PauseSequenceAborted` (upstream 711d21892, "Fixed deadlock when aborting pause.g unexpectedly");
- `GCodes::ReportPauseToSbc`, which the text from before the fix does not have. It is optional, because that text does not call it.

`pause_sequence_aborted_test.cpp` gives them stand-ins for the parts of `GCodeBuffer`, `GCodeMachineState`, `RepRap`, `SbcInterface` and
`TaskCriticalSectionLocker` they use, with counters for what they call.

## What is tested and why

An abort of a channel calls `PauseSequenceAborted` before `AbortFile(true)` pops every frame but the base one: `SbcInterface::InvalidateChannel`
when the SBC aborts the files of the channel, and `GCodes::AbortPrint`. If a frame of the channel is in `pausing2`, `eventPausing2` or
`filamentChangePause2` while the pause state is `pausing`, the function settles the pause to `paused`, because the frame that would have done
that may be gone.

Before the fix it did not tell the SBC (finding PA1 of DSF `design/open-findings.md`). The end of `pausing2` and `eventPausing2` sets
`reportPause` (`src/GCodes/GCodes4.cpp`), which invalidates File and File2 and makes the SBC task send `PrintPaused`. Without it, DSF kept the
job processing while RRF was paused: DSF refused M0, and M24 stalled the job. Now `PauseSequenceAborted` reports the pause through
`ReportPauseToSbc`, which the end of `RunStateMachine` uses as well, in these cases only:
- the abort discards the frame, that is the frame is not the base frame. The base frame survives `AbortFile(true)`, goes on with its next
  step and reports the pause itself, so reporting it here as well could send `PrintPaused` twice;
- the channel is neither File nor File2. The abort of a file channel ends the print (`StopPrint` in `AbortPrint`, the job abort in DSF);
- SBC mode.

| Case | Expected | Before the fix |
|---|---|---|
| M25 in a macro, in a nested macro, before pause.g has started; `eventPausing2` and `filamentChangePause2` above the base frame | paused, one report, File and File2 invalidated in the same critical section | fails: no report |
| M25 and `eventPausing2` at the base level | paused, no report | passes |
| M25 in a macro of a file channel; standalone mode | paused, no report | passes |
| no frame of the pause sequence | still pausing, no report | passes |
| already paused, not paused, resuming | unchanged, no report | passes |

Each case also checks that the state is updated once when the pause state changes and that no critical section is left open.

On the text of 3.7-dev 00da63feb, before the fix, the five cases of the first row fail (15 of 70 checks) and the others pass. A variant that
also reports a pause sequence at the base level fails the two cases of the second row.

## Running

```
make check
make check GCODES_CPP=/path/to/GCodes.cpp	# another text, e.g. from before the fix
make clean
```
