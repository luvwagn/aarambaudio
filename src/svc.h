/*
 * ambaudio: the service side of the protocol in ambaudio.h.
 *
 * Messages go through a small table so a test can run a simulated client in
 * the same process; the app uses aar_msg_send and aar_msg_poll.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMB_SVC_H
#define AMB_SVC_H

#include <stdint.h>

#include "aar/app.h"
#include "track.h"
#include "half.h"

typedef struct svc_ops {
    int (*send)(const uint32_t w[8]);  /* AAR_OK or AAR_E_BUSY */
    int (*poll)(uint32_t w[8]);        /* 1 got one, 0 none, <0 error */
    /* Push mode: wait up to us for a message or the client's bytes (a test
     * runs its client here). Nonzero: the app is to stop. */
    int (*wait)(uint32_t us);
} svc_ops;

#define SVC_OUTBOX 8
#define SVC_RING_BYTES (256u * 1024u)  /* about 1.5 s at 44.1 kHz */

typedef struct svc {
    const svc_ops *ops;
    aar_shared ctl, ring;
    uint32_t   granule;
    uint32_t   w;            /* write count (host order) */
    amb_track *track;        /* NULL when none */
    int        ended;        /* END sent for this track */
    const int16_t *held;     /* decoded frames not yet in the ring */
    uint32_t   held_frames, held_done;
    /* the audio-group route (protocol version 2) */
    int        aud_open;     /* aar_audio_open succeeded: the stream exists */
    aar_audio  aud;
    int        aud_track;    /* this track plays on it */
    uint32_t   aud_wf0;      /* write_frame where this track's PCM starts */
    uint32_t   aud_start;    /* the write count at that point */
    int        paused;
    uint32_t   volume;       /* 0..65536 */
    uint32_t   tap_seq;
    uint32_t   hist_off;     /* history position = hist_off + the audio ring's frame */
    uint32_t   hist_w;       /* the history's W (version 4) */
    /* the ring's format (protocol version 3) */
    uint32_t   div;          /* 1, 2 or 4 */
    uint32_t   fmt;          /* AMB_FMT_* */
    amb_conv  *conv;         /* allocated at the first divisor above 1 */
    int        flushed;      /* the converter's tail is out; END follows */
    int        end_rc;       /* the track's end, held while the tail plays */
    /* statistics */
    uint32_t   frames_decoded;
    uint64_t   decode_us;
    uint64_t   audio_frames;
    /* push mode (protocol version 5) */
    amb_push   push;
    uint32_t   stash[8];     /* a message that ended a wait for bytes, still to do */
    int        stashed;
    uint32_t   push_waits;   /* statistics: waits for bytes, and those a message ended */
    uint32_t   push_aborts;
    /* messages the queue refused */
    uint32_t   outbox[SVC_OUTBOX][8];
    int        nout;
} svc;

/* Allocates the shared blocks and sends HELLO. 0 or AAR_E_*. */
int  svc_init(svc *s, const svc_ops *ops);
/* One step: messages, then at most one decoded frame into the ring (or the
 * audio group's ring).
 * Returns 1 after QUIT, else 0. *idle_us is how long the caller may wait for
 * a message before the next step (0: call again at once). */
int  svc_step(svc *s, uint32_t *idle_us);
void svc_free(svc *s);

/* Helpers the client side (and the test) use too. */
uint32_t amb_be32(uint32_t v);

#endif
