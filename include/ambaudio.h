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

#define AMB_PROTO_VERSION 1u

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
 */

/* Shared layout */
#define AMB_CTL_WRITE(g)   0u            /* offset of the write count */
#define AMB_CTL_READ(g)    (g)           /* offset of the read count */
#define AMB_CTL_REQ(g)     (2u * (g))    /* offset of the request area */
#define AMB_REQ_BYTES      512u          /* path, NUL-terminated, at most 511 */
#define AMB_FRAME_BYTES    4u            /* S16BE stereo */

/* Message words: 8 big-endian uint32. Word 0 is the type. */
#define AMB_W_TYPE 0

/* Client to app */
#define AMB_C_OPEN   0x01u /* w1 path bytes (without NUL), w2 start ms, w3 flags (0) */
#define AMB_C_SEEK   0x02u /* w1 ms */
#define AMB_C_CLOSE  0x03u /* end the track; answered with AMB_A_CLOSED */
#define AMB_C_QUIT   0x04u /* the app exits */
#define AMB_C_STATS  0x05u /* answered with AMB_A_STATS */

/* App to client */
#define AMB_A_HELLO  0x41u /* w1 proto, w2 ctl token, w3 ctl bytes, w4 granule G,
                              w5 ring token, w6 ring bytes, w7 codecs (AMB_CODEC bits) */
#define AMB_A_OPENED 0x42u /* w1 status, w2 rate Hz, w3 source channels,
                              w4 duration ms (0 unknown), w5 bit rate (bit/s, 0 unknown),
                              w6 codec (AMB_CODEC_*), w7 start count */
#define AMB_A_SEEKED 0x43u /* w1 status, w2 position ms reached, w7 start count */
#define AMB_A_END    0x44u /* w1 status (0 end of file, else an error), w2 final count */
#define AMB_A_CLOSED 0x45u /* w7 the write count after the track */
#define AMB_A_STATS  0x46u /* w1 frames decoded, w2 decode ms, w3 audio ms decoded,
                              w4 ring bytes filled, w5 heap KiB */
#define AMB_A_LOG    0x47u /* w1..w7: up to 28 bytes of text (debugging) */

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

#endif /* AMBAUDIO_H */
