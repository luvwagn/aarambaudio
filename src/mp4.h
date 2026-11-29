/*
 * ambaudio: the parts of an MP4 / M4A file a sound decoder needs.
 *
 * Finds the first sound track, its decoder configuration (esds for AAC) and
 * its sample table (where each coded frame is, how big, how long).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMB_MP4_H
#define AMB_MP4_H

#include <stdint.h>

#include "io.h"

#define MP4_MAX_MOOV (16u * 1024u * 1024u)

typedef struct mp4_track {
    uint32_t  fourcc;        /* sample entry: 'mp4a', 'alac' ... */
    uint32_t  object_type;   /* esds objectTypeIndication (0x40: MPEG-4 audio) */
    uint32_t  timescale;     /* mdhd */
    uint64_t  duration;      /* mdhd, in timescale units */
    uint32_t  channels;      /* sample entry */
    uint32_t  rate;          /* sample entry, Hz */
    uint32_t  avg_bitrate;   /* esds, bit/s (0 unknown) */
    uint8_t   config[256];   /* AudioSpecificConfig (esds DecSpecificInfo) */
    uint32_t  config_len;
    uint32_t  n;             /* samples (coded frames) */
    uint32_t *size;          /* n */
    uint64_t *off;           /* n */
    uint32_t  nstts;
    uint32_t *stts;          /* nstts pairs: count, delta */
} mp4_track;

/* 0, AMB_E_FORMAT (not MP4, or no sound track), AMB_E_CORRUPT, AAR_E_*. */
int  mp4_open(amb_io *io, mp4_track *t);
void mp4_free(mp4_track *t);
/* The sample that holds time `ms`, and that sample's start time in ms. */
uint32_t mp4_sample_at(const mp4_track *t, uint32_t ms, uint32_t *start_ms);

#endif
