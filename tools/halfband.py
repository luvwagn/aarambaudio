#!/usr/bin/env python3
"""Makes the half-band filter's taps for src/half.c and prints its response.

127 taps, Kaiser window (beta 9): flat to 0.225 of the input rate, 90.9 dB
down from 0.275 as designed (88.7 dB measured in single precision by
tests/host/half_test.c). Prints the 32 odd taps on one side,
nearest the centre first, scaled so they sum to 0.25 (the centre is 0.5, so
the gain at 0 Hz is exactly 1).

SPDX-License-Identifier: MIT
"""
import numpy as np

N, BETA = 127, 9.0
n = np.arange(N) - (N - 1) / 2
h = 0.5 * np.sinc(0.5 * n) * np.kaiser(N, BETA)
c = (N - 1) // 2
odd = np.array([h[c + k] for k in range(1, c + 1, 2)])
odd *= 0.25 / odd.sum()

full = np.zeros(N)
full[c] = 0.5
for k, v in enumerate(odd):
    full[c - (2 * k + 1)] = full[c + (2 * k + 1)] = v
resp = np.abs(np.fft.rfft(full, 1 << 16))
f = np.linspace(0, 0.5, len(resp))
print("/* passband (to 0.225): %+.5f .. %+.5f dB; stopband (from 0.275): %.1f dB */"
      % (20 * np.log10(resp[f <= 0.225].min()), 20 * np.log10(resp[f <= 0.225].max()),
         20 * np.log10(resp[f >= 0.275].max())))
for i in range(0, 32, 4):
    print("    " + ", ".join("%.10ef" % v for v in odd[i:i + 4]) + ",")
