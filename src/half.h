/*
 * ambaudio: halving the rate (protocol version 3, the ring route).
 *
 * A 127-tap half-band FIR (Kaiser window, beta 9): flat to 0.225 of the input
 * rate (within 0.0003 dB), at least 88 dB down from 0.275, so 44.1 kHz comes
 * out at 22.05 kHz with everything to about 10 kHz kept and nothing above
 * 12 kHz folded back. Two in a row quarter the rate. Output frame k is input
 * frame 2k (the filter is centred), so positions need no arithmetic but the
 * division; the end is flushed, giving ceil(frames / 2) frames in all.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMB_HALF_H
#define AMB_HALF_H

#include <stdint.h>

#define HALF_REACH  63u    /* input frames each side of the centre */
#define HALF_PIECE  4096u  /* frames a stage takes at a time */
#define CONV_MAX_IN 8192u  /* frames conv_push takes in one call */

typedef struct half_stage {
    float    x[2][2u * HALF_REACH + 2u + HALF_PIECE];
    uint32_t n;            /* frames held in x */
    uint32_t next;         /* index in x of the next output's centre */
} half_stage;

typedef struct amb_conv {
    uint32_t   div;        /* 1, 2 or 4 */
    half_stage st[2];
    float      a[2u * (CONV_MAX_IN / 2u + HALF_REACH + 2u)];  /* stage 1's output */
    float      b[2u * (CONV_MAX_IN / 4u + HALF_REACH + 2u)];  /* stage 2's output */
    float      f[2u * HALF_PIECE];                            /* a piece of input */
    int16_t    out[2u * (CONV_MAX_IN / 2u + HALF_REACH + 2u)];
} amb_conv;

/* Starts a track (or a seek): nothing held. div 1, 2 or 4. */
void     conv_reset(amb_conv *c, uint32_t div);
/* Takes `frames` (at most CONV_MAX_IN) of interleaved S16 stereo; gives the
 * frames made, interleaved S16 stereo at the divided rate, in *out. */
uint32_t conv_push(amb_conv *c, const int16_t *in, uint32_t frames, const int16_t **out);
/* At the end of the track: the frames still in the filter. */
uint32_t conv_flush(amb_conv *c, const int16_t **out);

#endif
