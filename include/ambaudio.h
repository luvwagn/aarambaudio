/*
 * ambaudio: the protocol between Ambiance (the 68k client) and ambaudio.elf,
 * an AAR app that decodes sound the ZZ9000's firmware does not.
 *
 * Shared by both sides. Everything here is plain data: no pointers, fixed
 * widths, big-endian on the wire so the 68k reads it natively.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMBAUDIO_H
#define AMBAUDIO_H

#include <stdint.h>

#define AMB_PROTO_VERSION 2u

/*
 * Overview
 * --------
 * The app starts with no arguments (service mode), allocates two shared
 * blocks and announces them with AMB_A_HELLO:
 *
 *   ctl:  three areas, each starting on its own shared granule (granule G is
 *         in the HELLO message, at least 64 bytes):
 *           offset 0     write count (app writes; the progress word, AAR 4.3)
 *           offset G     read count  (client writes)
 *           offset 2*G   request area, AMB_REQ_BYTES (client writes: a path)
 *   ring: PCM, a power of two bytes. Interleaved stereo, signed 16-bit,
 *         big-endian (S16BE): 4 bytes a frame, left first.
 *
 * Counts are free-running uint32 byte counts, big-endian, each stored with
 * one aligned 32-bit access. The byte for count c is ring[c % ring_bytes].
 * The app never lets write - read exceed ring_bytes.
 *
 * Client loop:
 *   - AARSharedAcquire(write word), read it once: w.
 *   - AARSharedAcquire(ring range [read, w)), copy it out, then store the new
 *     read count (and AARSharedPublish it).
 * The app does not need a message per chunk; it polls the read count.
 *
 * Tracks
 * ------
 * AMB_C_OPEN starts a track: the client writes the NUL-terminated AmigaDOS
 * path into the request area (AARSharedPublish it), then sends OPEN. The app
 * opens the file itself with aar_file_open, which the client's serving loop
 * answers. A new OPEN (or SEEK) ends what was playing.
 *
 * Every OPENED and SEEKED carries `start`: the write count at which the new
 * PCM begins. The client stops consuming when it sends OPEN or SEEK, and on
 * the answer sets its read count to `start` (dropping what was queued before
 * it). Counts therefore never go backwards.
 *
 * At the end of a track the app sends AMB_A_END with the final write count;
 * the client plays up to it.
 *
 * The audio-group route (version 2)
 * ---------------------------------
 * With AMB_OPEN_AUDIO in OPEN's flags, the app plays the track through AAR's
 * audio group, on the route the client gave its claim (AAR_TAG_AUDIO_ROUTE):
 * the platform's own output (on the ZZ9000, the ZZ9000AX: the PCM never
 * crosses the bus) or AHI through aar.library. It does so only when the
 * runtime grants the track's own rate (22050, 44100 or 48000 Hz); otherwise
 * the track uses the ring as above. OPENED says which (AMB_OPENED_ROUTE).
 *
 * On the audio route:
 *   - the write count counts bytes (4 a frame) the output has *played*, from
 *     the same `start`, so the client's position arithmetic is unchanged; it
 *     reaches END's final count when the last frame has played. The read count
 *     is not used.
 *   - the app keeps at most AMB_AUDIO_AHEAD_MS (and half the audio ring) queued,
 *     about 0.2 s, so PAUSE, VOLUME and SEEK are heard within that time.
 *   - the tap area (offset 3*G, AMB_TAP_BYTES, app-written) holds the newest
 *     AMB_TAP_FRAMES frames sent to the output and their peaks, for the
 *     client's meters and spectrum: a sequence word that changes with every
 *     update, the peaks, the frame count, then S16BE stereo frames. Read the
 *     sequence before and after copying; equal and even means consistent.
 */

