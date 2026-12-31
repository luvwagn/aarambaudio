/*
 * ambaudio: one track being decoded, whatever its codec.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMB_TRACK_H
#define AMB_TRACK_H

#include <stdint.h>

#include "io.h"
#include "mp4.h"

typedef struct amb_track {
    uint32_t codec;        /* AMB_CODEC_* */
    uint32_t rate;         /* Hz of the PCM given out */
    uint32_t channels;     /* the source's channels (PCM is always stereo) */
    uint32_t duration_ms;  /* 0 unknown */
    uint32_t bitrate;      /* bit/s, 0 unknown */
    uint32_t pos_ms;       /* time of the next frame decode() gives */

    /* private */
    amb_io     io;
    int        is_mp4;
    mp4_track  mp4;
    uint32_t   next;       /* MP4: next sample; ADTS: frames given */
    int64_t    data_start; /* ADTS: offset of the first frame */
    void      *aac;        /* NeAACDecHandle */
    uint8_t   *frame;      /* one coded frame */
    uint32_t   frame_max;
    int16_t   *pcm;        /* stereo, host order */
    uint32_t   pcm_max;    /* frames */
    uint32_t   pending;    /* frames decoded at open, not yet given */
    uint32_t   base_ms;    /* time of the first frame given since open or seek */
    uint64_t   out_frames; /* frames given since then */
} amb_track;

/* 0, AMB_E_* or AAR_E_*. */
int  track_open(amb_track *t, const char *path);
/* Push mode (protocol 5): the bytes from the client through push (size 0
 * unknown). The same codes, and AMB_E_ABORT when a message ended a wait. */
int  track_open_push(amb_track *t, amb_push *push, int64_t size);
/* The next block of stereo frames (host byte order) in *pcm, *frames of them.
 * 0 ok (frames may be 0 for a frame the decoder holds back), 1 end of track,
 * or a negative error. *pcm is valid until the next call. */
int  track_decode(amb_track *t, const int16_t **pcm, uint32_t *frames);
int  track_seek(amb_track *t, uint32_t ms, uint32_t *reached_ms);
void track_close(amb_track *t);

#endif
