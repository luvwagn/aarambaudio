/*
 * ambaudio: the service side of the protocol in ambaudio.h.
 *
 * Two routes for a track's PCM:
 *   - the ring: S16BE into a shared ring the client reads (version 1);
 *   - the audio group: S16LE into aar_audio's ring, played by the platform's
 *     output or AHI, on the route the client gave its claim (version 2).
 * The write count means "bytes the client has to play from" on the first and
 * "bytes played" on the second, so the client's position arithmetic is the
 * same for both.
 *
 * The ring's format (version 3): the rate halved or quartered (half.c), mono,
 * 8-bit; a frame is then AMB_FMT_FRAME_BYTES(fmt) bytes.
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

/* ---- push mode (version 5) ---------------------------------------------------------- */

static void push_need(void *ctx, uint32_t seg, int64_t off)
{
    svc *s = (svc *)ctx;

    send(s, AMB_A_NEED, seg, (uint32_t)off, 0, 0, 0, 0, 0);
}

/* PUSH_AT and PUSH_END: for the segment asked for, else stale. */
static void push_msg(svc *s, const uint32_t *m)
{
    amb_push *p = &s->push;

    if (m[1] != p->seg)
        return;
    if (m[0] == AMB_C_PUSH_AT && p->waiting) {
        p->seg_off = (int64_t)m[2];
        p->seg_cnt = m[3];
        p->r = m[3];        /* what came before is the old segment's */
        __atomic_store_n(p->in_r, amb_be32(p->r), __ATOMIC_RELEASE);
        aar_publish((const void *)p->in_r, 4);
        p->waiting = 0;
        p->ended = 0;
    } else if (m[0] == AMB_C_PUSH_END && !p->waiting) {
        p->ended = 1;
        p->end_cnt = m[2];
        p->end_rc = (int)m[3];
    }
}

static int do_message(svc *s, const uint32_t *m);
static void audio_position(svc *s);

/* The io's wait for bytes: answers what can be answered meanwhile; a
 * message that changes the track ends the wait (kept for svc_step). */
static int push_wait(void *ctx)
{
    svc *s = (svc *)ctx;
    uint32_t m[8];

    if (s->stashed)
        return AMB_E_ABORT;
    s->push_waits++;
    flush_outbox(s);
    if (s->aud_track)
        audio_position(s);
    while (s->ops->poll(m) == 1) {
        switch (m[0]) {
        case AMB_C_PUSH_AT:
        case AMB_C_PUSH_END:
            push_msg(s, m);
            return 0;           /* look again */
        case AMB_C_PAUSE:
        case AMB_C_VOLUME:
        case AMB_C_STATS:
            do_message(s, m);
            break;
        default:
            memcpy(s->stash, m, sizeof s->stash);
            s->stashed = 1;
            s->push_aborts++;
            return AMB_E_ABORT;
        }
    }
    if (s->ops->wait && s->ops->wait(2000u)) {
        /* the app is to stop: as a QUIT */
        memset(s->stash, 0, sizeof s->stash);
        s->stash[0] = AMB_C_QUIT;
        s->stashed = 1;
        return AMB_E_ABORT;
    }
    return 0;
}

