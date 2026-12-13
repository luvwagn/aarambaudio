#!/usr/bin/env python3
"""ambaudio: checks the ring's format (protocol 3) against an independent
filtering of the reference decode.

  fmtcheck.py REF.raw BEFORE.raw AFTER.raw DIV FMT REACHED_MS SRC_RATE

REF.raw is the track's straight decode (S16BE stereo, the command line's
output). The filter's taps are read from src/half.c; the filtering here is
numpy's own convolution in double precision (half.c works in single), so
samples may differ by one step of the output's resolution, no more.

BEFORE must be a prefix of the reference in the asked format. AFTER (what came
after a seek; empty with noseek) must be found in it from the frame the seek
reached, on either sample grid (a seek can land on an odd frame), and run to
its end.

SPDX-License-Identifier: MIT
"""
import os
import re
import sys

import numpy as np

MONO, S8 = 1, 2
HERE = os.path.dirname(os.path.abspath(__file__))


def taps():
    src = open(os.path.join(HERE, "..", "src", "half.c")).read()
    body = src[src.index("static const float tap[32]"):]
    body = body[:body.index("};")]
    t = [float(v) for v in re.findall(r"(-?\d\.\d+e[-+]\d+)f", body)]
    assert len(t) == 32, len(t)
    h = np.zeros(127)
    h[63] = 0.5
    for k, v in enumerate(t):
        h[63 - (2 * k + 1)] = v
        h[63 + (2 * k + 1)] = v
    return h


H = taps()


def halve(x, phase=0):
    """x: float frames (n, 2). Centred filtering, every second frame from phase."""
    out = np.empty(((len(x) - phase + 1) // 2, 2))
    for ch in range(2):
        y = np.convolve(x[:, ch], H)[63:63 + len(x)]
        out[:, ch] = y[phase::2]
    return out


def to_format(y, fmt):
    """Float stereo frames to the ring's bytes, as svc.c makes them."""
    s = np.where(y >= 0, np.floor(y + 0.5), np.ceil(y - 0.5))
    s = np.clip(s, -32768, 32767).astype(np.int32)
    if fmt & MONO:
        s = (s[:, 0] + s[:, 1]) >> 1
        s = s.reshape(-1, 1)
    if fmt & S8:
        return (s >> 8).astype(np.int8)
    return s.astype(np.int16)


def parse(raw, fmt):
    ch = 1 if fmt & MONO else 2
    if fmt & S8:
        return np.frombuffer(raw, dtype=np.int8).astype(np.int32).reshape(-1, ch)
    return np.frombuffer(raw, dtype=">i2").astype(np.int32).reshape(-1, ch)


def convert(x, div, fmt, phase=0):
    y = halve(x, phase)
    if div == 4:
        y = halve(y)
    return to_format(y, fmt).astype(np.int32)


def main():
    ref_path, before_path, after_path = sys.argv[1:4]
    div, fmt, reached, rate = (int(v) for v in sys.argv[4:8])
    x = np.frombuffer(open(ref_path, "rb").read(), dtype=">i2").astype(np.float64).reshape(-1, 2)
    before = parse(open(before_path, "rb").read(), fmt)
    after = parse(open(after_path, "rb").read(), fmt)
    want = convert(x, div, fmt) if div > 1 else to_format(x, fmt).astype(np.int32)

    if len(before) > len(want):
        print("FAIL: %d frames before the seek, the reference has %d" % (len(before), len(want)))
        return 1
    d = np.abs(before - want[:len(before)]).max() if len(before) else 0
    if d > 1:
        bad = int(np.argmax(np.abs(before - want[:len(before)]).max(axis=1) > 1))
        print("FAIL: before the seek, frame %d differs by %d" % (bad, d))
        return 1
    exact = int((before == want[:len(before)]).all(axis=1).sum())
    print("before: %d frames, within %d step(s) of numpy's filtering (%.3f%% exact)"
          % (len(before), d, 100.0 * exact / max(1, len(before))))
    if not len(after):
        if len(before) != len(want):
            print("FAIL: %d frames to the end, the reference has %d" % (len(before), len(want)))
            return 1
        print("to the end: %d frames, as the reference" % len(before))
        return 0

    # After the seek: the decoder and the filter restart, so skip their start.
    f0 = reached * rate // 1000
    skip = 8192 // div + 64
    win = min(len(after) - skip, rate // div)
    for phase in ((0, 1) if div == 2 else (0, 1, 2, 3)):
        if div == 4:
            y = halve(halve(x, phase % 2), phase // 2)
            grid = to_format(y, fmt).astype(np.int32)
        else:
            grid = convert(x, div, fmt, phase) if div > 1 else want
        guess = (f0 - phase) // div
        for delta in range(-16384 // div, 16384 // div + 1):
            at = guess + delta
            if at < 0 or at + skip + win > len(grid):
                continue
            if np.abs(after[skip:skip + win] - grid[at + skip:at + skip + win]).max() <= 1:
                end = len(grid) - at
                if len(after) != end:
                    print("FAIL: after the seek, %d frames; the reference has %d from there"
                          % (len(after), end))
                    return 1
                if np.abs(after[skip:] - grid[at + skip:]).max() > 1:
                    print("FAIL: after the seek, the rest differs")
                    return 1
                print("after: %d frames from the track's frame %d (SEEKED: %d ms = frame %d), "
                      "to the end" % (len(after), at * div + phase, reached, f0))
                return 0
    print("FAIL: what came after the seek is not in the reference")
    return 1


if __name__ == "__main__":
    sys.exit(main())
