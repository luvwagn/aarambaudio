/*
 * ambaudio: the parts of an MP4 / M4A file a sound decoder needs.
 *
 * The top level is walked in the file (moov may come after mdat); moov is
 * then read whole and parsed in memory. Every length is checked against its
 * parent, so a broken file gives AMB_E_CORRUPT, never a read out of bounds.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include "mp4.h"

#include <stdlib.h>
#include <string.h>

#include "aar/app.h"
#include "ambaudio.h"

#define FOURCC(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static uint32_t be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t be64(const uint8_t *p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }

/* A box inside [p, p + len): its type, body and body length. */
typedef struct box {
    uint32_t       type;
    const uint8_t *body;
    uint32_t       len;
} box;

/* Next box at *pos; 1 found, 0 none left, -1 broken. */
static int next_box(const uint8_t *p, uint32_t len, uint32_t *pos, box *b)
{
    uint32_t at = *pos, hdr = 8;
    uint64_t size;

    if (at + 8 > len)
        return 0;
    size = be32(p + at);
    b->type = be32(p + at + 4);
    if (size == 1) {
        if (at + 16 > len)
            return -1;
        size = be64(p + at + 8);
        hdr = 16;
    } else if (size == 0) {
        size = len - at;
    }
    if (size < hdr || size > (uint64_t)(len - at))
        return -1;
    b->body = p + at + hdr;
    b->len = (uint32_t)size - hdr;
    *pos = at + (uint32_t)size;
    return 1;
}

/* The first child of type `type`; 1 found, 0 not, -1 broken. */
static int find_box(const uint8_t *p, uint32_t len, uint32_t type, box *out)
{
    uint32_t pos = 0;
    int rc;

    while ((rc = next_box(p, len, &pos, out)) == 1)
        if (out->type == type)
            return 1;
    return rc;
}

/* Follows a path of box types from inside `in`. */
static int find_path(box in, const uint32_t *types, int n, box *out)
{
    int i, rc;

    for (i = 0; i < n; i++) {
        rc = find_box(in.body, in.len, types[i], out);
        if (rc != 1)
            return rc;
        in = *out;
    }
    return 1;
}

/* An MPEG-4 descriptor length: 1-4 bytes, 7 bits each. */
static int desc_len(const uint8_t *p, uint32_t len, uint32_t *pos, uint32_t *out)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < 4; i++) {
        uint8_t c;
        if (*pos >= len)
            return -1;
        c = p[(*pos)++];
        v = (v << 7) | (c & 0x7f);
        if (!(c & 0x80)) {
            *out = v;
            return 0;
        }
    }
    return -1;
}

static int parse_esds(const uint8_t *p, uint32_t len, mp4_track *t)
{
    uint32_t pos = 4, l, end; /* version and flags */
    uint8_t tag, flags;

    if (pos >= len)
        return AMB_E_CORRUPT;
    tag = p[pos++];
    if (tag != 0x03 || desc_len(p, len, &pos, &l))
        return AMB_E_CORRUPT;
    if (pos + 3 > len)
        return AMB_E_CORRUPT;
    pos += 2; /* ES_ID */
    flags = p[pos++];
    if (flags & 0x80)
        pos += 2;
    if (flags & 0x40) {
        if (pos >= len)
            return AMB_E_CORRUPT;
        pos += 1 + p[pos];
    }
    if (flags & 0x20)
        pos += 2;
    if (pos >= len)
        return AMB_E_CORRUPT;
    tag = p[pos++];
    if (tag != 0x04 || desc_len(p, len, &pos, &l) || pos + 13 > len)
        return AMB_E_CORRUPT;
    end = pos + l;
    if (end > len)
        end = len;
    t->object_type = p[pos];
    t->avg_bitrate = be32(p + pos + 9);
    pos += 13;
    while (pos < end) {
        tag = p[pos++];
        if (desc_len(p, end, &pos, &l) || pos + l > end)
            return AMB_E_CORRUPT;
        if (tag == 0x05) {
            if (l > sizeof t->config)
                return AMB_E_CORRUPT;
            memcpy(t->config, p + pos, l);
            t->config_len = l;
            return 0;
        }
        pos += l;
    }
    return AMB_E_CORRUPT;
}