int svc_init(svc *s, const svc_ops *ops)
{
    aar_info info;
    uint32_t tap;
    int rc;

    memset(s, 0, sizeof *s);
    s->ops = ops;
    s->volume = 65536u;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    aar_get_info(&info);
    s->granule = info.shared_granule ? info.shared_granule : 4096u;
    if (s->granule < 64)
        s->granule = 64;
    /* write count, read count, request area, tap, history: each at its own
     * multiple of the granule G (AMB_CTL_*), so G is at least the request
     * area and the tap (the ZZ9000's 4 KiB already is) */
    while (s->granule < AMB_TAP_BYTES || s->granule < AMB_REQ_BYTES)
        s->granule *= 2u;   /* still a multiple of the runtime's granule */
    tap = AMB_CTL_BYTES(s->granule);   /* with push mode's input ring (version 5) */
    rc = aar_shared_alloc(tap, s->granule, 0, &s->ctl);
    if (rc != AAR_OK)
        return rc;
    rc = aar_shared_alloc(SVC_RING_BYTES, s->granule, 0, &s->ring);
    if (rc != AAR_OK) {
        aar_shared_free(s->ctl.ptr);
        return rc;
    }
    memset(s->ctl.ptr, 0, (size_t)s->ctl.bytes);
    memset(s->ring.ptr, 0, SVC_RING_BYTES);
    *(volatile uint32_t *)((uint8_t *)s->ctl.ptr + AMB_CTL_HIST(s->granule) + AMB_HIST_SIZE) =
        amb_be32(AMB_HIST_FRAMES);
    aar_publish(s->ctl.ptr, s->ctl.bytes);
    aar_publish(s->ring.ptr, SVC_RING_BYTES);
    s->push.ring = (volatile uint8_t *)s->ctl.ptr + AMB_CTL_IN_RING(s->granule);
    s->push.in_w = ctl_word(s, AMB_CTL_IN_W(s->granule));
    s->push.in_r = ctl_word(s, AMB_CTL_IN_R(s->granule));
    s->push.wait = push_wait;
    s->push.need = push_need;
    s->push.ctx = s;
    send(s, AMB_A_HELLO, AMB_PROTO_VERSION, s->ctl.haddr, (uint32_t)s->ctl.bytes, s->granule,
         s->ring.haddr, SVC_RING_BYTES, 1u << AMB_CODEC_AAC);
    return 0;
}

/* ---- the audio-group route ------------------------------------------------------------ */

static void audio_close(svc *s)
{
    if (s->aud_open)
        aar_audio_close();
    s->aud_open = 0;
    s->aud_track = 0;
}

static uint32_t audio_read_frame(svc *s)
{
    return __atomic_load_n(s->aud.read_frame, __ATOMIC_ACQUIRE);
}

static uint32_t audio_write_frame(svc *s)
{
    return __atomic_load_n(s->aud.write_frame, __ATOMIC_RELAXED); /* ours */
}

/* ---- the history (version 4) ---- */

static uint8_t *hist_area(svc *s)
{
    return (uint8_t *)s->ctl.ptr + AMB_CTL_HIST(s->granule);
}

static void hist_word(svc *s, uint32_t off, uint32_t v)
{
    volatile uint32_t *p = (volatile uint32_t *)(hist_area(s) + off);

    __atomic_store_n(p, amb_be32(v), __ATOMIC_RELEASE);
    aar_publish((const void *)p, 4);
}

/* Keeps frames sent to the output (before VOLUME) with their positions. */
static void hist_put(svc *s, const int16_t *src, uint32_t n)
{
    uint8_t *pcm = hist_area(s) + AMB_HIST_PCM;
    uint32_t i, first = s->hist_w & (AMB_HIST_FRAMES - 1u), k;

    if (n > AMB_HIST_FRAMES) {
        src += 2u * (n - AMB_HIST_FRAMES);
        s->hist_w += n - AMB_HIST_FRAMES;
        first = s->hist_w & (AMB_HIST_FRAMES - 1u);
        n = AMB_HIST_FRAMES;
    }
    for (i = 0; i < n; i++) {
        uint8_t *f = pcm + ((first + i) & (AMB_HIST_FRAMES - 1u)) * AMB_FRAME_BYTES;
        uint16_t l = (uint16_t)src[2u * i], r = (uint16_t)src[2u * i + 1u];
        f[0] = (uint8_t)(l >> 8);
        f[1] = (uint8_t)l;
        f[2] = (uint8_t)(r >> 8);
        f[3] = (uint8_t)r;
    }
    k = AMB_HIST_FRAMES - first;
    if (k > n)
        k = n;
    aar_publish(pcm + first * AMB_FRAME_BYTES, k * AMB_FRAME_BYTES);
    if (n > k)
        aar_publish(pcm, (n - k) * AMB_FRAME_BYTES);
    s->hist_w += n;
    hist_word(s, AMB_HIST_W, s->hist_w);
}

/* The write count follows what the output has played of this track. */
static void audio_position(svc *s)
{
    uint32_t played = audio_read_frame(s) - s->aud_wf0;
    uint32_t written = audio_write_frame(s) - s->aud_wf0;
    uint32_t w;

    if (played > 0x80000000u) /* still playing what came before */
        played = 0;
    if (played > written)
        played = written;
    w = s->aud_start + played * AMB_FRAME_BYTES;
    /* what plays now, in history positions: R before the write count, so a
     * client that sees the new count sees this R or a later one */
    hist_word(s, AMB_HIST_R, s->hist_off + audio_read_frame(s));
    if (w != s->w) {
        s->w = w;
        publish_count(s);
    }
}

