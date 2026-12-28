# Cancel print host test

This test runs RRF's real handling of M0, M1 and M2 on a paused or held print on a PC (finding K34 of DSF). The Makefile
copies the text out of the source at build time, as `Tools/feed-hold-m24-test` does; `cancel_print_test.cpp` lists the parts.

In SBC mode DSF ends the job when RRF reports the cancellation (`AbortFile` with `jobCancelled`), so RRF must either refuse the M0 with nothing changed
or end the print and report it in the same step:

| Case | Expected |
|---|---|
| held print | dropped, stopped and reported at once, without waiting for standstill |
| paused print, motion not stopped yet | nothing changed, M0 is tried again |
| paused print at standstill | stopped and reported |
| paused print in standalone mode | stopped, nothing reported |
| simulated print | stopped and reported, no macros |
| running print | refused, nothing changed |
| macros of the job | popped before the job file is aborted |
| `startingCancel` | waits for standstill, then cancel.g, else stop.g, else heaters off |
| M24 while the print is being cancelled | refused |

```
make check
make clean
```
