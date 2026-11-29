/*
 * ambaudio: the service side of the protocol in ambaudio.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include "svc.h"

#include <stdlib.h>
#include <string.h>

#include "ambaudio.h"

uint32_t amb_be32(uint32_t v)
{
    static const union { uint32_t u; uint8_t b[4]; } probe = { 1u };
    return probe.b[0] ? aar_bswap32(v) : v;
}

static volatile uint32_t *ctl_word(svc *s, uint32_t off)
{
    return (volatile uint32_t *)((uint8_t *)s->ctl.ptr + off);
}

static void send(svc *s, uint32_t type, uint32_t w1, uint32_t w2, uint32_t w3, uint32_t w4,
                 uint32_t w5, uint32_t w6, uint32_t w7)
{
    uint32_t m[8];

    m[0] = type; m[1] = w1; m[2] = w2; m[3] = w3;
    m[4] = w4; m[5] = w5; m[6] = w6; m[7] = w7;
    if (s->nout == 0 && s->ops->send(m) == AAR_OK)
        return;
    if (s->nout < SVC_OUTBOX)
        memcpy(s->outbox[s->nout++], m, sizeof m);
}

static void flush_outbox(svc *s)
{
    while (s->nout) {
        if (s->ops->send(s->outbox[0]) != AAR_OK)
            return;
        s->nout--;
        memmove(s->outbox[0], s->outbox[1], (size_t)s->nout * sizeof s->outbox[0]);
    }
}

static uint32_t read_count(svc *s)
{
    volatile uint32_t *r = ctl_word(s, AMB_CTL_READ(s->granule));

    aar_acquire((const void *)r, 4);
    return amb_be32(__atomic_load_n(r, __ATOMIC_ACQUIRE));
}

static void publish_count(svc *s)
{
    volatile uint32_t *w = ctl_word(s, AMB_CTL_WRITE(s->granule));

    __atomic_store_n(w, amb_be32(s->w), __ATOMIC_RELEASE);
    aar_publish((const void *)w, 4);
}

int svc_init(svc *s, const svc_ops *ops)
{
    aar_info info;
    int rc;

    memset(s, 0, sizeof *s);
    s->ops = ops;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    aar_get_info(&info);
    s->granule = info.shared_granule ? info.shared_granule : 4096u;
    if (s->granule < 64)
        s->granule = 64;
    rc = aar_shared_alloc(2u * s->granule + (AMB_REQ_BYTES > s->granule ? AMB_REQ_BYTES : s->granule),
                          s->granule, 0, &s->ctl);
    if (rc != AAR_OK)
        return rc;
    rc = aar_shared_alloc(SVC_RING_BYTES, s->granule, 0, &s->ring);
    if (rc != AAR_OK) {
        aar_shared_free(s->ctl.ptr);
        return rc;
    }
    memset(s->ctl.ptr, 0, (size_t)s->ctl.bytes);
    memset(s->ring.ptr, 0, SVC_RING_BYTES);
    aar_publish(s->ctl.ptr, s->ctl.bytes);
    aar_publish(s->ring.ptr, SVC_RING_BYTES);
    send(s, AMB_A_HELLO, AMB_PROTO_VERSION, s->ctl.haddr, (uint32_t)s->ctl.bytes, s->granule,
         s->ring.haddr, SVC_RING_BYTES, 1u << AMB_CODEC_AAC);
    return 0;
}

static void end_track(svc *s)
{
    if (s->track) {
        track_close(s->track);
        free(s->track);
        s->track = 0;
    }
    s->held = 0;
    s->held_frames = s->held_done = 0;
    s->ended = 0;
}

static void do_open(svc *s, const uint32_t *m)
{
    char path[AMB_REQ_BYTES];
    uint32_t len = m[1], reached = 0;
    const uint8_t *req = (const uint8_t *)s->ctl.ptr + AMB_CTL_REQ(s->granule);
    int rc;

    end_track(s);
    if (len >= AMB_REQ_BYTES) {
        send(s, AMB_A_OPENED, (uint32_t)AAR_E_INVAL, 0, 0, 0, 0, 0, s->w);
        return;
    }
    aar_acquire(req, AMB_REQ_BYTES);
    memcpy(path, req, len);
    path[len] = 0;
    s->track = (amb_track *)malloc(sizeof *s->track);
    if (!s->track) {
        send(s, AMB_A_OPENED, (uint32_t)AAR_E_NOMEM, 0, 0, 0, 0, 0, s->w);
        return;
    }
    rc = track_open(s->track, path);
    if (rc) {
        free(s->track);
        s->track = 0;
        send(s, AMB_A_OPENED, (uint32_t)rc, 0, 0, 0, 0, 0, s->w);
        return;
    }
    if (m[2])
        track_seek(s->track, m[2], &reached);
    send(s, AMB_A_OPENED, 0, s->track->rate, s->track->channels, s->track->duration_ms,
         s->track->bitrate, s->track->codec, s->w);
}

static void do_seek(svc *s, const uint32_t *m)
{
    uint32_t reached = 0;
    int rc;

    if (!s->track) {
        send(s, AMB_A_SEEKED, (uint32_t)AMB_E_STATE, 0, 0, 0, 0, 0, s->w);
        return;
    }
    s->held = 0;
    s->held_frames = s->held_done = 0;
    s->ended = 0;
    rc = track_seek(s->track, m[1], &reached);
    send(s, AMB_A_SEEKED, (uint32_t)rc, reached, 0, 0, 0, 0, s->w);
}

static int do_message(svc *s, const uint32_t *m)
{
    switch (m[0]) {
    case AMB_C_OPEN:
        do_open(s, m);
        break;
    case AMB_C_SEEK:
        do_seek(s, m);
        break;
    case AMB_C_CLOSE:
        end_track(s);
        send(s, AMB_A_CLOSED, 0, 0, 0, 0, 0, 0, s->w);
        break;
    case AMB_C_QUIT:
        end_track(s);
        return 1;
    case AMB_C_STATS: {
        aar_heap_info hi;
        memset(&hi, 0, sizeof hi);
        aar_get_heap_info(&hi);
        send(s, AMB_A_STATS, s->frames_decoded, (uint32_t)(s->decode_us / 1000u),
             s->track && s->track->rate ? (uint32_t)(s->audio_frames * 1000u / s->track->rate) : 0,
             s->w - read_count(s), (uint32_t)(hi.committed >> 10), 0, 0);
        break;
    }
    default:
        break;
    }
    return 0;
}

/* Copies held frames into the ring, as S16BE, as far as the client has room. */
static void fill_ring(svc *s)
{
    uint32_t used = s->w - read_count(s);
    uint32_t room = used >= SVC_RING_BYTES ? 0 : SVC_RING_BYTES - used;
    uint32_t frames = room / AMB_FRAME_BYTES, left = s->held_frames - s->held_done;
    uint32_t i, n, pos, first, bytes;
    uint8_t *ring = (uint8_t *)s->ring.ptr;
    const int16_t *src;

    if (frames > left)
        frames = left;
    if (!frames)
        return;
    src = s->held + 2u * s->held_done;
    pos = s->w & (SVC_RING_BYTES - 1);
    n = frames * 2u;
    for (i = 0; i < n; i++) {
        uint16_t v = (uint16_t)src[i];
        uint32_t at = (pos + 2u * i) & (SVC_RING_BYTES - 1);
        ring[at] = (uint8_t)(v >> 8);
        ring[at + 1] = (uint8_t)v;
    }
    bytes = frames * AMB_FRAME_BYTES;
    first = SVC_RING_BYTES - pos;
    if (first > bytes)
        first = bytes;
    aar_publish(ring + pos, first);
    if (bytes > first)
        aar_publish(ring, bytes - first);
    s->w += bytes;
    s->held_done += frames;
    publish_count(s);
}

