/*
 * ambaudio: AAC tracks (AAC-LC, HE-AAC v1 and v2) through FAAD2's interface
 * (libfaad3 behind it: faad3_neaac.c), from MP4/M4A files or raw ADTS (.aac)
 * files.
 *
 * This file is MIT; the app as a whole is distributed under the GPL (see the
 * README).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include <stdlib.h>
#include <string.h>

#include "aar/app.h"
#include "ambaudio.h"
#include "neaacdec.h"
#include "track.h"

#define ADTS_MAX 8192u

static const uint32_t adts_rates[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

/* ---- ADTS ------------------------------------------------------------------------ */

static int adts_header_ok(const uint8_t *h, uint32_t *len, uint32_t *rate)
{
    if (h[0] != 0xff || (h[1] & 0xf6) != 0xf0)
        return 0;
    *rate = adts_rates[(h[2] >> 2) & 15];
    *len = ((uint32_t)(h[3] & 3) << 11) | ((uint32_t)h[4] << 3) | (h[5] >> 5);
    return *rate && *len >= 7;
}

/* Reads the next ADTS frame into t->frame; 0, 1 at end, or an error. Resyncs
 * over up to 64 KiB of rubbish. */
static int adts_next(amb_track *t, uint32_t *len, uint32_t *rate)
{
    uint8_t *h = t->frame;
    uint32_t junk = 0;
    int rc;

    if ((rc = io_read(&t->io, h, 7)) != 0)
        return rc;
    while (!adts_header_ok(h, len, rate)) {
        if (++junk > 65536u)
            return AMB_E_CORRUPT;
        memmove(h, h + 1, 6);
        if ((rc = io_read(&t->io, h + 6, 1)) != 0)
            return rc;
    }
    if ((rc = io_read(&t->io, h + 7, *len - 7)) != 0)
        return rc > 0 ? 1 : rc;
    return 0;
}

/* Skips an ID3v2 tag, if any, and finds the first frame. */
static int adts_open(amb_track *t, uint32_t *len, uint32_t *rate)
{
    uint8_t h[10];
    int rc;

    if ((rc = io_read(&t->io, h, 10)) != 0)
        return rc > 0 ? AMB_E_FORMAT : rc;
    if (h[0] == 'I' && h[1] == 'D' && h[2] == '3') {
        uint32_t sz = ((uint32_t)(h[6] & 0x7f) << 21) | ((uint32_t)(h[7] & 0x7f) << 14) |
                      ((uint32_t)(h[8] & 0x7f) << 7) | (h[9] & 0x7f);
        rc = io_seek(&t->io, 10 + sz + ((h[5] & 0x10) ? 10 : 0));
    } else {
        rc = io_seek(&t->io, 0);
    }
    if (rc)
        return rc;
    t->data_start = io_tell(&t->io);
    /* A file of ADTS starts with a frame, and the next frame follows it: two
     * headers in a row, so other data that happens to hold a sync word is
     * not taken for AAC. */
    if ((rc = io_read(&t->io, h, 7)) != 0)
        return rc > 0 ? AMB_E_FORMAT : rc;
    if (!adts_header_ok(h, len, rate))
        return AMB_E_FORMAT;
    {
        uint32_t len2, rate2;
        int64_t next = t->data_start + *len;
        if (next + 7 <= t->io.size) {
            if ((rc = io_seek(&t->io, next)) != 0 || (rc = io_read(&t->io, h, 7)) != 0)
                return rc > 0 ? AMB_E_FORMAT : rc;
            if (!adts_header_ok(h, &len2, &rate2) || rate2 != *rate)
                return AMB_E_FORMAT;
        }
    }
    if ((rc = io_seek(&t->io, t->data_start)) != 0)
        return rc;
    rc = adts_next(t, len, rate);
    if (rc == 1)
        return AMB_E_FORMAT;
    return rc;
}

/* ---- decoding ----------------------------------------------------------------------- */

static int grow_pcm(amb_track *t, uint32_t frames)
{
    if (frames <= t->pcm_max)
        return 0;
    free(t->pcm);
    t->pcm = (int16_t *)malloc(frames * 4u);
    t->pcm_max = t->pcm ? frames : 0;
    return t->pcm ? 0 : AAR_E_NOMEM;
}

/* Decodes the coded frame in t->frame (len bytes) into t->pcm as stereo.
 * Returns the stereo frames made, or a negative error. */
static int decode_frame(amb_track *t, uint32_t len, NeAACDecFrameInfo *fi)
{
    const int16_t *s;
    uint32_t frames, i, ch;

    s = (const int16_t *)NeAACDecDecode((NeAACDecHandle)t->aac, fi, t->frame, len);
    if (fi->error) {
        /* One bad frame is not the end: give silence-free nothing and go on. */
        return 0;
    }
    ch = fi->channels;
    if (!s || !fi->samples || !ch)
        return 0;
    frames = (uint32_t)(fi->samples / ch);
    if (grow_pcm(t, frames))
        return AAR_E_NOMEM;
    if (ch == 1) {
        for (i = 0; i < frames; i++) {
            t->pcm[2 * i] = s[i];
            t->pcm[2 * i + 1] = s[i];
        }
    } else if (ch == 2) {
        memcpy(t->pcm, s, frames * 4u);
    } else {
        /* downMatrix should have made it stereo; take the first two. */
        for (i = 0; i < frames; i++) {
            t->pcm[2 * i] = s[i * ch];
            t->pcm[2 * i + 1] = s[i * ch + 1];
        }
    }
    if (fi->samplerate)
        t->rate = (uint32_t)fi->samplerate;
    return (int)frames;
}

