#!/bin/sh
# ambaudio host tests: make AAC files from a synthetic signal with FFmpeg,
# decode them with the host build (libfaad3) and compare with the stock faad
# decoder (FAAD2),
# then run the service protocol test (open, uneven reads, seek, end, close).
#
# Needs: ffmpeg (with its aac encoder), faad, python3, and `make host` done.
# SPDX-License-Identifier: MIT
set -eu

TOP=$(cd "$(dirname "$0")/.." && pwd)
H=$TOP/build-host
D=$H/testdata
mkdir -p "$D"
cd "$D"
FF="ffmpeg -hide_banner -loglevel error -y"
fail=0

if [ ! -f src44.wav ]; then
    # 20 s: gliding tones and pink noise, nothing copyrighted.
    $FF -f lavfi -i "aevalsrc=0.3*sin(2*PI*(220+40*sin(2*PI*0.25*t))*t)+0.2*sin(2*PI*660*t)*sin(2*PI*0.5*t)|0.3*sin(2*PI*330*t)+0.15*sin(2*PI*(880+200*sin(2*PI*0.1*t))*t):s=44100:d=20" \
        -f lavfi -i "anoisesrc=c=pink:a=0.08:d=20:r=44100" \
        -filter_complex "[0][1]amix=inputs=2:normalize=0,aformat=channel_layouts=stereo" src44.wav
fi
PAN="pan=5.1|FL=c0|FR=c1|FC=0.5*c0+0.5*c1|LFE=0.1*c0|BL=c0|BR=c1"
[ -f lc44s.m4a ]      || $FF -i src44.wav -c:a aac -b:a 128k lc44s.m4a                      # moov at the end
[ -f lc44s_fast.m4a ] || $FF -i src44.wav -c:a aac -b:a 128k -movflags +faststart lc44s_fast.m4a
[ -f lc48s.aac ]      || $FF -i src44.wav -ar 48000 -c:a aac -b:a 160k -f adts lc48s.aac
[ -f lc22m.m4a ]      || $FF -i src44.wav -ac 1 -ar 22050 -c:a aac -b:a 64k lc22m.m4a
[ -f mc51.m4a ]       || $FF -i src44.wav -af "$PAN" -ar 48000 -c:a aac -b:a 320k mc51.m4a
# Without PNS (noise substitution is random, so a seek cannot match a straight
# decode exactly): for the seek tests.
[ -f lc44np.m4a ]     || $FF -i src44.wav -c:a aac -aac_pns 0 -b:a 128k lc44np.m4a
[ -f lc48np.aac ]     || $FF -i src44.wav -ar 48000 -c:a aac -aac_pns 0 -b:a 160k -f adts lc48np.aac
[ -f mc51np.m4a ]     || $FF -i src44.wav -af "$PAN" -ar 48000 -c:a aac -aac_pns 0 -b:a 320k mc51np.m4a
# 32 kHz: a rate AAR's audio group does not offer (the fallback test)
[ -f lc32.m4a ]       || $FF -i src44.wav -ar 32000 -c:a aac -aac_pns 0 -b:a 96k lc32.m4a

run() { "$H/$1" --headless --root . -- "$@" 2>&1 | grep -v '^aar-host:' || true; }

[ -f lc22mnp.m4a ]    || $FF -i src44.wav -ac 1 -ar 22050 -c:a aac -aac_pns 0 -b:a 64k lc22mnp.m4a
[ -f lc44npend.m4a ] || python3 "$TOP/tests/moovend.py" lc44np.m4a lc44npend.m4a

# libfaad3 against FAAD2's faad: the same frames, within one step (rounding).
# The first frame gives no samples, as FAAD2 in this app did: the faad program
# gives it for ADTS, so ADTS is 1024 frames behind it (and the same length
# but for those). With noise substitution (PNS) the noise is each decoder's
# own, and so is the 5.1 downmix's level: there, the same length and
# alignment, and at least 40 dB (PNS) or 8 dB (5.1) from FAAD2.
cmp_faad() {
    f=$1; b=${f%.*}
    faad -q -d -o "ref_$b.wav" "$f" >/dev/null 2>&1
    "$H/ambaudio" --headless --root . -- "$f" "out_$b.wav" --wav >/dev/null 2>&1
    printf '%-16s ' "$f"
    case $f in *.aac) off=1024 ;; *) off=0 ;; esac
    if python3 "$TOP/tests/cmpwav.py" "out_$b.wav" "ref_$b.wav" "$2" "${3:-0}" "$off"; then :; else fail=1; fi
}
echo "== decoding against faad (FAAD2): within 1 step without PNS"
for f in lc44np.m4a lc44npend.m4a lc48np.aac lc22mnp.m4a; do cmp_faad "$f" 1; done
echo "== with PNS, and 5.1: the same length and alignment, 40 dB (PNS), 8 dB (5.1's downmix)"
for f in lc44s.m4a lc44s_fast.m4a lc48s.aac lc22m.m4a; do cmp_faad "$f" 1 40; done
for f in mc51.m4a mc51np.m4a; do cmp_faad "$f" 1 8; done