static int parse_stsd(box stsd, mp4_track *t)
{
    const uint8_t *p = stsd.body;
    uint32_t pos = 8, skip, version;
    box e, esds;

    if (stsd.len < 8 || be32(p + 4) < 1)
        return AMB_E_CORRUPT;
    if (next_box(p, stsd.len, &pos, &e) != 1)
        return AMB_E_CORRUPT;
    t->fourcc = e.type;
    if (e.len < 28)
        return AMB_E_CORRUPT;
    version = be16(e.body + 8);
    t->channels = be16(e.body + 16);
    t->rate = be32(e.body + 24) >> 16;
    skip = 28;
    if (version == 1)
        skip += 16;
    else if (version == 2)
        skip += 36;
    if (skip > e.len)
        return AMB_E_CORRUPT;
    if (e.type == FOURCC('m', 'p', '4', 'a')) {
        if (find_box(e.body + skip, e.len - skip, FOURCC('e', 's', 'd', 's'), &esds) != 1)
            return AMB_E_CORRUPT;
        return parse_esds(esds.body, esds.len, t);
    }
    return AMB_E_FORMAT;
}

static int parse_tables(box stbl, mp4_track *t)
{
    box stts, stsc, stsz, stco;
    uint32_t i, nstsc, nchunks, fixed, s, c, e, is64 = 0;

    if (find_box(stbl.body, stbl.len, FOURCC('s', 't', 't', 's'), &stts) != 1 ||
        find_box(stbl.body, stbl.len, FOURCC('s', 't', 's', 'c'), &stsc) != 1 ||
        find_box(stbl.body, stbl.len, FOURCC('s', 't', 's', 'z'), &stsz) != 1)
        return AMB_E_CORRUPT;
    if (find_box(stbl.body, stbl.len, FOURCC('s', 't', 'c', 'o'), &stco) != 1) {
        if (find_box(stbl.body, stbl.len, FOURCC('c', 'o', '6', '4'), &stco) != 1)
            return AMB_E_CORRUPT;
        is64 = 1;
    }

    /* Sizes */
    if (stsz.len < 12)
        return AMB_E_CORRUPT;
    fixed = be32(stsz.body + 4);
    t->n = be32(stsz.body + 8);
    if (!t->n || t->n > 0x1000000u)
        return AMB_E_CORRUPT;
    if (!fixed && stsz.len < 12 + 4ull * t->n)
        return AMB_E_CORRUPT;
    t->size = (uint32_t *)malloc(4u * t->n);
    t->off = (uint64_t *)malloc(8u * t->n);
    if (!t->size || !t->off)
        return AAR_E_NOMEM;
    for (i = 0; i < t->n; i++)
        t->size[i] = fixed ? fixed : be32(stsz.body + 12 + 4 * i);

    /* Times */
    if (stts.len < 8)
        return AMB_E_CORRUPT;
    t->nstts = be32(stts.body + 4);
    if (!t->nstts || stts.len < 8 + 8ull * t->nstts)
        return AMB_E_CORRUPT;
    t->stts = (uint32_t *)malloc(8u * t->nstts);
    if (!t->stts)
        return AAR_E_NOMEM;
    for (i = 0; i < 2 * t->nstts; i++)
        t->stts[i] = be32(stts.body + 8 + 4 * i);

    /* Offsets: chunk offsets, spread over the samples by stsc. */
    if (stsc.len < 8 || stco.len < 8)
        return AMB_E_CORRUPT;
    nstsc = be32(stsc.body + 4);
    nchunks = be32(stco.body + 4);
    if (!nstsc || stsc.len < 8 + 12ull * nstsc ||
        stco.len < 8 + (is64 ? 8ull : 4ull) * nchunks)
        return AMB_E_CORRUPT;
    s = 0;
    e = 0;
    for (c = 1; c <= nchunks && s < t->n; c++) {
        uint64_t off = is64 ? be64(stco.body + 8 + 8 * (c - 1)) : be32(stco.body + 8 + 4 * (c - 1));
        uint32_t spc, k;
        while (e + 1 < nstsc && be32(stsc.body + 8 + 12 * (e + 1)) <= c)
            e++;
        spc = be32(stsc.body + 8 + 12 * e + 4);
        for (k = 0; k < spc && s < t->n; k++) {
            t->off[s] = off;
            off += t->size[s];
            s++;
        }
    }
    if (s != t->n)
        return AMB_E_CORRUPT;
    return 0;
}