/* Shared layout */
#define AMB_CTL_WRITE(g)   0u            /* offset of the write count */
#define AMB_CTL_READ(g)    (g)           /* offset of the read count */
#define AMB_CTL_REQ(g)     (2u * (g))    /* offset of the request area */
#define AMB_CTL_TAP(g)     (3u * (g))    /* offset of the tap area (version 2) */
#define AMB_REQ_BYTES      512u          /* path, NUL-terminated, at most 511 */
#define AMB_FRAME_BYTES    4u            /* S16BE stereo */
#define AMB_TAP_FRAMES     512u
#define AMB_TAP_SEQ        0u            /* tap: odd while the app writes it */
#define AMB_TAP_PEAKS      4u            /* tap: left peak << 16 | right peak, 0..32767 */
#define AMB_TAP_COUNT      8u            /* tap: frames that follow (<= AMB_TAP_FRAMES) */
#define AMB_TAP_PCM        16u           /* tap: S16BE stereo frames */
#define AMB_TAP_BYTES      (AMB_TAP_PCM + AMB_TAP_FRAMES * AMB_FRAME_BYTES)
#define AMB_AUDIO_AHEAD_MS 200u          /* audio route: queued at most (and half the ring) */

/* Message words: 8 big-endian uint32. Word 0 is the type. */
#define AMB_W_TYPE 0

/* Client to app */
#define AMB_C_OPEN   0x01u /* w1 path bytes (without NUL), w2 start ms, w3 flags (AMB_OPEN_*) */
#define AMB_C_SEEK   0x02u /* w1 ms */
#define AMB_C_CLOSE  0x03u /* end the track; answered with AMB_A_CLOSED */
#define AMB_C_QUIT   0x04u /* the app exits */
#define AMB_C_STATS  0x05u /* answered with AMB_A_STATS */
#define AMB_C_PAUSE  0x06u /* w1 1 pause, 0 resume (audio route; the ring route ignores it) */
#define AMB_C_VOLUME 0x07u /* w1 0..65536, 65536 unity (audio route; the ring route ignores it) */

#define AMB_OPEN_AUDIO 0x1u /* OPEN flag: play through AAR's audio group when it grants the rate */

/* App to client */
#define AMB_A_HELLO  0x41u /* w1 proto, w2 ctl token, w3 ctl bytes, w4 granule G,
                              w5 ring token, w6 ring bytes, w7 codecs (AMB_CODEC bits) */
#define AMB_A_OPENED 0x42u /* w1 status, w2 rate Hz, w3 source channels,
                              w4 duration ms (0 unknown), w5 bit rate (bit/s, 0 unknown),
                              w6 codec | route << 8 | (-audio status & 0xff) << 16
                              (AMB_OPENED_*), w7 start count */
#define AMB_A_SEEKED 0x43u /* w1 status, w2 position ms reached, w7 start count */
#define AMB_A_END    0x44u /* w1 status (0 end of file, else an error), w2 final count */
#define AMB_A_CLOSED 0x45u /* w7 the write count after the track */
#define AMB_A_STATS  0x46u /* w1 frames decoded, w2 decode ms, w3 audio ms decoded,
                              w4 ring bytes filled, w5 heap KiB,
                              w6 audio-route underruns */
#define AMB_A_LOG    0x47u /* w1..w7: up to 28 bytes of text (debugging) */

/* OPENED word 6 */
#define AMB_ROUTE_RING  0u  /* the PCM ring, read by the client */
#define AMB_ROUTE_AUDIO 1u  /* AAR's audio group */
#define AMB_OPENED_CODEC(w6)  ((w6) & 0xffu)
#define AMB_OPENED_ROUTE(w6)  (((w6) >> 8) & 0xffu)
/* Why AMB_OPEN_AUDIO was not taken: 0 taken or not asked, else -(AAR_E_* or
 * AMB_E_*) & 0xff; AMB_E_RATE when the granted rate was not the track's. */
#define AMB_OPENED_AUDIO_WHY(w6) (((w6) >> 16) & 0xffu)

/* Codec ids and HELLO's codec bits (1 << id) */
#define AMB_CODEC_NONE 0u
#define AMB_CODEC_AAC  1u   /* AAC-LC, HE-AAC (v1, v2) in MP4/M4A or ADTS */

/* Status (OPENED, SEEKED, END): 0 is success. Negative values are AAR_E_*
 * codes from file access; these are the app's own. */
#define AMB_OK            0
#define AMB_E_FORMAT   -100 /* not a format this app decodes */
#define AMB_E_CORRUPT  -101 /* broken file */
#define AMB_E_DECODE   -102 /* the decoder gave up */
#define AMB_E_STATE    -103 /* no track */
#define AMB_E_RATE     -104 /* the audio group did not grant the track's rate */

#endif /* AMBAUDIO_H */
