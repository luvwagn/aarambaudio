/*
 * ambaudio: halving the rate. See half.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include "half.h"

#include <string.h>

/* The odd taps on one side of the centre, nearest first (the even ones of a
 * half-band filter are zero, the centre is 0.5). Made by tools/halfband.py;
 * they sum to 0.25, so the gain at 0 Hz is exactly 1. */
static const float tap[32] = {
    3.1797088166e-01f, -1.0508735903e-01f, 6.1981192271e-02f, -4.3146206824e-02f,
    3.2421201096e-02f, -2.5403073363e-02f, 2.0401556986e-02f, -1.6630083472e-02f,
    1.3673630275e-02f, -1.1292637660e-02f, 9.3389676831e-03f, -7.7157229227e-03f,
    6.3563783626e-03f, -5.2132244623e-03f, 4.2506359174e-03f, -3.4409936058e-03f,
    2.7621383573e-03f, -2.1957456376e-03f, 1.7262723721e-03f, -1.3402683878e-03f,
    1.0259243751e-03f, -7.7277468729e-04f, 5.7150142258e-04f, -4.1380388826e-04f,
    2.9230901200e-04f, -2.0050596759e-04f, 1.3269362313e-04f, -8.3933228521e-05f,
    5.0001534160e-05f, -2.7341582802e-05f, 1.3009930953e-05f, -4.6201612173e-06f,
};

static void stage_reset(half_stage *h)
{
    memset(h->x, 0, sizeof h->x);
    h->n = HALF_REACH;      /* zeros before the first frame */
    h->next = HALF_REACH;   /* the first output is centred on the first frame */
}

/* Takes at most HALF_PIECE interleaved stereo frames (NULL: silence, for the
 * flush) and writes the outputs it can make to out. Returns how many. */
static uint32_t stage_piece(half_stage *h, const float *in, uint32_t frames, float *out)
{
    uint32_t i, made = 0, keep;
    float *x0 = h->x[0], *x1 = h->x[1];

    for (i = 0; i < frames; i++) {
        x0[h->n + i] = in ? in[2u * i] : 0.0f;
        x1[h->n + i] = in ? in[2u * i + 1u] : 0.0f;
    }
    h->n += frames;
    while (h->next + HALF_REACH < h->n) {
        const float *p0 = x0 + h->next, *p1 = x1 + h->next;
        float l = 0.5f * p0[0], r = 0.5f * p1[0];
        uint32_t k;
        for (k = 0; k < 32u; k++) {
            uint32_t d = 2u * k + 1u;
            l += tap[k] * (p0[-(int32_t)d] + p0[d]);
            r += tap[k] * (p1[-(int32_t)d] + p1[d]);
        }
        out[2u * made] = l;
        out[2u * made + 1u] = r;
        made++;
        h->next += 2u;
    }
    /* keep what the next outputs reach back to */
    keep = h->next - HALF_REACH;
    if (keep) {
        memmove(x0, x0 + keep, (h->n - keep) * sizeof *x0);
        memmove(x1, x1 + keep, (h->n - keep) * sizeof *x1);
        h->n -= keep;
        h->next -= keep;
    }
    return made;
}

static uint32_t stage_push(half_stage *h, const float *in, uint32_t frames, float *out)
{
    uint32_t made = 0;

    while (frames) {
        uint32_t n = frames > HALF_PIECE ? HALF_PIECE : frames;
        made += stage_piece(h, in, n, out + 2u * made);
        if (in)
            in += 2u * n;
        frames -= n;
    }
    return made;
}

void conv_reset(amb_conv *c, uint32_t div)
{
    c->div = div;
    stage_reset(&c->st[0]);
    stage_reset(&c->st[1]);
}

static void to_s16(const float *f, uint32_t frames, int16_t *dst)
{
    uint32_t i;

    for (i = 0; i < 2u * frames; i++) {
        float v = f[i];
        int32_t s = (int32_t)(v >= 0.0f ? v + 0.5f : v - 0.5f);
        dst[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
}

/* Runs the stages on stage 1's input (floats; NULL: the flush's silence) and
 * appends the result to c->out at frame `at`. Returns the frames made. */
static uint32_t run(amb_conv *c, const float *in, uint32_t frames, uint32_t at)
{
    uint32_t n = stage_push(&c->st[0], in, frames, c->a);
    const float *f = c->a;

    if (c->div == 4u) {
        n = stage_push(&c->st[1], c->a, n, c->b);
        f = c->b;
    }
    to_s16(f, n, c->out + 2u * at);
    return n;
}

uint32_t conv_push(amb_conv *c, const int16_t *in, uint32_t frames, const int16_t **out)
{
    uint32_t made = 0;

    if (frames > CONV_MAX_IN)
        frames = CONV_MAX_IN;
    while (frames) {
        uint32_t n = frames > HALF_PIECE ? HALF_PIECE : frames, i;
        for (i = 0; i < 2u * n; i++)
            c->f[i] = (float)in[i];
        made += run(c, c->f, n, made);
        in += 2u * n;
        frames -= n;
    }
    *out = c->out;
    return made;
}

/* Exactly HALF_REACH frames of silence end each stage: the last output is
 * centred on the last frame, and none past it. */
uint32_t conv_flush(amb_conv *c, const int16_t **out)
{
    uint32_t n = stage_push(&c->st[0], 0, HALF_REACH, c->a);
    const float *f = c->a;

    if (c->div == 4u) {
        uint32_t k = stage_push(&c->st[1], c->a, n, c->b);
        k += stage_push(&c->st[1], 0, HALF_REACH, c->b + 2u * k);
        n = k;
        f = c->b;
    }
    to_s16(f, n, c->out);
    *out = c->out;
    return n;
}