static int parse_moov(const uint8_t *moov, uint32_t len, mp4_track *t)
{
    static const uint32_t to_hdlr[] = { FOURCC('m', 'd', 'i', 'a'), FOURCC('h', 'd', 'l', 'r') };
    static const uint32_t to_mdhd[] = { FOURCC('m', 'd', 'i', 'a'), FOURCC('m', 'd', 'h', 'd') };
    static const uint32_t to_stbl[] = { FOURCC('m', 'd', 'i', 'a'), FOURCC('m', 'i', 'n', 'f'),
                                        FOURCC('s', 't', 'b', 'l') };
    uint32_t pos = 0;
    box trak, hdlr, mdhd, stbl, stsd;
    int rc;

    while ((rc = next_box(moov, len, &pos, &trak)) == 1) {
        if (trak.type != FOURCC('t', 'r', 'a', 'k'))
            continue;
        if (find_path(trak, to_hdlr, 2, &hdlr) != 1 || hdlr.len < 12 ||
            be32(hdlr.body + 8) != FOURCC('s', 'o', 'u', 'n'))
            continue;
        if (find_path(trak, to_mdhd, 2, &mdhd) != 1 || mdhd.len < 24)
            return AMB_E_CORRUPT;
        if (mdhd.body[0] == 1) {
            if (mdhd.len < 36)
                return AMB_E_CORRUPT;
            t->timescale = be32(mdhd.body + 20);
            t->duration = be64(mdhd.body + 24);
        } else {
            t->timescale = be32(mdhd.body + 12);
            t->duration = be32(mdhd.body + 16);
        }
        if (!t->timescale)
            return AMB_E_CORRUPT;
        if (find_path(trak, to_stbl, 3, &stbl) != 1)
            return AMB_E_CORRUPT;
        if (find_box(stbl.body, stbl.len, FOURCC('s', 't', 's', 'd'), &stsd) != 1)
            return AMB_E_CORRUPT;
        rc = parse_stsd(stsd, t);
        if (rc)
            return rc;
        return parse_tables(stbl, t);
    }
    return rc < 0 ? AMB_E_CORRUPT : AMB_E_FORMAT;
}

int mp4_open(amb_io *io, mp4_track *t)
{
    uint8_t h[16];
    int64_t pos = 0;
    int seen_ftyp = 0, rc;

    memset(t, 0, sizeof *t);
    for (;;) {
        uint64_t size;
        uint32_t type, hdr = 8;

        if (pos + 8 > io->size)
            return seen_ftyp ? AMB_E_CORRUPT : AMB_E_FORMAT;
        if ((rc = io_seek(io, pos)) != 0 || (rc = io_read(io, h, 8)) != 0)
            return rc > 0 ? AMB_E_CORRUPT : rc;
        size = be32(h);
        type = be32(h + 4);
        if (!seen_ftyp && type != FOURCC('f', 't', 'y', 'p'))
            return AMB_E_FORMAT;
        seen_ftyp = 1;
        if (size == 1) {
            if ((rc = io_read(io, h + 8, 8)) != 0)
                return rc > 0 ? AMB_E_CORRUPT : rc;
            size = be64(h + 8);
            hdr = 16;
        } else if (size == 0) {
            size = (uint64_t)(io->size - pos);
        }
        if (size < hdr || pos + (int64_t)size > io->size)
            return AMB_E_CORRUPT;
        if (type == FOURCC('m', 'o', 'o', 'v')) {
            uint32_t len = (uint32_t)(size - hdr);
            uint8_t *moov;
            if (size - hdr > MP4_MAX_MOOV)
                return AMB_E_CORRUPT;
            moov = (uint8_t *)malloc(len ? len : 1);
            if (!moov)
                return AAR_E_NOMEM;
            rc = io_read(io, moov, len);
            if (rc == 0)
                rc = parse_moov(moov, len, t);
            else if (rc > 0)
                rc = AMB_E_CORRUPT;
            free(moov);
            if (rc)
                mp4_free(t);
            return rc;
        }
        pos += (int64_t)size;
    }
}

void mp4_free(mp4_track *t)
{
    free(t->size);
    free(t->off);
    free(t->stts);
    t->size = 0;
    t->off = 0;
    t->stts = 0;
    t->n = 0;
}

uint32_t mp4_sample_at(const mp4_track *t, uint32_t ms, uint32_t *start_ms)
{
    uint64_t want = (uint64_t)ms * t->timescale / 1000u, at = 0;
    uint32_t s = 0, i;

    for (i = 0; i < t->nstts; i++) {
        uint32_t count = t->stts[2 * i], delta = t->stts[2 * i + 1];
        uint64_t span = (uint64_t)count * delta;
        if (delta && want < at + span) {
            uint32_t k = (uint32_t)((want - at) / delta);
            s += k;
            at += (uint64_t)k * delta;
            break;
        }
        s += count;
        at += span;
    }
    if (s >= t->n) {
        s = t->n ? t->n - 1 : 0;
    }
    if (start_ms)
        *start_ms = (uint32_t)(at * 1000u / t->timescale);
    return s;
}