int svc_step(svc *s, uint32_t *idle_us)
{
    uint32_t m[8];
    int got, n = 0;

    flush_outbox(s);
    while (n++ < 8 && (got = s->ops->poll(m)) == 1)
        if (do_message(s, m))
            return 1;

    *idle_us = 100000u; /* nothing playing: wait for a message */
    if (!s->track || s->ended)
        return 0;

    if (s->held_done < s->held_frames) {
        fill_ring(s);
        if (s->held_done < s->held_frames) {
            *idle_us = 5000u; /* the ring is full: the client is behind */
            return 0;
        }
    }

    {
        const int16_t *pcm = 0;
        uint32_t frames = 0;
        uint64_t t0 = aar_time_us();
        int rc = track_decode(s->track, &pcm, &frames);
        s->decode_us += aar_time_us() - t0;
        if (rc) {
            send(s, AMB_A_END, rc > 0 ? 0 : (uint32_t)rc, s->w, 0, 0, 0, 0, 0);
            s->ended = 1;
            return 0;
        }
        s->frames_decoded++;
        s->audio_frames += frames;
        s->held = pcm;
        s->held_frames = frames;
        s->held_done = 0;
        fill_ring(s);
    }
    *idle_us = 0;
    return 0;
}

void svc_free(svc *s)
{
    end_track(s);
    if (s->ring.ptr)
        aar_shared_free(s->ring.ptr);
    if (s->ctl.ptr)
        aar_shared_free(s->ctl.ptr);
    s->ring.ptr = s->ctl.ptr = 0;
}