/* Starts this track's PCM at the current end of the audio ring. */
static void audio_mark(svc *s)
{
    audio_position(s);
    s->aud_wf0 = audio_write_frame(s);
    s->aud_start = s->w;
}

/* Opens (or keeps) the stream at the track's rate. 0, or why not. */
static int audio_take(svc *s, uint32_t rate)
{
    int rc;

    if (rate != 22050u && rate != 44100u && rate != 48000u) {
        audio_close(s);
        return AMB_E_RATE;
    }
    if (s->aud_open && s->aud.rate == rate)
        return 0;
    audio_close(s);
    memset(&s->aud, 0, sizeof s->aud);
    rc = aar_audio_open(rate, 2, &s->aud);
    if (rc != AAR_OK)
        return rc;
    s->aud_open = 1;
    if (s->aud.rate != rate || s->aud.channels != 2 || !s->aud.frames ||
        (s->aud.frames & (s->aud.frames - 1))) {
        audio_close(s);
        return AMB_E_RATE;
    }
    /* history positions go on from where the last stream's ended */
    s->hist_off = s->hist_w - audio_write_frame(s);
    hist_word(s, AMB_HIST_RATE, rate);
    hist_word(s, AMB_HIST_R, s->hist_w);
    return 0;
}

/* The newest frames sent, for the client's meters and spectrum. */
static void tap_update(svc *s, const int16_t *src, uint32_t frames)
{
    uint8_t *tap = (uint8_t *)s->ctl.ptr + AMB_CTL_TAP(s->granule);
    volatile uint32_t *seq = (volatile uint32_t *)(tap + AMB_TAP_SEQ);
    uint32_t i, n = frames > AMB_TAP_FRAMES ? AMB_TAP_FRAMES : frames;
    uint32_t pl = 0, pr = 0;
    uint8_t *pcm = tap + AMB_TAP_PCM;

    src += 2u * (frames - n);
    s->tap_seq++;
    __atomic_store_n(seq, amb_be32(s->tap_seq), __ATOMIC_RELEASE); /* odd: writing */
    aar_publish((const void *)seq, 4);
    for (i = 0; i < n; i++) {
        int32_t l = src[2 * i], r = src[2 * i + 1];
        uint32_t al = (uint32_t)(l < 0 ? -l : l), ar = (uint32_t)(r < 0 ? -r : r);
        if (al > pl) pl = al;
        if (ar > pr) pr = ar;
        pcm[4 * i] = (uint8_t)((uint16_t)l >> 8);
        pcm[4 * i + 1] = (uint8_t)l;
        pcm[4 * i + 2] = (uint8_t)((uint16_t)r >> 8);
        pcm[4 * i + 3] = (uint8_t)r;
    }
    if (pl > 32767u) pl = 32767u;
    if (pr > 32767u) pr = 32767u;
    *(volatile uint32_t *)(tap + AMB_TAP_PEAKS) = amb_be32(pl << 16 | pr);
    *(volatile uint32_t *)(tap + AMB_TAP_COUNT) = amb_be32(n);
    aar_publish(tap + AMB_TAP_PEAKS, AMB_TAP_PCM - AMB_TAP_PEAKS + n * AMB_FRAME_BYTES);
    s->tap_seq++;
    __atomic_store_n(seq, amb_be32(s->tap_seq), __ATOMIC_RELEASE); /* even: done */
    aar_publish((const void *)seq, 4);
}

/* Copies held frames into the audio ring, S16LE, keeping at most about 0.2 s
 * queued. */
