/*
 * ambaudio: the rate halving (half.c) on its own.
 *
 *   - lengths: L frames give ceil(L / 2) (or ceil(ceil(L / 2) / 2) at 4), for
 *     odd and even L;
 *   - pieces: the same output however the input is cut;
 *   - timing: an impulse at frame 2k comes out centred on frame k;
 *   - gain: a constant comes out the same;
 *   - a 1 kHz tone keeps its level, with the error at least 80 dB down;
 *   - tones above the new Nyquist rate are at least 85 dB down (no folding).
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "half.h"

static amb_conv c;
static int fails;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* Runs in (stereo frames) through the converter in pieces of `piece`. */
static uint32_t run(const int16_t *in, uint32_t frames, uint32_t div, uint32_t piece, int16_t *out)
{
    uint32_t got = 0, n;
    const int16_t *o;

    conv_reset(&c, div);
    while (frames) {
        uint32_t k = frames > piece ? piece : frames;
        n = conv_push(&c, in, k, &o);
        memcpy(out + 2u * got, o, n * 4u);
        got += n;
        in += 2u * k;
        frames -= k;
    }
    n = conv_flush(&c, &o);
    memcpy(out + 2u * got, o, n * 4u);
    return got + n;
}

static void tone(int16_t *x, uint32_t frames, double hz, double rate, double amp)
{
    uint32_t i;
    for (i = 0; i < frames; i++) {
        double v = amp * sin(2.0 * M_PI * hz * i / rate);
        x[2 * i] = (int16_t)lrint(v);
        x[2 * i + 1] = (int16_t)lrint(-v);
    }
}

/* Level of a sine of `hz` in y (a least-squares fit, away from the edges),
 * and the RMS of what is left. */
static void fit(const int16_t *y, uint32_t frames, double hz, double rate, double *amp, double *rest)
{
    double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0, a, b, e = 0;
    uint32_t i, lo = 200, hi = frames - 200, n = 0;

    for (i = lo; i < hi; i++) {
        double s = sin(2.0 * M_PI * hz * i / rate), co = cos(2.0 * M_PI * hz * i / rate);
        ss += s * s; sc += s * co; cc += co * co;
        ys += y[2 * i] * s; yc += y[2 * i] * co;
    }
    a = (ys * cc - yc * sc) / (ss * cc - sc * sc);
    b = (yc * ss - ys * sc) / (ss * cc - sc * sc);
    for (i = lo; i < hi; i++) {
        double s = sin(2.0 * M_PI * hz * i / rate), co = cos(2.0 * M_PI * hz * i / rate);
        double d = y[2 * i] - a * s - b * co;
        e += d * d;
        n++;
    }
    *amp = sqrt(a * a + b * b);
    *rest = sqrt(e / n);
}

static double rms(const int16_t *y, uint32_t frames)
{
    double e = 0;
    uint32_t i, n = 0;
    for (i = 200; i + 200 < frames; i++, n++)
        e += (double)y[2 * i] * y[2 * i];
    return sqrt(e / n);
}

