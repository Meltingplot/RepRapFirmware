#!/usr/bin/env python3
"""Pst of the half waves that 'stepped-heater-test trace <file>' has written, see README.md.

Usage: flicker.py <file> [watts [volts [ohms [Hz]]]]
The flickermeter follows IEC 61000-4-15 for a 230V 50Hz lamp. It is scaled to two points of its table of rectangular voltage changes
and prints the others as a check."""
import sys
import numpy as np
from scipy import signal

HALF_WAVE = 20                  # samples
WINDOW, SETTLE = 600, 30        # seconds


def raw_pst(on, change, hz=50.0):
    """on: 1 for every mains half wave in which the load is on, change: voltage change as a fraction"""
    FS = HALF_WAVE * 2 * hz     # samples per second
    t = np.arange(len(on) * HALF_WAVE) / FS
    v = np.sin(2 * np.pi * hz * t) * (1 - change * np.repeat(on, HALF_WAVE))
    x = v ** 2 / np.mean(v ** 2)
    x -= x[:int(FS)].mean()
    x = signal.sosfilt(signal.butter(1, 0.05, 'high', fs=FS, output='sos'), x)
    x = signal.sosfilt(signal.butter(6, 35, 'low', fs=FS, output='sos'), x)
    k, l, w1, w2, w3, w4 = 1.74802, *(2 * np.pi * f for f in (4.05981, 9.15494, 2.27979, 1.22535, 21.9))
    x = signal.lfilter(*signal.bilinear([k * w1, 0], [1, 2 * l, w1 ** 2], FS), x)
    x = signal.lfilter(*signal.bilinear([1 / w2, 1], np.polymul([1 / w3, 1], [1 / w4, 1]), FS), x)
    p = signal.lfilter(*signal.bilinear([1], [0.3, 1], FS), x ** 2)[int(SETTLE * FS):int((SETTLE + WINDOW) * FS):10]
    q = lambda *shares: np.mean([np.percentile(p, 100 - s) for s in shares])
    return np.sqrt(.0314 * q(.1) + .0525 * q(.7, 1, 1.5) + .0657 * q(2.2, 3, 4) + .28 * q(6, 8, 10, 13, 17) + .08 * q(30, 50, 80))


NUM = (WINDOW + SETTLE) * 100
half_waves = np.arange(NUM)
TABLE = {1: 2.715, 2: 2.191, 7: 1.45, 39: .894, 110: .722, 1052: .276, 1620: .407}     # changes per minute: percent for Pst 1
check = {c: raw_pst((half_waves * 0.01 * c / 60).astype(int) % 2, d / 100) for c, d in TABLE.items()}
scale = 2 / (check[39] + check[110])
print('flickermeter check, should be 1:', ' '.join(f'{c}/min {v * scale:.3f}' for c, v in check.items()))

on = np.fromfile(sys.argv[1], dtype=np.uint8) - ord('0')
watts, volts, ohms, hz = (float(a) if a else d for a, d in zip((sys.argv[2:] + [None] * 4)[:4], (1760, 230, 0.4, 50)))
change = ohms * watts / volts ** 2
num, step = int((WINDOW + SETTLE) * 2 * hz), int(WINDOW * 2 * hz)
values = [scale * raw_pst(on[start:start + num].astype(float), change, hz) for start in range(0, len(on) - num + 1, step)]
print('Pst', ' '.join(f'{v:.2f}' for v in values))
if len(values) >= 12:
    print(f'highest Pst {max(values):.2f}, highest Plt {max(np.mean(np.array(values[i:i + 12]) ** 3) ** (1 / 3) for i in range(len(values) - 11)):.2f}')