static void fill_audio(svc *s)
{
    uint32_t rf = audio_read_frame(s), wf = audio_write_frame(s);
    uint32_t ahead = s->aud.rate * AMB_AUDIO_AHEAD_MS / 1000u, queued = wf - rf;
    uint32_t mask = s->aud.frames - 1, room, n, i, vol = s->volume;
    uint32_t left = s->held_frames - s->held_done;
    const int16_t *src;
    int16_t *dst = s->aud.samples;

    if (ahead > s->aud.frames / 2)
        ahead = s->aud.frames / 2;
    room = queued >= ahead ? 0 : ahead - queued;
    n = room < left ? room : left;
    if (!n)
        return;
    src = s->held + 2u * s->held_done;
    for (i = 0; i < n; i++) {
        uint32_t at = ((wf + i) & mask) * 2u;
        int32_t l = src[2 * i], r = src[2 * i + 1];
        if (vol != 65536u) {
            l = (int32_t)(((int64_t)l * vol) >> 16);
            r = (int32_t)(((int64_t)r * vol) >> 16);
        }
        dst[at] = (int16_t)l;      /* S16LE: the ARM's own order */
        dst[at + 1] = (int16_t)r;
    }
    hist_put(s, src, n);        /* before the output may take them */
    __atomic_store_n(s->aud.write_frame, wf + n, __ATOMIC_RELEASE);
    if (vol == 65536u) {
        tap_update(s, src, n);
    } else {
        /* the tap shows what is heard */
        int16_t tmp[2 * AMB_TAP_FRAMES];
        uint32_t k = n > AMB_TAP_FRAMES ? AMB_TAP_FRAMES : n, b = n - k;
        for (i = 0; i < 2 * k; i++)
            tmp[i] = (int16_t)(((int64_t)src[2 * b + i] * vol) >> 16);
        tap_update(s, tmp, k);
    }
    s->held_done += n;
}

/* ---- tracks --------------------------------------------------------------------------- */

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
    s->aud_track = 0;
    s->flushed = 0;
    s->end_rc = 0;
}

/* The ring's bytes a frame (always 4 on the audio route). */
static uint32_t frame_bytes(svc *s)
{
    return s->aud_track ? AMB_FRAME_BYTES : AMB_FMT_FRAME_BYTES(s->fmt);
}

