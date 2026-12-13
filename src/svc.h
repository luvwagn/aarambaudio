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

typedef struct svc_ops {
    int (*send)(const uint32_t w[8]);  /* AAR_OK or AAR_E_BUSY */
    int (*poll)(uint32_t w[8]);        /* 1 got one, 0 none, <0 error */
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
    /* statistics */
    uint32_t   frames_decoded;
    uint64_t   decode_us;
    uint64_t   audio_frames;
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