echo "== service protocol (open, uneven reads, seek to 9 s, end, close, quit)"
for f in lc44np.m4a lc48np.aac mc51np.m4a lc22m.m4a; do
    b=${f%.*}
    "$H/ambaudio" --headless --root . -- "$f" "raw_$b.raw" >/dev/null 2>&1
    printf '%-16s ' "$f"
    out=$("$H/svc_test" --headless --root . -- "$f" "raw_$b.raw" 9000 2>&1 || true)
    if printf '%s\n' "$out" | grep -q '^PASS'; then
        printf '%s\n' "$out" | grep '^after the seek' || true
    else
        echo "FAIL"; printf '%s\n' "$out"; fail=1
    fi
done

echo "== audio-group route (protocols 2, 4): what the output played must equal the decode,"
echo "   and the history's frames before R the track's at the played count"
for f in lc44np.m4a lc48np.aac mc51np.m4a lc22m.m4a; do
    b=${f%.*}
    printf '%-16s ' "$f"
    out=$("$H/svc_test" --headless --audio-null --audio-dump "aud_$b.raw" --root . -- \
          "$f" "raw_$b.raw" 0 audio 2>&1 || true)
    if printf '%s\n' "$out" | grep -q '^PASS' &&
       python3 -c "
import sys
from array import array
d = array('h'); d.frombytes(open('aud_$b.raw', 'rb').read())
r = array('h'); r.frombytes(open('raw_$b.raw', 'rb').read())
if sys.byteorder == 'little': r.byteswap()
else: d.byteswap()
sys.exit(0 if d == r else 1)"; then
        echo "played == decode ($(($(wc -c < "aud_$b.raw") / 4)) frames); $(printf '%s\n' "$out" | grep -o 'history: [0-9]* checks') ok"
    else
        echo "FAIL"; printf '%s\n' "$out"; fail=1
    fi
done
printf '%-16s ' "pause/volume/seek"
out=$("$H/svc_test" --headless --audio-null --root . -- lc44np.m4a raw_lc44np.raw 9000 audioctl 2>&1 || true)
if printf '%s\n' "$out" | grep -q '^PASS'; then echo "ok"; else echo "FAIL"; printf '%s\n' "$out"; fail=1; fi
printf '%-16s ' "fallback (32 kHz)"
"$H/ambaudio" --headless --root . -- lc32.m4a raw_lc32.raw >/dev/null 2>&1
out=$("$H/svc_test" --headless --root . -- lc32.m4a raw_lc32.raw 9000 fallback 2>&1 || true)
if printf '%s\n' "$out" | grep -q '^PASS'; then echo "ring route, as it should"; else echo "FAIL"; printf '%s\n' "$out"; fail=1; fi

echo "== the ring's format (protocol 3): rate halved or quartered, mono, 8-bit"
printf '%-16s ' "half_test"
out=$("$H/half_test" 2>&1 || true)
if printf '%s\n' "$out" | grep -q '^PASS'; then
    printf '%s\n' "$out" | grep -E 'folds|fold to|level' | sed -n '1p;6p' | tr '\n' ';'; echo
else
    echo "FAIL"; printf '%s\n' "$out"; fail=1