/* Reads the next coded frame; 0, 1 at end, or an error. */
static int read_frame(amb_track *t, uint32_t *len)
{
    int rc;

    if (t->is_mp4) {
        uint32_t s = t->next;
        if (s >= t->mp4.n)
            return 1;
        *len = t->mp4.size[s];
        if (*len > t->frame_max) {
            uint8_t *f = (uint8_t *)realloc(t->frame, *len);
            if (!f)
                return AAR_E_NOMEM;
            t->frame = f;
            t->frame_max = *len;
        }
        if ((rc = io_seek(&t->io, (int64_t)t->mp4.off[s])) != 0)
            return rc;
        rc = io_read(&t->io, t->frame, *len);
        if (rc > 0)
            return 1; /* cut short: treat as the end */
        if (rc)
            return rc;
        t->next++;
        return 0;
    } else {
        uint32_t rate;
        rc = adts_next(t, len, &rate);
        if (rc == 0)
            t->next++;
        return rc;
    }
}

static int open_rest(amb_track *t);

int track_open(amb_track *t, const char *path)
{
    int rc;

    memset(t, 0, sizeof *t);
    t->io.fd = -1;
    rc = io_open(&t->io, path);
    if (rc)
        return rc;
    return open_rest(t);
}

int track_open_push(amb_track *t, amb_push *push, int64_t size)
{
    memset(t, 0, sizeof *t);
    io_open_push(&t->io, push, size);
    return open_rest(t);
}

/* The rest of an open, the io ready. */
static int open_rest(amb_track *t)
{
    NeAACDecConfigurationPtr cfg;
    NeAACDecFrameInfo fi;
    unsigned long rate = 0;
    unsigned char ch = 0;
    uint32_t len = 0, arate = 0;
    int rc, made, tries;

    t->frame_max = ADTS_MAX;
    t->frame = (uint8_t *)malloc(t->frame_max);
    t->aac = NeAACDecOpen();
    if (!t->frame || !t->aac) {
        track_close(t);
        return AAR_E_NOMEM;
    }
    cfg = NeAACDecGetCurrentConfiguration((NeAACDecHandle)t->aac);
    cfg->outputFormat = FAAD_FMT_16BIT;
    cfg->downMatrix = 1;
    NeAACDecSetConfiguration((NeAACDecHandle)t->aac, cfg);

    rc = mp4_open(&t->io, &t->mp4);
    if (rc == 0) {
        if (t->mp4.fourcc != 0x6d703461u /* mp4a */ || t->mp4.object_type != 0x40 ||
            !t->mp4.config_len) {
            track_close(t);
            return AMB_E_FORMAT;
        }
        t->is_mp4 = 1;
        /* char is unsigned on ARM: FAAD's -1 must be read as signed. */
        if ((signed char)NeAACDecInit2((NeAACDecHandle)t->aac, t->mp4.config, t->mp4.config_len,
                                       &rate, &ch) < 0) {
            track_close(t);
            return AMB_E_FORMAT;
        }
        t->duration_ms = (uint32_t)(t->mp4.duration * 1000u / t->mp4.timescale);
        t->bitrate = t->mp4.avg_bitrate;
        if (!t->bitrate && t->duration_ms) {
            uint64_t bytes = 0;
            uint32_t i;
            for (i = 0; i < t->mp4.n; i++)
                bytes += t->mp4.size[i];
            t->bitrate = (uint32_t)(bytes * 8000u / t->duration_ms);
        }
        rc = read_frame(t, &len);
    } else if (rc == AMB_E_FORMAT) {
        rc = io_seek(&t->io, 0);
        if (rc == 0)
            rc = adts_open(t, &len, &arate);
        if (rc == 0 && NeAACDecInit((NeAACDecHandle)t->aac, t->frame, len, &rate, &ch) < 0)
            rc = AMB_E_FORMAT;
        if (rc == 0)
            t->next = 1;
    }
    if (rc) {
        track_close(t);
        return rc > 0 ? AMB_E_FORMAT : rc;
    }
    t->codec = AMB_CODEC_AAC;
    t->rate = (uint32_t)rate;
    /* FAAD makes mono stereo (for parametric stereo); report the source's. */
    t->channels = t->is_mp4 && t->mp4.channels ? t->mp4.channels
                : (!t->is_mp4 && ((t->frame[2] & 1) << 2 | t->frame[3] >> 6)) ? (uint32_t)((t->frame[2] & 1) << 2 | t->frame[3] >> 6)
                : ch;

    /* Decode until one frame gives PCM, so the rate (doubled by SBR) is known. */
    for (tries = 0; tries < 8; tries++) {
        made = decode_frame(t, len, &fi);
        if (made < 0) {
            track_close(t);
            return made;
        }
        if (made > 0) {
            t->pending = (uint32_t)made;
            break;
        }
        rc = read_frame(t, &len);
        if (rc) {
            track_close(t);
            return rc > 0 ? AMB_E_CORRUPT : rc;
        }
    }
    if (!t->pending) {
        track_close(t);
        return AMB_E_DECODE;
    }
    return 0;
}

