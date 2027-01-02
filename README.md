# aarambaudio: ambaudio

[![CI](https://github.com/luvwagn/aarambaudio/actions/workflows/ci.yml/badge.svg)](https://github.com/luvwagn/aarambaudio/actions/workflows/ci.yml)

`ambaudio.elf` is an [AAR](https://github.com/BlitterStudio/aar) app that decodes sound the
ZZ9000's firmware does not, for [Ambiance](https://github.com/luvwagn/Ambiance).
The 68k only opens files and plays the decoded PCM; the decoding runs on the
card's Cortex-A9.

Status: **prototype 0.6** (1 Jan 2027). AAC only. Tested on the PC (AAR's SDL
host runner) and under QEMU; 0.4 ran on a real ZZ9000 (Zorro III, A3000) on
30 Dec 2026. Built against AAR
`c89a1f4`, the commit ZZ9000 firmware v3.0.0-rc2 pins (AAR API 0.6).

| Codec | Containers | Decoder |
|---|---|---|
| AAC-LC, HE-AAC v1/v2 | MP4/M4A (moov before or after mdat), ADTS (.aac) | libfaad3 (FAAC) |

The decoder is libfaad3, the AAC decoder in FAAC
([FreewareAdvancedAudio/faac](https://github.com/FreewareAdvancedAudio/faac)),
a git submodule in `third_party/faac`, unchanged: clone with `--recursive`, or
run `git submodule update --init`. FAAD2 2.12 is itself now a shim over it.
`src/faad3_neaac.c` gives `src/aac.c` the part of FAAD2's interface it uses
(`src/neaacdec.h`); aac.library's ambaacfpu.library (the 68040/68060 decoder
in Ambiance) uses the same two files and the same FAAC commit, so the card
and the 680x0 decode AAC with the same code.

Output is stereo S16BE at the source's rate (mono is doubled, 5.1 is
downmixed by libfaad3), unless the client asks for another format on the ring
(protocol 3, below).

## Two modes

- **Service mode** (no arguments): the protocol in
  [`include/ambaudio.h`](include/ambaudio.h).
  - The app announces a control block and a 256 KiB PCM ring with `HELLO`.
  - The client writes a path and sends `OPEN`. The app reads the file itself through AAR's file calls, which the client serves.
  - Then it fills the ring. The client polls a progress word, so no message per chunk.
  - `SEEK`, `CLOSE`, `STATS` and `QUIT` do what they say. `OPENED` and `SEEKED` give the count where the new PCM starts, so counts never go backwards.
  - **The audio-group route** (protocol 2): with `AMB_OPEN_AUDIO`, the app plays the track through AAR's audio group instead, on the route the client gave its claim. On the ZZ9000 the default route is the ZZ9000AX, so the PCM never crosses the bus.
    - It is taken only when the runtime grants the track's own rate: 22050, 44100 or 48000 Hz. Firmware master from `573ef07` grants all three; older AAR firmware grants 22050 Hz only. Otherwise the track uses the ring, and `OPENED` says which route and why.
    - The progress word then counts bytes *played*, so the client's position arithmetic is unchanged.
    - About 0.2 s is kept queued. `PAUSE` and `VOLUME` act on this route only; the client does its own on the ring.
    - A tap in the control block holds the newest 512 frames and their peaks, for the client's meters.
    - **The history** (protocol 4) holds the last 16,384 frames sent, with their positions and the position playing now (`AMB_HIST_R`). The tap is up to 0.2 s ahead of what is heard. From the history a client takes the frames playing now, so a spectrum, a scope or a visual plug-in is in time with the sound. Only those frames cross the bus: 512 stereo frames 25 times a second is about 50 KB/s, against 176 KB/s for the sound itself. The frames are before `VOLUME`, as a client's own pictures are.
  - **The ring's format** (protocol 3): with `AMB_OPEN_FORMAT`, `OPEN` asks for the ring at the track's rate divided by 1, 2 or 4, mono or stereo, 8- or 16-bit. This is for a client playing through Paula: the ARM does the work, and the 68k only copies samples.
    - **Halving** uses a 127-tap half-band filter (`src/half.c`). It is flat to 0.45 of the new rate (within 0.0003 dB) and at least 88 dB down from 0.55 of it, so nothing folds back. 48 kHz becomes 24 kHz, 44.1 becomes 22.05; 4 halves twice.
    - Frame *k* of the ring is frame *k × divisor* of the track, so positions are the same arithmetic at the divided rate. The filter's tail is flushed at the end.
    - **Mono** is (left + right) / 2. **8-bit** is the 16-bit sample shifted right by 8, as Ambiance makes Paula's 8 bits.
    - On the audio-group route the format is ignored: the track plays at its own rate.
  - **Push mode** (protocol 5): with `AMB_OPEN_PUSH`, the client supplies the file's bytes itself, for a track it fetches over the network (a Plex or Jellyfin server's file, by HTTP). The bytes come through a 256 KiB input ring in the control block, with free-running counts as the PCM ring's.
    - When the app needs bytes from elsewhere (an MP4 with its index at the end, a seek, going back), it sends `NEED` with a new segment number and the offset. The client fetches from there (an HTTP Range request) and answers `PUSH_AT` with the count where that offset's byte will be. Bytes ahead of where they are going (up to 192 KiB) are waited for, not asked for again.
    - `PUSH_END` says where a segment's bytes end (the end of the file, or a failed fetch, with its status).
    - While the app waits for bytes it still answers `PAUSE`, `VOLUME` and `STATS`. An `OPEN`, `SEEK`, `CLOSE` or `QUIT` ends the wait (the interrupted `OPENED` or `SEEKED` says `AMB_E_ABORT`) and is then carried out.
    - The file's size comes with `OPEN` (an MP4 needs it; ADTS plays without).
- **Command line**: `ambaudio IN [OUT] [--wav]` decodes a whole file and prints how fast. Without OUT it only times the decoding, so on the card, with `aar-run`, it is a benchmark.

## Building

Needs a checkout of BlitterStudio/aar (`AAR_SDK`, API 0.6) and its PIC newlib
(`AAR_SYSROOT_A32`). AAR's Docker image has both (Arm GNU Toolchain 15.3.rel2,
newlib 4.6). CI builds that image from AAR's `docker/Dockerfile` at the commit
the ZZ9000 firmware pins, builds the app in it, and keeps `ambaudio.elf` and
`ambaudio-fast.elf` as artifacts; it also runs the PC tests and builds the 68k
client. Locally, with Docker:

```sh
git clone https://github.com/BlitterStudio/aar.git && git -C aar checkout 85472976566d
docker build -f aar/docker/Dockerfile -t aar-sdk aar
docker run --rm -v "$PWD:/src" -w /src aar-sdk make
```

Without Docker, on Ubuntu 24.04 (GCC 13.2, newlib 4.4: the same results in the
tests, but not the SDK's toolchain):

```sh
sudo apt-get install gcc-arm-none-eabi newlib-source
AAR_SYSROOT_A32=/opt/aar-sysroot-a32 sh tools/build-sysroot.sh   # newlib 4.4, PIC
make AAR_SDK=~/aar              # build/a32/ambaudio.elf, checked by aar-check
make FAST=1 BUILD=build/a32fast # the same with -ffast-math (not bit-exact)
make client AAR_SDK=~/aar       # build/m68k/AmbAudioTest (m68k-amigaos-gcc)
```

The firmware's `master` pins AAR at `8547297`, the same API as `b09fa5e` used
here. Firmware 2.9.1 (the last release) has no AAR.

## Tests (on the PC)

```sh
sudo apt-get install cmake libsdl2-dev ffmpeg faad python3 python3-numpy
make test AAR_SDK=~/aar
```

`tests/run.sh` makes AAC files from a synthetic signal (FFmpeg), then checks four things:
- **The decoding:** each file is decoded and compared with the stock `faad` decoder (FAAD2), for stereo, mono, 5.1, ADTS, and moov at the start or at the end: the same frames as FAAD2 gave in this app, and within 1 step without PNS. The first frame gives no samples, as with FAAD2; for ADTS the `faad` program gives that frame, so there the output is 1024 frames behind it. With PNS the noise is each decoder's own (at least 40 dB from FAAD2's), and so is the 5.1 downmix's level (libfaad3 scales it so it cannot clip).
- **The service protocol**, with a simulated client in the same process (`tests/host/svc_test.c`):
  - uneven reads;
  - a seek after 3 s, the ring never overrun, counts never backwards;
  - the PCM before the seek equal to the straight decode, and after it equal from the sample the seek reports, to the end;
  - then CLOSE and QUIT.
- **The audio-group route**, through the host runner's null output (`--audio-null --audio-dump`):
  - what the output played equals the straight decode, byte for byte, for 44.1 and 48 kHz, 5.1 and mono;
  - while paused the played count stands still; at `VOLUME 0` the tap's peaks are 0; a seek and the END count line up;
  - a 32 kHz track falls back to the ring, with the rate as the reason;
  - the history: as the track plays, the 512 frames before `R` equal the track's 512 frames before the played count (60–130 checks a track), `R` keeps step with that count, and `R` never goes backwards (also across the seek).
- **The ring's format** (protocol 3):
  - `tests/host/half_test.c` checks the filter on its own. It gives exactly ceil(L/2) frames (ceil(ceil(L/2)/2) at 4), the same output whatever the input's pieces, an impulse at frame 2k centred on frame k, and unity gain at 0 Hz. Tones in the passband keep their level, with the error 94–98 dB down. Tones that would fold back are 88–121 dB down.
  - `svc_test ... format DIV FMT` reads the ring at /2 and /4, mono and 8-bit, to the end and across a seek. `tests/fmtcheck.py` compares the result with numpy's own filtering of the straight decode, using the taps read from `half.c`: within one step, about 99.8% exact. The seek's frames are found from the frame the seek reached, and run to the end.
  - A divisor of 3 is refused.
- **Push mode** (protocol 5): `svc_test ... push` plays the file as a server's bytes, the simulated client a network that gives uneven pieces and answers `NEED` from the offset asked. Moov at the end (`tests/moovend.py` makes such a file: some FFmpeg builds put it first anyway) is asked for from the end and then from the data again; a seek forward, a seek back, ADTS (whose seek counts frames from the start, so asks for offset 0) and 5.1 all equal the straight decode, as in the service test. `pushslow` gives few bytes, seldom: the app waits for them over a thousand times, and the seek comes during a wait and ends it. ADTS plays without a size; a cut file ends cleanly.
- **Broken and foreign files** fail with a status, not a crash.

The A32 code was also run under `qemu-arm` (`tests/qemu`, a stand-in for the AAR
file calls). It is bit-exact with the PC without `-ffast-math`. With it, 688 of
1.77 million samples are off by 1 (about -96 dB: inaudible).

What `-ffast-math` changes in the A32 code (GCC 13.2, `-O2`): NEON vector
arithmetic appears in only three functions, all HE-AAC (`sbr_qmf_analysis_32`,
`sbr_qmf_synthesis_32`, `ps_decode`), plus some reordered arithmetic and four
fewer divides elsewhere. The AAC-LC path is essentially unchanged, so little
gain is expected there; the card's timings of both builds will tell.

Notes:
- **AAC streams with PNS** (noise substitution) differ after a seek from a straight decode, because PNS fills bands from a random generator. That is expected; the seek tests use files without PNS.
- **A seek starts a new decoder.** (FAAD2's `NeAACDecPostSeekReset` gave one frame of the sample before the one reported.)
- **The `-ffast-math` notes above are from the FAAD2 build** (0.5 and before); the card showed no gain (21.85 against 21.87 times real time), and the exact build is the one shipped.

## On the card

Copy `ambaudio.elf` and `AmbAudioTest` to the Amiga, then:

```
Stack 32768
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a                       ; speed: PCM thrown away
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a TO=RAM:song.raw       ; S16BE stereo to a file
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a PLAY                  ; through AHI
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a PLAY SEEK=60000 AFTER=5000
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a CARD                  ; on the ZZ9000AX, no 68k round trip; reads the history as pictures would
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a CARD VOLUME=50 PAUSEAT=5000 SEEK=60000 AFTER=10000
AmbAudioTest APP=ambaudio.elf FILE=Music:song.m4a PLAY DIV=2 MONO BITS=8 ; Paula's format, made on the ARM
aar-run ambaudio.elf Music:song.m4a                                     ; decode speed only
```

AmbAudioTest prints:
- the time from OPEN to the first PCM;
- the 68k's read rate from the ring (KB/s);
- the app's own ARM decode time, as a multiple of real time (with DIV, the halving's time is included).

## Not done yet

- **Gapless playback:** the encoder delay (iTunSMPB or edit lists) is not trimmed.
- **ADTS has no index:** a seek counts frames from the start.
- **No HE-AAC test file:** FFmpeg's encoder makes only AAC-LC.
- **ALAC, Opus and tracker modules.**

## Licence

The sources in `src/`, `include/`, `client/`, `tests/` and `tools/` are MIT.
libfaad3 (`third_party/faac`) is LGPL-2.1-or-later, (c) Nils Schimmelmann and
the FAAC authors (its `COPYING`). `ambaudio.elf` as a whole is distributed
under the GPL-3.0-or-later (`LICENSE.GPL-3`), as before. The 68k side (Ambiance, AmbAudioTest)
only talks to the app through AAR and links none of it.
