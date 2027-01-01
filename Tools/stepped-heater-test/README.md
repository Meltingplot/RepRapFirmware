# Stepped heater power host test

`M950 H0 C"out7" T0 W1760` gives the power of a heater in watts. A heater of 200W or more is a mains heater that would flicker with normal PWM
(EN 61000-3-3), so it gets 0, 1/3, 2/3 or all of its power. 200W change the voltage at the reference impedance of 0.4 ohms and 230V by 0.151%.
Without `W`, or with less power, nothing changes.

The PID controller is the normal one. What is different in `LocalHeater` for such a heater:

- For 1/3 and 2/3 the port has a PWM frequency of 33.333Hz, which is exactly three half waves of 50Hz mains. A zero crossing solid state relay then
  passes one or two of every three half waves. At other frequencies, even at 33Hz, the pattern moves against the mains, which gives
  visible slow changes. `Q` has no effect together with `W`, and can't be changed later.
- `GetSteppedPwm` is a filter behind the PID. It takes the mean of the PID output over 10 seconds and produces it in the next 10 seconds with two
  neighbouring steps, so steady control has one change of the power per period.
- The filter also counts the recent changes, as a simple replacement for a flickermeter. A change by n steps costs n * n periods, and one
  period is paid back per period. Above 30 periods the next increase of the power waits. A decrease never waits. Normal heating up and holding don't get
  there. With only 12 periods the waiting made the control unstable in some cases.
- The filter adds delay, so the PID works more gently: kP as if the dead time was three periods longer, and no faster gains for heating up.
- For a higher setpoint the heater runs at full power until the normal PID for heating up would reduce it, which is about 2C before the target. The
  sensor is at the heater mat, and the plate on it is still colder then and takes a lot of power. How much is known from the heating rate at full power,
  which has fallen by then. This power is added to the PID output, and it decays with a time constant of 200 seconds while the plate warms up.
  After a small step of 2 to 5C the temperature may drop back by 2 to 4C, because the heating rate can't be measured in such a short time.
- The heating rate is only checked at full power. Near the target, at low power, the check raised false faults.

Switching off, faults and `Suspend` write the port directly and don't wait for the filter. A setpoint that is lowered takes up to 20 seconds to reduce the power.

This needs 50Hz mains and a zero crossing relay that passes single half waves. The firmware can't check either of them. The heater must
be on the main board.

## The test

It compiles the real `src/Heating/LocalHeater.cpp`, `Heater.cpp`, `HeaterMonitor.cpp` and `FOPDT.cpp` on a PC and runs `LocalHeater::Spin` against a
simulated bed. The bed has the measured behaviour of the CHX350: a mat that heats a plate, so the sensor rises three times as fast as the `M307`
values say. Some scenarios use a bed that behaves like the model. `shim/` replaces the platform, the G-code buffer and the heater port.
Run `make check`; `build/stepped-heater-test Hold` runs one test.

## Flicker

`build/stepped-heater-test trace levels.txt` writes the power levels of an hour each at 60, 80, 90 and 110C.
`build/stepped-heater-test trace levels.txt 110 20 65 4` does it for 110C for 4 hours, while the chamber warms up from 20C to 65C. `flicker.py levels.txt`
(needs numpy and scipy) simulates the relay and a flickermeter as in IEC 61000-4-15 and prints Pst for every 10 minutes. The limits of
EN 61000-3-3 are 1 for Pst and 0.65 for Plt (two hours). With 1760W at 230V and 0.4 ohms, at 50.01Hz, the highest Plt is 0.64 for 110C in air of
20C and 0.60 in the chamber that warms up. The pattern of the steps alone gives 0.57. The pattern moves faster
against the mains when the frequency is further from 50Hz: at 50.1Hz Plt is 0.68 and 0.64, and at the ends of the range that the standard allows for the
test (50Hz +/-0.5%) up to 0.71 and 0.68, which is over the limit.
Half the power on each of two phases halves the figures.

Not covered: the output pin itself, the `Tick` ISR that calls `SwitchOff` when the Heat task has stalled, and `Heat.cpp` (parsing of
`M950`). Bed, relay, mains and flickermeter are simulated, so the figures are no proof for a machine.