int track_decode(amb_track *t, const int16_t **pcm, uint32_t *frames)
{
    NeAACDecFrameInfo fi;
    uint32_t len = 0;
    int rc, made;

    *frames = 0;
    *pcm = t->pcm;
    if (t->pending) {
        *frames = t->pending;
        t->pending = 0;
    } else {
        rc = read_frame(t, &len);
        if (rc)
            return rc;
        made = decode_frame(t, len, &fi);
        if (made < 0)
            return made;
        *frames = (uint32_t)made;
        /* decode_frame may have grown t->pcm (a stream whose frames grow,
         * as HE-AAC's can once SBR is found): the pointer taken before it
         * would be freed memory */
        *pcm = t->pcm;
    }
    t->out_frames += *frames;
    if (t->rate)
        t->pos_ms = t->base_ms + (uint32_t)(t->out_frames * 1000u / t->rate);
    return 0;
}

/* A new decoder at a seek, rather than NeAACDecPostSeekReset: with it the
 * first PCM after the seek is the sample the seek reached (the reset gave a
 * frame of the one before), and nothing of the old position is left. (Streams
 * with PNS still differ after a seek from a straight decode: PNS fills bands
 * from a random generator whose state depends on what came before.) */
static int restart_decoder(amb_track *t)
{
    NeAACDecConfigurationPtr cfg;
    unsigned long rate = 0;
    unsigned char ch = 0;

    NeAACDecClose((NeAACDecHandle)t->aac);
    t->aac = NeAACDecOpen();
    if (!t->aac)
        return AAR_E_NOMEM;
    cfg = NeAACDecGetCurrentConfiguration((NeAACDecHandle)t->aac);
    cfg->outputFormat = FAAD_FMT_16BIT;
    cfg->downMatrix = 1;
    NeAACDecSetConfiguration((NeAACDecHandle)t->aac, cfg);
    if (t->is_mp4) {
        if ((signed char)NeAACDecInit2((NeAACDecHandle)t->aac, t->mp4.config, t->mp4.config_len,
                                       &rate, &ch) < 0)
            return AMB_E_DECODE;
    } else {
        /* ADTS: initialise from the header of the frame we are at. */
        int64_t at = io_tell(&t->io);
        uint8_t h[16];
        int rc = io_read(&t->io, h, sizeof h);
        if (rc == 0)
            rc = io_seek(&t->io, at);
        if (rc)
            return rc > 0 ? 1 : rc;
        if (NeAACDecInit((NeAACDecHandle)t->aac, h, sizeof h, &rate, &ch) < 0)
            return AMB_E_DECODE;
    }
    return 0;
}

int track_seek(amb_track *t, uint32_t ms, uint32_t *reached_ms)
{
    uint32_t start = 0;
    int rc;

    t->pending = 0;
    if (t->is_mp4) {
        uint32_t s = mp4_sample_at(&t->mp4, ms, &start);
        t->next = s;
        rc = restart_decoder(t);
        if (rc)
            return rc;
    } else {
        /* ADTS has no index: count frames from the start (1024 samples each
         * at the core rate, read from the headers). */
        uint32_t len, rate = 0;
        uint64_t samples = 0;
        if ((rc = io_seek(&t->io, t->data_start)) != 0)
            return rc;
        t->next = 0;
        for (;;) {
            int64_t at = io_tell(&t->io);
            uint8_t h[7];
            rc = io_read(&t->io, h, 7);
            if (rc)
                break;
            if (!adts_header_ok(h, &len, &rate))
                break;
            if (samples * 1000u / rate >= ms) {
                io_seek(&t->io, at);
                break;
            }
            samples += 1024;
            t->next++;
            if ((rc = io_skip(&t->io, len - 7)) != 0)
                break;
        }
        if (rate)
            start = (uint32_t)(samples * 1000u / rate);
        rc = restart_decoder(t);
        if (rc)
            return rc;
    }
    t->pos_ms = start;
    t->base_ms = start;
    t->out_frames = 0;
    if (reached_ms)
        *reached_ms = start;
    return 0;
}

void track_close(amb_track *t)
{
    if (t->aac)
        NeAACDecClose((NeAACDecHandle)t->aac);
    t->aac = 0;
    mp4_free(&t->mp4);
    free(t->frame);
    t->frame = 0;
    free(t->pcm);
    t->pcm = 0;
    t->pcm_max = 0;
    io_close(&t->io);
}