fi
# file, divisor, format (1 mono, 2 8-bit), seek ms (0: none)
for c in "lc44np.m4a 2 0 0" "lc48np.aac 2 3 0" "mc51np.m4a 4 0 0" "lc22m.m4a 2 0 0" \
         "lc44np.m4a 2 1 9000" "lc48np.aac 4 2 9000" "lc44np.m4a 1 3 9000" "lc22m.m4a 2 2 9000"; do
    set -- $c
    b=${1%.*}
    printf '%-16s /%s fmt %s %-5s ' "$1" "$2" "$3" "$([ "$4" = 0 ] && echo end || echo "seek")"
    [ -f "raw_$b.raw" ] || "$H/ambaudio" --headless --root . -- "$1" "raw_$b.raw" >/dev/null 2>&1
    out=$("$H/svc_test" --headless --root . -- "$1" "raw_$b.raw" "$4" format "$2" "$3" \
          $([ "$4" = 0 ] && echo noseek) 2>&1 || true)
    if printf '%s\n' "$out" | grep -q '^PASS'; then
        reached=$(printf '%s\n' "$out" | sed -n 's/^REACHED //p')
        src=$(printf '%s\n' "$out" | sed -n 's/^SRCRATE //p')
        if res=$(python3 "$TOP/tests/fmtcheck.py" "raw_$b.raw" fmt_before.raw fmt_after.raw "$2" "$3" "${reached:-0}" "$src"); then
            printf '%s\n' "$res" | tail -1
        else
            echo "FAIL"; printf '%s\n' "$res"; fail=1
        fi
    else
        echo "FAIL"; printf '%s\n' "$out"; fail=1
    fi
done
printf '%-16s ' "divisor 3"
out=$("$H/svc_test" --headless --root . -- lc44np.m4a raw_lc44np.raw 0 format 3 0 noseek 2>&1 || true)
if printf '%s\n' "$out" | grep -q 'OPENED status -'; then echo "refused, as it should"; else echo "FAIL"; printf '%s\n' "$out"; fail=1; fi

echo "== push mode (protocol 5): the file's bytes from the client, as a server's would come"
# moov at the end (asked for from the end, then from the data again), at the
# start, ADTS (its seek counts frames from the start: asked for from 0), 5.1;
# a slow network (the app waits, and the seek comes while it does); a seek
# back; ADTS without a size
for c in "lc44npend.m4a push 9000" "lc44np.m4a push 9000" "lc48np.aac push 9000" "mc51np.m4a push 9000" \
         "lc44npend.m4a pushslow 9000" "mc51np.m4a push 500" "lc48np.aac pushnosize 9000"; do
    set -- $c
    b=${1%.*}
    printf '%-16s %-11s %-5s ' "$1" "$2" "$3"
    [ -f "raw_$b.raw" ] || "$H/ambaudio" --headless --root . -- "$1" "raw_$b.raw" >/dev/null 2>&1
    out=$("$H/svc_test" --headless --root . -- "$1" "raw_$b.raw" "$3" "$2" 2>&1 || true)
    if printf '%s\n' "$out" | grep -q '^PASS'; then
        printf '%s; %s\n' "$(printf '%s\n' "$out" | grep -o '^push: [0-9]* NEEDs.*message' | sed 's/, [0-9]* segments;//')" \
            "$(printf '%s\n' "$out" | grep -o 'matches the reference from frame [0-9]*')"
    else
        echo "FAIL"; printf '%s\n' "$out" | tail -15; fail=1
    fi
done
printf '%-16s %-11s %-5s ' "cut.m4a" "push" ""
[ -f raw_lc44s_fast.raw ] || "$H/ambaudio" --headless --root . -- lc44s_fast.m4a raw_lc44s_fast.raw >/dev/null 2>&1
head -c 100000 lc44s_fast.m4a > cut.m4a
out=$("$H/svc_test" --headless --root . -- cut.m4a raw_lc44s_fast.raw 0 push 2>&1 || true)
if printf '%s\n' "$out" | grep -q 'END: status\|OPENED status'; then
    echo "ends cleanly: $(printf '%s\n' "$out" | grep -o 'END: status [-0-9]*\|OPENED status [-0-9]*' | head -1)"
else
    echo "FAIL"; printf '%s\n' "$out" | tail -8; fail=1
fi

echo "== broken and foreign files must fail cleanly"
head -c 100000 lc44s_fast.m4a > cut.m4a
head -c 3000 lc44s.m4a > cut2.m4a
cp src44.wav notaac.m4a
for f in cut.m4a cut2.m4a notaac.m4a; do
    printf '%-16s ' "$f"
    "$H/ambaudio" --headless --root . -- "$f" "x.raw" 2>&1 | grep -v '^aar-host:' | head -3 | tr '\n' ' '
    echo
done

[ $fail -eq 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; exit 1; }
