#!/usr/bin/env python3
"""Rewrites an MP4 with its moov first into one with moov at the end (as an
MP4 written without faststart, which some FFmpeg builds no longer make):
the chunk offsets (stco/co64) are moved by the moov's size.
    moovend.py IN OUT
SPDX-License-Identifier: MIT"""
import struct, sys

data = open(sys.argv[1], 'rb').read()
boxes, i = [], 0
while i + 8 <= len(data):
    n, t = struct.unpack('>I4s', data[i:i + 8])
    boxes.append((t, data[i:i + n], i))
    i += n
moov_at = [o for t, b, o in boxes if t == b'moov'][0]
mdat_at = [o for t, b, o in boxes if t == b'mdat'][0]
if moov_at > mdat_at:
    # already at the end (an FFmpeg that writes it there, as the CI's does)
    open(sys.argv[2], 'wb').write(data)
    sys.exit(0)
moov = [b for t, b, o in boxes if t == b'moov'][0]
shift = len(moov)
moov = bytearray(moov)

def fix(buf, start, end):
    j = start
    while j + 8 <= end:
        n, t = struct.unpack('>I4s', buf[j:j + 8])
        if t in (b'trak', b'mdia', b'minf', b'stbl'):
            fix(buf, j + 8, j + n)
        elif t == b'stco':
            cnt = struct.unpack('>I', buf[j + 12:j + 16])[0]
            for k in range(cnt):
                o = j + 16 + 4 * k
                buf[o:o + 4] = struct.pack('>I', struct.unpack('>I', buf[o:o + 4])[0] - shift)
        elif t == b'co64':
            cnt = struct.unpack('>I', buf[j + 12:j + 16])[0]
            for k in range(cnt):
                o = j + 16 + 8 * k
                buf[o:o + 8] = struct.pack('>Q', struct.unpack('>Q', buf[o:o + 8])[0] - shift)
        j += n

fix(moov, 8, len(moov))
out = b''.join(b for t, b, o in boxes if t != b'moov') + bytes(moov)
open(sys.argv[2], 'wb').write(out)
