/*
 * ambaudio: an AAR app that decodes sound for Ambiance.
 *
 *   ambaudio                       service mode: the protocol in ambaudio.h
 *   ambaudio IN [OUT] [--wav]      decode IN to OUT (S16BE raw, or WAV) and
 *                                  print how long it took; without OUT it
 *                                  only times the decoding (a benchmark)
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aar/app.h"
#include "aar/note.h"
#include "ambaudio.h"
#include "svc.h"
#include "track.h"

/* 1 MiB stack, 8 MiB heap at start; the audio group is used when there. */
AAR_NOTE(0, 8, 0, AAR_GROUP_AUDIO)

#define AMB_VERSION "0.5"

/* ---- service mode ------------------------------------------------------------------ */

static int msg_send(const uint32_t w[8])
{
    uint32_t m[8];
    int i;

    for (i = 0; i < 8; i++)
        m[i] = amb_be32(w[i]);
    return aar_msg_send(m);
}

static int msg_poll(uint32_t w[8])
{
    uint32_t m[8];
    int i, rc = aar_msg_poll(m);

    if (rc != 1)
        return rc;
    for (i = 0; i < 8; i++)
        w[i] = amb_be32(m[i]);
    return 1;
}

static int msg_wait(uint32_t us)
{
    /* a message, or the time (the input ring is polled); stop: AAR_E_IO */
    return aar_msg_wait(us) == AAR_E_IO || aar_should_stop();
}

static const svc_ops aar_ops = { msg_send, msg_poll, msg_wait };

static int serve(void)
{
    static svc s;
    uint32_t idle = 0;
    int rc;

    rc = svc_init(&s, &aar_ops);
    if (rc) {
        printf("ambaudio: shared buffers refused (%d)\n", rc);
        return 20;
    }
    while (!aar_should_stop()) {
        if (svc_step(&s, &idle))
            break;
        if (idle)
            aar_msg_wait(idle);
        else
            aar_yield();
    }
    svc_free(&s);
    return 0;
}

/* ---- command line: decode a file ----------------------------------------------------- */

#define OUT_BYTES (256u * 1024u)

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void wav_header(uint8_t *h, uint32_t rate, uint32_t data_bytes)
{
    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);
    put_le32(h + 20, 1 | (2u << 16));      /* PCM, 2 channels */
    put_le32(h + 24, rate);
    put_le32(h + 28, rate * 4);
    put_le32(h + 32, 4 | (16u << 16));     /* block 4, 16 bits */
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}

static int flush_out(int fd, uint8_t *buf, uint32_t *n)
{
    uint32_t done = 0;
    int rc;

    if (fd < 0 || !*n)
        return 0;
    rc = aar_file_write(fd, buf, *n, &done);
    if (rc != AAR_OK || done != *n)
        return rc ? rc : AAR_E_IO;
    *n = 0;
    return 0;
}

static int decode_file(const char *in, const char *out, int wav)
{
    static amb_track t;
    static uint8_t obuf[OUT_BYTES];
    uint32_t on = 0, frames, i, blocks = 0, data = 0;
    uint64_t t0, t_open, dec_us = 0, total = 0;
    const int16_t *pcm;
    int fd = -1, rc;
    uint8_t h[44];

    t0 = aar_time_us();
    rc = track_open(&t, in);
    t_open = aar_time_us() - t0;
    if (rc) {
        printf("ambaudio: %s: cannot decode (%d)\n", in, rc);
        return 20;
    }
    printf("ambaudio %s (Code from FAAD2 is copyright (c) Nero AG, www.nero.com)\n%s\n  AAC, %lu Hz, %lu ch, %lu ms, %lu bit/s; opened in %lu ms (%lu reads)\n",
           AMB_VERSION, in, (unsigned long)t.rate, (unsigned long)t.channels,
           (unsigned long)t.duration_ms, (unsigned long)t.bitrate,
           (unsigned long)(t_open / 1000u), (unsigned long)t.io.reqs);
    if (out) {
        fd = aar_file_open(out, AAR_FILE_WRITE | AAR_FILE_CREATE | AAR_FILE_TRUNCATE);
        if (fd < 0) {
            printf("ambaudio: %s: cannot write (%d)\n", out, fd);
            track_close(&t);
            return 20;
        }
        if (wav) {
            wav_header(h, t.rate, 0);
            memcpy(obuf, h, 44);
            on = 44;
        }
    }
    for (;;) {
        uint64_t a = aar_time_us();
        rc = track_decode(&t, &pcm, &frames);
        dec_us += aar_time_us() - a;
        if (rc)
            break;
        blocks++;
        total += frames;
        if (fd >= 0) {
            for (i = 0; i < 2 * frames; i++) {
                uint16_t v = (uint16_t)pcm[i];
                if (on + 2 > OUT_BYTES && (rc = flush_out(fd, obuf, &on)) != 0)
                    break;
                if (wav) {
                    obuf[on++] = (uint8_t)v;
                    obuf[on++] = (uint8_t)(v >> 8);
                } else {
                    obuf[on++] = (uint8_t)(v >> 8);
                    obuf[on++] = (uint8_t)v;
                }
            }
            data += frames * 4u;
        }
        if ((blocks & 63) == 0)
            aar_yield();
        if (aar_should_stop()) {
            rc = AAR_E_IO;
            break;
        }
    }
    if (fd >= 0) {
        flush_out(fd, obuf, &on);
        if (wav) {
            int64_t pos;
            wav_header(h, t.rate, data);
            if (aar_file_seek(fd, 0, AAR_SEEK_SET, &pos) == AAR_OK)
                aar_file_write(fd, h, 44, &i);
        }
        aar_file_close(fd);
    }
    {
        uint32_t audio_ms = t.rate ? (uint32_t)(total * 1000u / t.rate) : 0;
        uint32_t ms = (uint32_t)(dec_us / 1000u);
        printf("  %lu blocks, %lu ms of sound decoded in %lu ms: %lu.%02lux real time%s\n",
               (unsigned long)blocks, (unsigned long)audio_ms, (unsigned long)ms,
               (unsigned long)(ms ? audio_ms / ms : 0),
               (unsigned long)(ms ? (audio_ms * 100u / ms) % 100u : 0),
               rc > 0 ? "" : " (stopped by an error)");
        printf("  %lu file reads in all\n", (unsigned long)t.io.reqs);
    }
    track_close(&t);
    return rc > 0 ? 0 : 10;
}

int aar_main(int argc, char **argv)
{
    const char *in = 0, *out = 0;
    int wav = 0, i;

    if (argc < 2)
        return serve();
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--wav"))
            wav = 1;
        else if (!in)
            in = argv[i];
        else if (!out)
            out = argv[i];
    }
    if (!in) {
        printf("usage: ambaudio [IN [OUT] [--wav]]\n");
        return 5;
    }
    return decode_file(in, out, wav);
}
