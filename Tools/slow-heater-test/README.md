# Slow heater switching host test

`M950 H0 C"out7" T0 W1760:230:0.4:1` gives the power of a mains heater in watts, and optionally the mains voltage (default 230), the
mains impedance in ohms (default 0.4, the resistance of the reference impedance of EN 61000-3-3 for one phase to neutral) and the phase
(default 1; 1, 2 or 3, or two digits like 12 for a heater between two phases). A heater that changes the voltage by 0.151% or more (200W
with the defaults) is switched slowly instead of being driven by PWM, to limit the flicker: on at most once per period. The period
follows from the voltage change by the formula of EN 61000-3-3 and is at least 5 seconds: 67 seconds at 1760W, 7 seconds at 880W.

The flicker of heaters on the same phase adds up. They all get the sum of their periods as the period, and while they hold the
temperature they are switched at least 1 second apart. A heater that would need a period of more than 120 seconds is refused. Heaters
without `W`, or below the limit, are not counted.

The port of a slowly switched heater is a plain digital output, `Q` can't be given, the heater must be on the main board, and its model
needs `S1` and no reverse control. `M950 H0` reports the phase, the period, the switch-ons of the last 600 seconds and the estimated Pst
of this heater alone.

This test compiles the real `src/Heating/LocalHeater.cpp`, `SlowHeaterSwitch.cpp`, `Heater.cpp`, `HeaterMonitor.cpp` and `FOPDT.cpp`
on a PC and runs `LocalHeater::Spin` against a simulated bed (first order with dead time, the `M307` values of the CHX350). `shim/`
replaces the platform, the G-code buffer and the heater port. Run `make check`; `build/slow-heater-test Hold` runs one test.

Every scenario checks at each sample that the output is 0 or 1, that no window of 600 seconds has more switch-ons than allowed
(9 at 1760W), that no phase is shorter than 2 seconds unless the test itself switched the heater off, and that no heater fault
is raised. The scenarios are: holding 60, 85 and 110C for 2 hours; more heating power or heat loss than the model says; other
powers; a sudden heat loss; setpoint changes; `Suspend`; switching off during an on phase by `SwitchOff`, `Suspend`, the `M143`
limit, a sensor error and a bad `M307`; a setpoint next to the `M143` limit; a failed heater mat; `M303`; and the temperature that
`M116` uses.

Not covered: the output pin itself, the `Tick` ISR that calls `SwitchOff` when the Heat task has stalled, and `Heat.cpp` (parsing of
`M950`, `M116`). The bed is simulated, so the figures are no proof for a machine.
