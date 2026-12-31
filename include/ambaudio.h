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

#define AMB_PROTO_VERSION 5u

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
 *
 * The ring's format (version 3)
 * -----------------------------
 * With AMB_OPEN_FORMAT in OPEN's flags, OPEN's word 4 asks for the ring's
 * rate as a divisor of the track's, and word 5 for its sample format:
 *   - divisor 1, 2 or 4 (0 counts as 1). 2 halves the rate (48 kHz to 24,
 *     44.1 to 22.05) through a half-band filter on the ARM: flat to 0.45 of
 *     the new rate, at least 88 dB down from 0.55 of it, so nothing folds
 *     back. 4 halves it twice. Frame k of the ring is frame k * divisor of the
 *     track, so positions are the same arithmetic at the divided rate;
 *   - AMB_FMT_MONO: one channel, (left + right) / 2;
 *   - AMB_FMT_S8: signed 8-bit samples, the 16-bit ones shifted right by 8
 *     (as Ambiance makes Paula's 8 bits).
 * A frame is then AMB_FMT_FRAME_BYTES(word 5) bytes: 4 as before, 2 for mono
 * or for 8-bit stereo, 1 for 8-bit mono. The ring size is a multiple of each.
 * OPENED's word 2 is then the ring's rate, and word 3 holds the track's own
 * channels (bits 0-7) and rate (bits 8-31). Without AMB_OPEN_FORMAT nothing
 * changes from version 2. Any other divisor or format bit is AAR_E_INVAL.
 * The format applies to the ring only: a track taking the audio route
 * (AMB_OPEN_AUDIO granted) plays at its own rate, 16-bit stereo, as before,
 * and OPENED's word 2 is that rate.
 *
 * The history (version 4): what is playing now, on the audio route
 * ---------------------------------------------------------------
 * The tap (version 2) holds what was last *sent* to the output, which is heard
 * up to AMB_AUDIO_AHEAD_MS later. For pictures in time with the sound (a
 * spectrum, a scope, a visual plug-in) the app also keeps a history (offset
 * 4*G, app-written): the last AMB_HIST_FRAMES frames it sent, S16BE stereo,
 * before VOLUME (as a client's pictures of its own playback are), each at
 * frame position p in hist[p % AMB_HIST_FRAMES]. Positions count frames sent
 * on the audio route since the app started, across tracks, seeks and rates;
 * they never go backwards.
 *   AMB_HIST_SIZE   AMB_HIST_FRAMES (a power of two)
 *   AMB_HIST_W      the position after the newest frame in the history
 *   AMB_HIST_R      the position of the frame the output plays now (<= W)
 *   AMB_HIST_RATE   the rate of the frames at R
 * To take the n frames playing now: read W and R, copy positions [R - n, R)
 * (each must be >= W - AMB_HIST_FRAMES), then read W again: if
 * W' - AMB_HIST_FRAMES > R - n, frames were overwritten while copying; take
 * them again. R is updated whenever the write count is, so they agree.
 *
 * Push mode (version 5): the file's bytes from the client
 * --------------------------------------------------------
 * For a file the app cannot open itself (a server's track fetched over
 * HTTP by the client), OPEN with AMB_OPEN_PUSH: the request area is not
 * used (word 1 is 0); word 6 is the input write count at which the file's
 * first byte will be, word 7 the file's size in bytes (0 unknown: then only
 * ADTS opens). The client then writes the file's bytes into the input ring
 * (ctl offset AMB_CTL_IN_RING(G), AMB_IN_BYTES), with free-running counts
 * as the PCM ring's: the client's write count at AMB_CTL_IN_W(G), the
 * app's read count at AMB_CTL_IN_R(G). The client never lets write - read
 * exceed AMB_IN_BYTES, taking as the read count the later of the app's and
 * the count it last gave a segment's start at (OPEN's word 6, PUSH_AT's
 * word 3): until the app has taken that message its read count is still
 * the old segment's, whose bytes it will not read.
 *
 * The bytes are a segment: the byte at count c is the file's byte at
 * offset + (c - start). When the app needs bytes from another offset (an
 * MP4 whose index is at the end, a seek, or going back), it sends
 * AMB_A_NEED with a new segment number and the offset. The client stops
 * what it was fetching, fetches from that offset (an HTTP Range request),
 * and answers AMB_C_PUSH_AT with the segment number, the offset and the
 * write count at which that offset's byte will be; the app drops whatever
 * came before that count. When a segment's bytes end (the end of the file,
 * or a failed fetch), the client sends AMB_C_PUSH_END with the segment
 * number, the write count after its last byte and a status (0, or an
 * AAR_E_* code).
 *
 * While it waits for bytes the app still answers PAUSE, VOLUME and STATS;
 * an OPEN, SEEK, CLOSE or QUIT that comes meanwhile ends the wait (an
 * OPENED or SEEKED for the interrupted one says AMB_E_ABORT) and is then
 * carried out. Without AMB_OPEN_PUSH nothing changes from version 4; the
 * input ring and its counts are unused.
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
#define AMB_CTL_HIST(g)    (4u * (g))    /* offset of the history (version 4) */
#define AMB_HIST_FRAMES    16384u        /* 0.34 s at 48 kHz: the queue and 2.7 frames of 4096 */
#define AMB_HIST_SIZE      0u            /* history: words at these offsets, big-endian */
#define AMB_HIST_W         4u
#define AMB_HIST_R         8u
#define AMB_HIST_RATE      12u
#define AMB_HIST_PCM       16u           /* then AMB_HIST_FRAMES S16BE stereo frames */
#define AMB_HIST_BYTES     (AMB_HIST_PCM + AMB_HIST_FRAMES * AMB_FRAME_BYTES)
/* push mode (version 5): after the history, each on its own granule */
#define AMB_CTL_IN(g)      (4u * (g) + ((AMB_HIST_BYTES + (g) - 1u) / (g)) * (g))
#define AMB_CTL_IN_W(g)    AMB_CTL_IN(g)               /* input write count (client) */
#define AMB_CTL_IN_R(g)    (AMB_CTL_IN(g) + (g))       /* input read count (app) */
#define AMB_CTL_IN_RING(g) (AMB_CTL_IN(g) + 2u * (g))  /* the input ring */
#define AMB_IN_BYTES       (256u * 1024u)
#define AMB_CTL_BYTES(g)   (AMB_CTL_IN_RING(g) + AMB_IN_BYTES)  /* the ctl block (version 5) */