static void do_open(svc *s, const uint32_t *m)
{
    char path[AMB_REQ_BYTES];
    uint32_t len = m[1], reached = 0, route = AMB_ROUTE_RING, why = 0;
    const uint8_t *req = (const uint8_t *)s->ctl.ptr + AMB_CTL_REQ(s->granule);
    int rc;

    if (s->aud_open)
        audio_position(s);
    end_track(s);
    s->paused = 0;
    s->div = 1;
    s->fmt = 0;
    if (m[3] & AMB_OPEN_FORMAT) {
        s->div = m[4] ? m[4] : 1u;
        s->fmt = m[5];
    }
    if ((m[3] & AMB_OPEN_PUSH))
        len = 0;            /* no path: the bytes come from the client */
    if (len >= AMB_REQ_BYTES || (s->div != 1u && s->div != 2u && s->div != 4u) ||
        (s->fmt & ~(AMB_FMT_MONO | AMB_FMT_S8))) {
        s->div = 1;
        s->fmt = 0;
        send(s, AMB_A_OPENED, (uint32_t)AAR_E_INVAL, 0, 0, 0, 0, 0, s->w);
        return;
    }
    if (s->div > 1u && !s->conv) {
        s->conv = (amb_conv *)malloc(sizeof *s->conv);
        if (!s->conv) {
            s->div = 1;
            send(s, AMB_A_OPENED, (uint32_t)AAR_E_NOMEM, 0, 0, 0, 0, 0, s->w);
            return;
        }
    }
    aar_acquire(req, AMB_REQ_BYTES);
    memcpy(path, req, len);
    path[len] = 0;
    s->track = (amb_track *)malloc(sizeof *s->track);
    if (!s->track) {
        send(s, AMB_A_OPENED, (uint32_t)AAR_E_NOMEM, 0, 0, 0, 0, 0, s->w);
        return;
    }
    if (m[3] & AMB_OPEN_PUSH) {
        amb_push *p = &s->push;
        p->r = m[6];
        p->seg = 0;
        p->seg_cnt = m[6];
        p->seg_off = 0;
        p->waiting = 0;
        p->ended = 0;
        p->end_rc = 0;
        __atomic_store_n(p->in_r, amb_be32(p->r), __ATOMIC_RELEASE);
        aar_publish((const void *)p->in_r, 4);
        rc = track_open_push(s->track, p, (int64_t)m[7]);
    } else {
        rc = track_open(s->track, path);
    }
    if (rc) {
        free(s->track);
        s->track = 0;
        send(s, AMB_A_OPENED, (uint32_t)rc, 0, 0, 0, 0, 0, s->w);
        return;
    }
    if (m[3] & AMB_OPEN_AUDIO) {
        rc = audio_take(s, s->track->rate);
        if (rc == 0) {
            s->aud_track = 1;
            audio_mark(s);
            route = AMB_ROUTE_AUDIO;
        } else {
            why = (uint32_t)(-rc) & 0xffu;
        }
    } else {
        audio_close(s);
    }
    if (route == AMB_ROUTE_AUDIO) {
        s->div = 1;             /* the audio route: the track's own rate and format */
        s->fmt = 0;
    }
    if (s->div > 1u)
        conv_reset(s->conv, s->div);
    /* the ring's first byte of this track starts a frame of its format */
    if (route == AMB_ROUTE_RING && s->w % frame_bytes(s)) {
        s->w += frame_bytes(s) - s->w % frame_bytes(s);
        publish_count(s);
    }
    if (m[2] && track_seek(s->track, m[2], &reached) == AMB_E_ABORT) {
        end_track(s);       /* a message came while it waited for the bytes */
        send(s, AMB_A_OPENED, (uint32_t)AMB_E_ABORT, 0, 0, 0, 0, 0, s->w);
        return;
    }
    send(s, AMB_A_OPENED, 0, s->track->rate / s->div,
         (m[3] & AMB_OPEN_FORMAT) ? (s->track->channels & 0xffu) | s->track->rate << 8
                                  : s->track->channels,
         s->track->duration_ms, s->track->bitrate, s->track->codec | route << 8 | why << 16, s->w);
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
    s->flushed = 0;
    s->end_rc = 0;
    rc = track_seek(s->track, m[1], &reached);
    if (s->div > 1u)
        conv_reset(s->conv, s->div);
    if (s->aud_track)
        audio_mark(s); /* what is queued still plays (at most about 0.2 s) */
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
        if (s->aud_track)
            audio_position(s);
        end_track(s);
        audio_close(s);
        send(s, AMB_A_CLOSED, 0, 0, 0, 0, 0, 0, s->w);
        break;
    case AMB_C_QUIT:
        end_track(s);
        audio_close(s);
        return 1;
    case AMB_C_PAUSE:
        s->paused = m[1] != 0;
        break;
    case AMB_C_VOLUME:
        s->volume = m[1] > 65536u ? 65536u : m[1];
        break;
    case AMB_C_PUSH_AT:
    case AMB_C_PUSH_END:
        push_msg(s, m);
        break;
    case AMB_C_STATS: {
        aar_heap_info hi;
        aar_audio_stats as;
        uint32_t under = 0;
        memset(&hi, 0, sizeof hi);
        aar_get_heap_info(&hi);
        if (s->aud_open) {
            memset(&as, 0, sizeof as);
            as.size = sizeof as;
            if (aar_audio_get_stats(&as) == AAR_OK)
                under = as.underruns;
        }
        send(s, AMB_A_STATS, s->frames_decoded, (uint32_t)(s->decode_us / 1000u),
             s->track && s->track->rate ? (uint32_t)(s->audio_frames * 1000u / s->track->rate) : 0,
             s->aud_track ? (audio_write_frame(s) - audio_read_frame(s)) * AMB_FRAME_BYTES
                          : s->w - read_count(s),
             (uint32_t)(hi.committed >> 10), under, 0);
        break;
    }
    default:
        break;
    }
    return 0;
}

/* Copies held frames (S16 stereo) into the ring in its format, as far as the
 * client has room. */
