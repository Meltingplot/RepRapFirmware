# Stepped heater power host test

`M950 H0 C"out7" T0 W1760` gives the power of a heater in watts. A heater of 200W or more is a mains heater that would flicker with normal PWM
(EN 61000-3-3), so it gets 0, 1/3, 2/3 or all of its power. 200W change the voltage at the reference impedance of 0.4 ohms and 230V by 0.151%.
Without `W`, or with less power, nothing changes.

The PID controller is the normal one. What is different in `LocalHeater` for such a heater:

- For 1/3 and 2/3 the tick ISR turns the port on for one or two of every three half waves of 50Hz mains. A zero crossing solid state relay
  passes the half waves that start while the port is on. `Q` has no effect together with `W`, and can't be changed later.
- `MainsSync` tells it when to switch. The power supply leaves a small 100Hz ripple on VIN, which the firmware reads every millisecond anyway. On the
  CHX350 it has an amplitude of 26mV. `MainsSync` takes its phase every 300ms and follows it, and the port changes in the middle of a half wave. So the
  pattern never moves against the mains.
  Without this, with a fixed 33.333Hz, an extra half wave gets into the pattern or one is missing every 2 seconds when the mains have 49.75 or 50.25Hz.
- Until the phase has been steady for 3 seconds, and after 10 more bad windows than good ones, the pattern has a fixed 33.333Hz. `M950 H0` says
  `following the mains at 50.01Hz` or `not following the mains`.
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

This needs 50Hz mains and a zero crossing relay that passes single half waves. The firmware can't check the relay. The heater must be on the main board.

The time between the highest VIN and the zero crossing depends on the power supply, and the firmware can't measure it. On the CHX350, which always
has a Mean Well UHP-500-24, it is -0.1 to 2ms,
seen from the tick ISR (2027-01-01, from recordings in which the control signal moved across a zero crossing). `SwitchPhase` is in the middle between two
of these. With another power supply it could be close to a zero crossing, and then the pattern would be irregular although `M950` says that it follows the mains.
Power supply and heater must be on the same phase.

## The test

It compiles the real `src/Heating/LocalHeater.cpp`, `Heater.cpp`, `HeaterMonitor.cpp` and `FOPDT.cpp` on a PC and runs `LocalHeater::Spin` against a
simulated bed. The bed has the measured behaviour of the CHX350: a mat that heats a plate, so the sensor rises three times as fast as the `M307`
values say. Some scenarios use a bed that behaves like the model. The `Mains` tests add the mains, the ripple and the noise on VIN as measured, and a zero
crossing relay that looks at the port only when the voltage crosses zero. `vin-recorded.txt` is VIN of the CHX350 while the bed was held at 60C. `shim/` replaces the platform, the G-code buffer and the heater port.
Run `make check`; `build/stepped-heater-test Hold` runs one test.

## Flicker

`build/stepped-heater-test trace waves.txt 50.01 6.3` writes what the relay does in every half wave, for an hour each at 60, 80, 90 and 110C. The numbers are
the mains frequency and the ripple on VIN, 6.3 as measured or 0 to see it without `MainsSync`. `... trace waves.txt 50.01 6.3 110 20 65 4` does it for 110C for 4 hours,
while the chamber warms up from 20C to 65C. `flicker.py waves.txt` (needs numpy and scipy) simulates a flickermeter as in IEC 61000-4-15 and prints Pst for
every 10 minutes. The limits of EN 61000-3-3 are 1 for Pst and 0.65 for Plt (two hours). The highest Plt with 1760W at 230V and 0.4 ohms at 110C:

| Mains | 49.75Hz | 49.9Hz | 50.01Hz | 50.1Hz | 50.25Hz |
|---|---|---|---|---|---|
| air of 20C, following the mains | 0.64 | 0.63 | 0.63 | 0.63 | 0.63 |
| air of 20C, fixed 33.333Hz | 0.70 | 0.66 | 0.64 | 0.68 | 0.71 |
| chamber up to 65C, following the mains | 0.59 | 0.59 | 0.59 | 0.59 | 0.59 |
| chamber up to 65C, fixed 33.333Hz | 0.65 | 0.62 | 0.60 | 0.64 | 0.68 |

The pattern of the steps alone gives 0.57.
Half the power on each of two phases halves the figures.

Not covered: the output pin itself, `Heat::Tick` in the tick ISR, `SwitchOff` from there when the Heat task has stalled, and `Heat.cpp` (parsing of
`M950`). Whether VIN shows the ripple as well while the machine prints has not been measured. Bed, relay, mains and flickermeter are simulated, so the figures are no proof for a machine.