/* Message words: 8 big-endian uint32. Word 0 is the type. */
#define AMB_W_TYPE 0

/* Client to app */
#define AMB_C_OPEN   0x01u /* w1 path bytes (without NUL), w2 start ms, w3 flags (AMB_OPEN_*),
                              w4 divisor, w5 format (AMB_FMT_*): with AMB_OPEN_FORMAT */
#define AMB_C_SEEK   0x02u /* w1 ms */
#define AMB_C_CLOSE  0x03u /* end the track; answered with AMB_A_CLOSED */
#define AMB_C_QUIT   0x04u /* the app exits */
#define AMB_C_STATS  0x05u /* answered with AMB_A_STATS */
#define AMB_C_PAUSE  0x06u /* w1 1 pause, 0 resume (audio route; the ring route ignores it) */
#define AMB_C_VOLUME 0x07u /* w1 0..65536, 65536 unity (audio route; the ring route ignores it) */
#define AMB_C_PUSH_AT  0x08u /* w1 segment, w2 offset, w3 input count of that offset's byte (version 5) */
#define AMB_C_PUSH_END 0x09u /* w1 segment, w2 input count after its last byte, w3 status (version 5) */

#define AMB_OPEN_AUDIO  0x1u /* OPEN flag: play through AAR's audio group when it grants the rate */
#define AMB_OPEN_FORMAT 0x2u /* OPEN flag: words 4 and 5 set the ring's rate and format (version 3) */
#define AMB_OPEN_PUSH   0x4u /* OPEN flag: the client pushes the file's bytes; w6 input count
                                of its first byte, w7 its size (0 unknown) (version 5) */

/* The ring's format (OPEN word 5, version 3) */
#define AMB_FMT_MONO 0x1u   /* one channel: (left + right) / 2 */
#define AMB_FMT_S8   0x2u   /* signed 8-bit samples */
#define AMB_FMT_FRAME_BYTES(f) ((((f) & AMB_FMT_MONO) ? 1u : 2u) * (((f) & AMB_FMT_S8) ? 1u : 2u))

/* App to client */
#define AMB_A_HELLO  0x41u /* w1 proto, w2 ctl token, w3 ctl bytes, w4 granule G,
                              w5 ring token, w6 ring bytes, w7 codecs (AMB_CODEC bits) */
#define AMB_A_OPENED 0x42u /* w1 status, w2 rate Hz (the ring's with AMB_OPEN_FORMAT),
                              w3 source channels (with AMB_OPEN_FORMAT: | source rate << 8),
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
#define AMB_A_NEED   0x48u /* w1 segment (one more than the last), w2 offset (version 5) */

/* OPENED word 6 */
#define AMB_ROUTE_RING  0u  /* the PCM ring, read by the client */
#define AMB_ROUTE_AUDIO 1u  /* AAR's audio group */
#define AMB_OPENED_CODEC(w6)  ((w6) & 0xffu)
#define AMB_OPENED_ROUTE(w6)  (((w6) >> 8) & 0xffu)
/* Why AMB_OPEN_AUDIO was not taken: 0 taken or not asked, else -(AAR_E_* or
 * AMB_E_*) & 0xff; AMB_E_RATE when the granted rate was not the track's. */
#define AMB_OPENED_AUDIO_WHY(w6) (((w6) >> 16) & 0xffu)
/* OPENED word 3 when AMB_OPEN_FORMAT was asked */
#define AMB_OPENED_SRC_CHANNELS(w3) ((w3) & 0xffu)
#define AMB_OPENED_SRC_RATE(w3)     ((w3) >> 8)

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
#define AMB_E_ABORT    -105 /* push mode: a message ended the wait for bytes (version 5) */

#endif /* AMBAUDIO_H */
