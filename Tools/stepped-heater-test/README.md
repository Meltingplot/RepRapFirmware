# Stepped heater power host test

`M950 H0 C"out7" T0 W1760` gives the power of a heater in watts. A mains heater of 200W or more would flicker with normal PWM (EN 61000-3-3), so it
gets 0, 1/3, 2/3 or all of its power. Without `W`, or with less power, nothing changes. `Q` has no effect together with such a `W`.

- For 1/3 and 2/3 the tick ISR turns the port on for one or two of every three half waves. This needs a zero crossing relay that passes single half waves.
- `MainsSync` follows the mains by the 100Hz ripple that the power supply leaves on VIN, and the port changes in the middle of a half wave.
  Without a usable ripple the pattern has a fixed 33.333Hz, and then a half wave too many or too few gets into it every few seconds.
- `LocalHeater::GetSteppedPwm` takes the mean of the PID output over 10 seconds and produces it in the next 10 seconds with two neighbouring steps.
  Switching off, faults and `Suspend` write the port directly.
- The PID gets a lower kP because of this delay. After heating up it gets additional power, which decays, because the bed plate is still colder than the
  sensor at the heater mat.

`SwitchPhase` in `MainsSync.h` is for the Mean Well UHP-500-24, where the mains cross zero -0.1 to 2ms after the highest VIN. The firmware can't measure
this time, so it has to be checked with another power supply. Power supply and heater must be on the same phase.

## The test

It compiles the real files of `src/Heating` on a PC and runs `LocalHeater::Spin` against a simulated bed with the measured behaviour of the CHX350, a mat
that heats a plate. The `Mains` tests add the mains, the ripple and the noise on VIN as measured, and a zero crossing relay. `vin-recorded.txt` is VIN of the
CHX350, one value per millisecond. `shim/` replaces the platform. Run `make check`; `build/stepped-heater-test Hold` runs one test.

Not covered: the output pin itself, `Heat::Tick` in the tick ISR, and the parsing of `M950`.

## Flicker

`build/stepped-heater-test trace waves.txt 50.01 6.3 110 20 65 4` writes what the relay does in every half wave: 50.01Hz, ripple 6.3 as measured (0 is
without `MainsSync`), 110C for 4 hours while the air warms up from 20 to 65C. `flicker.py waves.txt` (needs numpy and scipy) simulates a flickermeter as in
IEC 61000-4-15. The limits of EN 61000-3-3 are 1 for Pst and 0.65 for Plt. Highest Plt with 1760W at 230V and 0.4 ohms:

| Mains | 49.75Hz | 49.9Hz | 50.01Hz | 50.1Hz | 50.25Hz |
|---|---|---|---|---|---|
| air of 20C | 0.64 | 0.63 | 0.63 | 0.63 | 0.63 |
| the same without the ripple | 0.70 | 0.66 | 0.64 | 0.68 | 0.72 |
| air up to 65C | 0.59 | 0.59 | 0.59 | 0.59 | 0.59 |
| the same without the ripple | 0.66 | 0.62 | 0.60 | 0.64 | 0.68 |

The pattern of the steps alone gives 0.57. Bed, relay, mains and flickermeter are simulated, so the figures are no proof for a machine.
