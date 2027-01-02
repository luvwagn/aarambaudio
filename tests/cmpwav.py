#!/usr/bin/env python3
"""Compare ambaudio's stereo WAV with a reference WAV (mono is doubled).
Prints the frame offset that matches, the frames compared, the largest
sample difference and the SNR. Exit 0 when the largest difference is <=
the limit, or, when a minimum SNR (dB) is given as well, when the SNR is at
least that and the lengths are the same (a decoder whose noise substitution
or downmix is its own). A frame offset given after the SNR (use 0 for no
SNR) is taken instead of searched for, and the lengths must then differ by
just that (FAAD2 gave an ADTS stream's first frame, where the faad program
gives one more).
SPDX-License-Identifier: MIT"""
import struct, sys, wave
from array import array

def load(path):
    w = wave.open(path, 'rb')
    ch, n = w.getnchannels(), w.getnframes()
    a = array('h'); a.frombytes(w.readframes(n))
    if sys.byteorder == 'big': a.byteswap()
    if ch == 1:
        b = array('h', [0]) * (2 * n); b[0::2] = a; b[1::2] = a; a = b
    elif ch != 2:
        raise SystemExit(f'{path}: {ch} channels')
    return a, w.getframerate()

out, rate_o = load(sys.argv[1])
ref, rate_r = load(sys.argv[2])
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 0
if rate_o != rate_r:
    raise SystemExit(f'rate {rate_o} != {rate_r}')
fixed = int(sys.argv[5]) if len(sys.argv) > 5 else None
best = fixed
for off in range(-4096, 4097):          # frames: out[i] == ref[i + off]
    i0 = max(0, -off); j0 = i0 + off
    n = min(len(out) // 2 - i0, len(ref) // 2 - j0, 4096)
    if fixed is not None: break
    if n < 1024: continue
    if out[2*i0:2*(i0+n)] == ref[2*j0:2*(j0+n)]:
        best = off; break
if best is None:
    best = 0
i0 = max(0, -best); j0 = i0 + best
n = min(len(out) // 2 - i0, len(ref) // 2 - j0)
import math
d = 0; sig = 0; err = 0
for k in range(2*n):
    a = out[2*i0+k]; b = ref[2*j0+k]; e = a - b
    if abs(e) > d: d = abs(e)
    sig += b * b; err += e * e
snr = 10 * math.log10(sig / err) if err else float('inf')
min_snr = float(sys.argv[4]) if len(sys.argv) > 4 else None
print(f'offset {best} frames, {n} frames compared (out {len(out)//2}, ref {len(ref)//2}), max diff {d}, SNR {snr:.1f} dB')
if fixed is not None:
    same = len(out) // 2 + fixed == len(ref) // 2
    sys.exit(0 if (d <= limit or (min_snr and snr >= min_snr)) and same else 1)
if min_snr is not None:
    sys.exit(0 if (d <= limit or snr >= min_snr) and len(out) == len(ref) and best == 0 else 1)
sys.exit(0 if d <= limit else 1)
