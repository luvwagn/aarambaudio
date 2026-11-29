# AAR and the ZZ9000: what other projects need to know

*Notes from building ambaudio, 29 November 2026. Check the sources at the end
before relying on anything here: both projects change daily.*

## What AAR is

- [AAR](https://github.com/BlitterStudio/aar) (BlitterStudio, MIT) runs native ARM programs ("apps") from AmigaOS. **API 0.6**, pre-1.0, and 0.6 apps don't run on 0.5 runtimes. Pin the minor you build against.
- **An app** is one position-independent ELF that reaches the runtime only through a function table (`aar/app.h`). It has one thread. Its groups are display, input, audio, GL (a GL 1.1 subset), and services (decompression, SHA-256, JPEG/PNG/WebP and MP3/FLAC/Vorbis decode sessions).
- **The Amiga side** opens `aar.library` (MIT). `aar_serve` (MIT, in `client/serve`) is a ready loop for the app's file, console, display, input and AHI requests. It has a step API, so it fits into a program's own event loop.
- **The ZZ9000** is the reference platform: the A32 profile (Cortex-A9, VFPv3, NEON). **All apps share core 1** with some of the firmware's own work.

## Firmware and drivers

- **Firmware 2.9.1, the last release, has no AAR.** `zz9000-firmware` master implements AAR 0.6 and pins its AAR commit in `sdk/AAR_REF`.
  - From `573ef07` (PR #347) the audio group grants 22.05, 44.1 and 48 kHz.
- **The drivers package** installs `aar.library` in `LIBS:` and `aar-run` in `C:`. It pins the firmware SDK it ships in `sdk/SDK_REF`.
- **Dev builds:** every push uploads Actions artifacts, and downloading them needs a GitHub sign-in.
  - Firmware: per-variant ZIPs with `BOOT.bin`, plus `ZZ9K/*.ZZM` modules, kept 14 days.
  - Drivers: an installer `.lha`.
  - Both projects ask for firmware, bitstream, SDK and drivers **from the same release**. Between releases, ask BlitterStudio which pair to use.
- **Installing firmware from AmigaOS:** `ZZFwUpdate <unpacked release drawer>` sends the modules first and `BOOT.bin` last.
  - Older firmware takes `BOOT.bin` only: power-cycle, then run it again for the modules.
  - It keeps `BOOT.bak`; `ZZFwUpdate RESTORE` brings it back if the new firmware boots but misbehaves.
  - **Power-cycle afterwards:** a warm reboot keeps the old firmware running.

## How the transport behaves (design for it)

- **About 20 ms per request:** the ZZ9000 library notices an app's requests and messages at the vertical blank. Chatty designs suffer; pipelines don't.
  - Move data through **shared buffers**: the app allocates them, and the 68k maps them by token, uncached.
  - Use **progress words** (a count the app advances and the client polls) rather than a message per chunk.
  - Batch file reads: ambaudio reads 64 KiB at a time.
- **Messages** are 32 bytes. Pick a byte order: ambaudio uses big-endian words, so the 68k reads them natively.
- **Lifecycle:**
  - the library renews a lease at the vertical blank;
  - the watchdog needs a table call every 5 s;
  - a fault ends only that app.
  - Call `AARClose` before launching a game or demo.
- **Bus costs measured on an A3000 (Zorro III):** about 2.7 MB/s writing to the card, about 5 MB/s reading from it. Keep what crosses the bus small.

## Audio

- **Routes:** the client chooses one per claim with `AAR_TAG_AUDIO_ROUTE`.
  - **PLATFORM, the default:** on the ZZ9000 it plays on the **ZZ9000AX**, and the PCM never crosses the bus. These requests never reach the client.
  - **AHI:** the client library feeds `ahi.device`, which resamples. For machines without an AX.
- **Rates:** ask for the source's rate and **read the granted rate from `aar_audio`**. Firmware before `573ef07` grants 22050 Hz only.
  - The AX fabric runs at 48 kHz.
  - 22.05 and 44.1 kHz streams use one of two shared converter slots and can get `AAR_E_BUSY`.
- **The ring** is free-running S16LE stereo. There are no pause or volume calls: stop filling, or scale the samples. Keep the queue short (about 0.2 s) if pause and seek must feel quick.
- **The card already decodes some formats** without AAR:
  - MP3, FLAC and Vorbis (SDK streams, `mpega.library`);
  - JPEG, PNG and WebP (datatype and image API);
  - MPEG-1/2 PS and TS, VP8 and VP9 video to the overlay or a shared buffer;
  - **AC-3 only inside video sessions**: no audio-only AC-3;
  - TLS through the accelerated AmiSSL.
- **Firmware plans (BlitterStudio, 29 Nov):** only AAC has a reserved firmware module slot, not implemented yet. ALAC and WMA are not planned. An AAR decoder stays portable: if a codec moves into the firmware, only the glue changes.

## Building apps

- **The reference toolchain** is AAR's Docker image: Arm GNU Toolchain 15.3.rel2 and a PIC newlib.
  - It is published only from tagged or manual runs, and AAR has no tags yet, so build it from `docker/Dockerfile` at the firmware's `AAR_REF`.
  - That needs Docker Hub, deb.debian.org, gitlab.arm.com and sourceware.org.
  - This repository's CI does it on GitHub (about 23 minutes, then cached).
- **Without those hosts:** Ubuntu's `gcc-arm-none-eabi` with a PIC newlib built from `newlib-source` works for tests (`tools/build-sysroot.sh`). It isn't the SDK's toolchain.
- **The SDK builds with `-Wall -Wextra -Werror -std=c11 -ffp-contract=off`.** Third-party code may need `-w` on its own objects.
- **`char` is unsigned on ARM:** check C libraries that return `char` -1.
- **Make the objects depend on the Makefile,** or a changed flag leaves stale objects.
- **`-ffast-math`** at `-O2` brought NEON to only a few FAAD2 functions; measure before relying on it.

## Testing

- **Amiberry does not emulate AAR**, even upstream (as of 29 Nov). Timings come from real hardware only.
- **AAR's SDL host runner** runs apps natively on a PC: files under `--root`, `--headless`, and `--audio-null --audio-dump FILE`, which records what the "card" played.
  - The null output drains the whole queue whenever the app yields or waits. Good for byte-exact tests, not for timing.
- **QEMU:** building the same code for `arm-linux-gnueabihf` with a small shim for the AAR file calls checks the ARM code under `qemu-arm`. Floating-point output then matches the PC exactly without `-ffast-math`.

## Licences

- AAR's headers, `aar.library` and `aar_serve` are MIT.
- The ZZ9000 MiniGL module is `PolyForm-Noncommercial-1.0.0 OR GPL-3.0-or-later`, and belongs to the platform, not to apps.
- `zz9k.library` and `mpega.library` are GPL-3.0-or-later, with an exception for programs that open them and use the MIT client headers (`zz9000-firmware/LICENSING.md`).
- An app is a separate ELF loaded at run time. ambaudio is GPL-3.0-or-later because of FAAD2, and its client is MIT.

## Sources

- AAR: [README](https://github.com/BlitterStudio/aar), [spec/aar.md](https://github.com/BlitterStudio/aar/blob/main/spec/aar.md), [docs/aar-api.md](https://github.com/BlitterStudio/aar/blob/main/docs/aar-api.md), [docs/aar-serve-api.md](https://github.com/BlitterStudio/aar/blob/main/docs/aar-serve-api.md), [issue #72](https://github.com/BlitterStudio/aar/issues/72) (audio rates).
- ZZ9000 firmware: [README](https://github.com/BlitterStudio/zz9000-firmware), [docs/app-runtime.md](https://github.com/BlitterStudio/zz9000-firmware/blob/master/docs/app-runtime.md), [LICENSING.md](https://github.com/BlitterStudio/zz9000-firmware/blob/master/LICENSING.md).
- ZZ9000 drivers: [README](https://github.com/BlitterStudio/zz9000-drivers), [docs/cli-tools.md](https://github.com/BlitterStudio/zz9000-drivers/blob/master/docs/cli-tools.md) (ZZFwUpdate), [installer/README.md](https://github.com/BlitterStudio/zz9000-drivers/blob/master/installer/README.md).
- This repository: [include/ambaudio.h](../include/ambaudio.h) (a worked example of a shared-buffer protocol), [client/ambaudiotest.c](../client/ambaudiotest.c) (`aar_serve` in a custom loop).
