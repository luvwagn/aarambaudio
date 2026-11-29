#!/usr/bin/env python3
"""Compare ambaudio's stereo WAV with a reference WAV (mono is doubled).
Prints the frame offset that matches, the frames compared and the largest
sample difference. Exit 0 when the largest difference is <= the limit.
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
best = None
for off in range(-4096, 4097):          # frames: out[i] == ref[i + off]
    i0 = max(0, -off); j0 = i0 + off
    n = min(len(out) // 2 - i0, len(ref) // 2 - j0, 4096)
    if n < 1024: continue
    if out[2*i0:2*(i0+n)] == ref[2*j0:2*(j0+n)]:
        best = off; break
if best is None:
    best = 0
i0 = max(0, -best); j0 = i0 + best
n = min(len(out) // 2 - i0, len(ref) // 2 - j0)
d = max((abs(out[2*i0+k] - ref[2*j0+k]) for k in range(2*n)), default=0)
print(f'offset {best} frames, {n} frames compared (out {len(out)//2}, ref {len(ref)//2}), max diff {d}')
sys.exit(0 if d <= limit else 1)