static void fill_ring(svc *s)
{
    uint32_t fb = AMB_FMT_FRAME_BYTES(s->fmt), mono = s->fmt & AMB_FMT_MONO, s8 = s->fmt & AMB_FMT_S8;
    uint32_t used = s->w - read_count(s);
    uint32_t room = used >= SVC_RING_BYTES ? 0 : SVC_RING_BYTES - used;
    uint32_t frames = room / fb, left = s->held_frames - s->held_done;
    uint32_t i, pos, at, first, bytes;
    uint8_t *ring = (uint8_t *)s->ring.ptr;
    const int16_t *src;

    if (frames > left)
        frames = left;
    if (!frames)
        return;
    src = s->held + 2u * s->held_done;
    pos = s->w & (SVC_RING_BYTES - 1);
    at = pos;
    for (i = 0; i < frames; i++) {
        int32_t l = src[2u * i], r = src[2u * i + 1u];
        if (mono)
            l = (l + r) >> 1;   /* arithmetic: rounds toward minus infinity */
        if (s8) {
            ring[at] = (uint8_t)(l >> 8);
            at = (at + 1u) & (SVC_RING_BYTES - 1);
            if (!mono) {
                ring[at] = (uint8_t)(r >> 8);
                at = (at + 1u) & (SVC_RING_BYTES - 1);
            }
        } else {
            ring[at] = (uint8_t)((uint16_t)l >> 8);
            ring[at + 1u] = (uint8_t)l;
            at = (at + 2u) & (SVC_RING_BYTES - 1);
            if (!mono) {
                ring[at] = (uint8_t)((uint16_t)r >> 8);
                ring[at + 1u] = (uint8_t)r;
                at = (at + 2u) & (SVC_RING_BYTES - 1);
            }
        }
    }
    bytes = frames * fb;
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

static void fill(svc *s)
{
    if (s->aud_track) {
        if (!s->paused)
            fill_audio(s);
    } else {
        fill_ring(s);
    }
}

int svc_step(svc *s, uint32_t *idle_us)
{
    uint32_t m[8];
    int got, n = 0;

    flush_outbox(s);
    while (s->stashed) {
        /* what ended a wait for bytes (push mode) */
        memcpy(m, s->stash, sizeof m);
        s->stashed = 0;
        if (do_message(s, m))
            return 1;
    }
    while (n++ < 8 && (got = s->ops->poll(m)) == 1)
        if (do_message(s, m))
            return 1;

    *idle_us = 100000u; /* nothing playing: wait for a message */
    if (s->aud_track)
        audio_position(s);
    if (!s->track || s->ended) {
        if (s->aud_track && s->w != s->aud_start +
                (audio_write_frame(s) - s->aud_wf0) * AMB_FRAME_BYTES)
            *idle_us = 10000u; /* the end is still playing: follow it */
        return 0;
    }

    if (s->held_done < s->held_frames) {
        fill(s);
        if (s->held_done < s->held_frames) {
            *idle_us = s->aud_track ? 10000u : 5000u; /* full: the output or client is behind */
            return 0;
        }
    }

    if (s->flushed) {
        /* the converter's tail is in the ring: now the end */
        send(s, AMB_A_END, s->end_rc > 0 ? 0 : (uint32_t)s->end_rc, s->w, 0, 0, 0, 0, 0);
        s->ended = 1;
        return 0;
    }
    {
        const int16_t *pcm = 0;
        uint32_t frames = 0;
        uint64_t t0 = aar_time_us();
        int rc = track_decode(s->track, &pcm, &frames);
        if (rc == AMB_E_ABORT) {
            /* a message came while it waited for bytes: that first */
            s->decode_us += aar_time_us() - t0;
            *idle_us = 0;
            return 0;
        }
        if (!rc && frames && !s->aud_track && s->div > 1u) {
            s->audio_frames += frames;      /* the track's own frames */
            frames = conv_push(s->conv, pcm, frames, &pcm);
            s->audio_frames -= frames;      /* (added back below) */
        }
        s->decode_us += aar_time_us() - t0;
        if (rc && !s->aud_track && s->div > 1u && !s->flushed) {
            /* the filter still holds the last frames: out with them first */
            s->flushed = 1;
            s->end_rc = rc;
            s->held_frames = conv_flush(s->conv, &s->held);
            s->held_done = 0;
            fill(s);
            *idle_us = s->held_done < s->held_frames ? 5000u : 0;
            return 0;
        }
        if (rc) {
            uint32_t final = s->w;
            if (s->aud_track)
                final = s->aud_start + (audio_write_frame(s) - s->aud_wf0) * AMB_FRAME_BYTES;
            send(s, AMB_A_END, rc > 0 ? 0 : (uint32_t)rc, final, 0, 0, 0, 0, 0);
            s->ended = 1;
            *idle_us = s->aud_track ? 10000u : 100000u;
            return 0;
        }
        s->frames_decoded++;
        s->audio_frames += frames;
        s->held = pcm;
        s->held_frames = frames;
        s->held_done = 0;
        fill(s);
    }
    *idle_us = 0;
    return 0;
}

void svc_free(svc *s)
{
    end_track(s);
    audio_close(s);
    if (s->ring.ptr)
        aar_shared_free(s->ring.ptr);
    if (s->ctl.ptr)
        aar_shared_free(s->ctl.ptr);
    s->ring.ptr = s->ctl.ptr = 0;
}
