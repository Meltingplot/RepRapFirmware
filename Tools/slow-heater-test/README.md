# Slow heater switching host test

`M950 H0 C"out7" T0 W67` creates a heater that is switched on at most once every 67 seconds (5 to 120) instead of being driven by
PWM, to limit the flicker of a mains bed heater. The port is then a plain digital output. `Q` can't be given with `W`, the heater must
be on the main board, and its model needs `S1` and no reverse control. `M950 H0` reports the period and the switch-ons of the last
600 seconds.

This test compiles the real `src/Heating/LocalHeater.cpp`, `SlowHeaterSwitch.cpp`, `Heater.cpp`, `HeaterMonitor.cpp` and `FOPDT.cpp`
on a PC and runs `LocalHeater::Spin` against a simulated bed (first order with dead time, the `M307` values of the CHX350). `shim/`
replaces the platform, the G-code buffer and the heater port. Run `make check`; `build/slow-heater-test Hold` runs one test.

Every scenario checks at each sample that the output is 0 or 1, that no window of 600 seconds has more switch-ons than allowed
(9 at 67 seconds), that no phase is shorter than 2 seconds unless the test itself switched the heater off, and that no heater fault
is raised. The scenarios are: holding 60, 85 and 110C for 2 hours; more heating power or heat loss than the model says; other
periods; a sudden heat loss; setpoint changes; `Suspend`; switching off during an on phase by `SwitchOff`, `Suspend`, the `M143`
limit, a sensor error and a bad `M307`; a setpoint next to the `M143` limit; a failed heater mat; `M303`; and the temperature that
`M116` uses.

Not covered: the output pin itself, the `Tick` ISR that calls `SwitchOff` when the Heat task has stalled, and `Heat.cpp` (parsing of
`M950`, `M116`). The bed is simulated, so the figures are no proof for a machine.