int main(void)
{
    static int16_t in[2 * 50000], out[2 * 50000], out2[2 * 50000];
    static const uint32_t lens[] = { 1, 2, 3, 63, 64, 127, 128, 1023, 1024, 1025, 4097, 9999, 10000 };
    uint32_t i, j, n, n2;
    double amp, rest;

    /* lengths, for both divisors, odd and even */
    for (i = 0; i < 2 * 10000; i++)
        in[i] = (int16_t)((i * 7919u) % 20001u - 10000);
    for (i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        n = run(in, lens[i], 2, 1000, out);
        CHECK(n == (lens[i] + 1) / 2, "%u frames halved gave %u", lens[i], n);
        n = run(in, lens[i], 4, 1000, out);
        CHECK(n == ((lens[i] + 1) / 2 + 1) / 2, "%u frames quartered gave %u", lens[i], n);
    }
    printf("lengths: ceil(L/2) and ceil(ceil(L/2)/2) for %u lengths\n", (unsigned)(sizeof lens / sizeof lens[0]));

    /* the same output however the input is cut */
    {
        static const uint32_t pieces[] = { 1, 7, 1024, 2048, 4096, 8192 };
        for (j = 0; j < 2; j++) {
            uint32_t div = j ? 4 : 2;
            n = run(in, 10000, div, CONV_MAX_IN, out);
            for (i = 0; i < sizeof pieces / sizeof pieces[0]; i++) {
                n2 = run(in, 10000, div, pieces[i], out2);
                CHECK(n2 == n && !memcmp(out, out2, n * 4u), "div %u, pieces of %u differ", div, pieces[i]);
            }
        }
        printf("pieces: the same output in pieces of 1 to 8192 frames\n");
    }

    /* timing: an impulse at frame 2k is centred on frame k (0.5 there) */
    memset(in, 0, sizeof in);
    in[2 * 2000] = 20000;
    in[2 * 2000 + 1] = -20000;
    n = run(in, 4000, 2, 1024, out);
    CHECK(out[2 * 1000] == 10000 && out[2 * 1000 + 1] == -10000, "impulse: %d at frame 1000", out[2 * 1000]);
    for (i = 0; i < n; i++)
        if (i != 1000 && abs(out[2 * i]) >= abs(out[2 * 1000]))
            CHECK(0, "impulse: frame %u is as high", i);
    printf("timing: an impulse at frame 2000 peaks at frame 1000 (%d)\n", out[2 * 1000]);

    /* gain at 0 Hz */
    for (i = 0; i < 2 * 8000; i++)
        in[i] = 12345;
    n = run(in, 8000, 4, 1024, out);
    for (i = 100; i + 100 < n; i++)
        if (out[2 * i] != 12345)
            break;
    CHECK(i + 100 >= n, "constant 12345 gave %d at frame %u", out[2 * i], i);
    printf("gain: a constant stays 12345 (quartered)\n");

    /* tones */
    {
        static const struct { double rate, hz; uint32_t div; int pass; } t[] = {
            { 44100, 1000, 2, 1 }, { 48000, 1000, 2, 1 }, { 44100, 9000, 2, 1 },
            { 44100, 1000, 4, 1 }, { 48000, 4800, 4, 1 },
            { 44100, 12500, 2, 0 }, { 44100, 15000, 2, 0 }, { 44100, 20000, 2, 0 }, { 48000, 13500, 2, 0 },
            { 44100, 6300, 4, 0 }, { 44100, 8000, 4, 0 }, { 44100, 15000, 4, 0 },
        };
        for (i = 0; i < sizeof t / sizeof t[0]; i++) {
            double orate = t[i].rate / t[i].div;
            tone(in, 40000, t[i].hz, t[i].rate, 16000.0);
            n = run(in, 40000, t[i].div, 2048, out);
            if (t[i].pass) {
                double snr;
                fit(out, n, t[i].hz, orate, &amp, &rest);
                snr = 20.0 * log10(amp / (rest > 0.01 ? rest : 0.01));
                printf("%5.0f Hz at %.0f / %u: level %.2f dB, error %.1f dB down\n", t[i].hz, t[i].rate,
                       t[i].div, 20.0 * log10(amp / 16000.0), snr);
                CHECK(fabs(20.0 * log10(amp / 16000.0)) < 0.01 && snr > 80.0, "%.0f Hz passband", t[i].hz);
            } else {
                double r = rms(out, n), db = 20.0 * log10((r > 0.01 ? r : 0.01) / (16000.0 / sqrt(2.0)));
                printf("%5.0f Hz at %.0f / %u: %.1f dB (would fold to %.0f Hz)\n", t[i].hz, t[i].rate,
                       t[i].div, db, fabs(t[i].hz - orate * floor(t[i].hz / orate + 0.5)));
                CHECK(db < -85.0, "%.0f Hz folds back at %.1f dB", t[i].hz, db);
            }
        }
    }

    if (fails) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
