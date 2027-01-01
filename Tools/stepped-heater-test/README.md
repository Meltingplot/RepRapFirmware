# Stepped heater power host test

`M950 H0 C"out7" T0 W1760:230:0.4:1` gives the power of a mains heater in watts, and optionally the mains voltage (default 230), the
mains impedance in ohms (default 0.4, the resistance of the reference impedance of EN 61000-3-3 for one phase to neutral) and the phase
(default 1; 1, 2 or 3, or two digits like 12 for a heater between two phases). A heater that changes the voltage by 0.151% or more (200W
with the defaults) is not driven by PWM but gets 0, 1/3, 2/3 or all of its power, to limit the flicker.

For 1/3 and 2/3 the port has a PWM frequency of 33.33Hz, which is exactly three half waves of 50Hz mains. A zero crossing solid state relay
then passes one or two of every three half waves. The eye hardly sees this frequency. At other frequencies, even at 33Hz, the pattern moves
against the mains, which gives visible slow changes. The firmware sets the mean power in periods of 10 seconds, with at most one
change up and one change down between two neighbouring levels. It heats up at full power, and the power rises one level at a time.

The voltage changes of the heaters on a phase are added up, and a heater is refused if the sum is more than 1.35% (1785W with the
defaults). Heaters without `W`, or below the limit of 0.151%, are not counted. `Q` can't be given, the heater must be on the main board on a
pin that can produce 33.33Hz, and its model needs `S1` and no reverse control. `M950 H0` reports the phase, the voltage changes and the
present power level. The temperature stays at least 2C below the limit of a heater monitor (`M143`), also if the setpoint is higher,
so `M116` may wait for ever if the setpoint is less than 2C below the limit.

This needs 50Hz mains and a zero crossing relay that passes single half waves. The firmware can't check either of them.

## The test

It compiles the real `src/Heating/LocalHeater.cpp`, `SteppedHeaterPower.cpp`, `Heater.cpp`, `HeaterMonitor.cpp` and `FOPDT.cpp` on a PC and
runs `LocalHeater::Spin` against a simulated bed. The bed has the measured behaviour of the CHX350: a mat that heats a plate, so the sensor rises
three times as fast as the `M307` values say. Some scenarios use a bed that behaves like the model. `shim/` replaces the platform, the G-code
buffer and the heater port. Run `make check`; `build/stepped-heater-test Hold` runs one test.

Every scenario checks at each sample that the power is one of the four levels, that the port has the right frequency, that the power rises by one
level at a time and not within 2 seconds after the last change, and that no heater fault is raised. The scenarios are: holding 60, 80, 90 and
110C; more or less heating power or heat loss than the model says; other powers; a sudden heat loss, a cold load and a wrong reading; setpoint
changes; cooling down; `Suspend`; switching off at each level by `SwitchOff`, `Suspend`, the `M143` limit, a sensor error and a bad `M307`; a
setpoint next to the `M143` limit; a failed heater mat; `M303`; and heaters on the same and on different phases.

## Flicker

`build/stepped-heater-test trace levels.txt` writes the power levels of an hour each at 60, 80, 90 and 110C.
`build/stepped-heater-test trace levels.txt 110 20 65 4` does it for 110C for 4 hours, while the chamber warms up from 20C to 65C. `flicker.py levels.txt` (needs numpy
and scipy) simulates the relay and a flickermeter as in IEC 61000-4-15 and prints Pst for every 10 minutes. With 1760W at 230V and 0.4 ohms it is
0.57 to 0.64, where the pattern of the levels alone gives 0.57. The limits of EN 61000-3-3 are 1 for Pst and 0.65 for Plt (two hours). The
highest figure is for 110C with the air around the bed at 20C. In a chamber that warms up to 45C or more the bed needs less power, and Plt
is 0.60 or less; the chamber of the CHX350 reaches about 65C. These figures are for
50.01Hz. The pattern moves faster against the mains when the frequency is further from 50Hz: at 50.1Hz Plt is 0.63 in the warm chamber and 0.70 in the
worst case, which is over the limit. Half the power on each of two phases halves the figures.

Not covered: the output pin itself, the `Tick` ISR that calls `SwitchOff` when the Heat task has stalled, and `Heat.cpp` (parsing of
`M950`, `M116`). Bed, relay, mains and flickermeter are simulated, so the figures are no proof for a machine.
