/*
 * ambaudio: buffered reading of a file through AAR's file calls.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include "io.h"

#include <string.h>

#include "aar/app.h"
#include "ambaudio.h"

uint32_t amb_be32(uint32_t v);     /* (svc.c) */

/* Sizes of files that do not say theirs: large, so seeks are not clamped. */
#define IO_SIZE_UNKNOWN ((int64_t)1 << 46)

int io_open(amb_io *io, const char *path)
{
    int64_t end = 0, zero = 0;
    int fd, rc;

    io->fd = -1;
    io->push = 0;
    io->size = 0;
    io->bpos = 0;
    io->blen = 0;
    io->boff = 0;
    io->reqs = 0;
    fd = aar_file_open(path, AAR_FILE_READ);
    if (fd < 0)
        return fd;
    rc = aar_file_seek(fd, 0, AAR_SEEK_END, &end);
    if (rc == AAR_OK)
        rc = aar_file_seek(fd, 0, AAR_SEEK_SET, &zero);
    if (rc != AAR_OK) {
        aar_file_close(fd);
        return rc;
    }
    io->fd = fd;
    io->size = end;
    return 0;
}

void io_open_push(amb_io *io, amb_push *push, int64_t size)
{
    io->fd = -1;
    io->push = push;
    io->size = size > 0 ? size : IO_SIZE_UNKNOWN;
    io->bpos = 0;
    io->blen = 0;
    io->boff = 0;
    io->reqs = 0;
}

void io_close(amb_io *io)
{
    if (io->fd >= 0)
        aar_file_close(io->fd);
    io->fd = -1;
    io->push = 0;
}

int64_t io_tell(const amb_io *io)
{
    return io->bpos + io->boff;
}

int io_seek(amb_io *io, int64_t pos)
{
    int64_t got = 0;
    int rc;

    if (pos < 0)
        return AAR_E_INVAL;
    if (pos > io->size)
        pos = io->size;
    /* Inside the block already read: no request. */
    if (pos >= io->bpos && pos <= io->bpos + io->blen) {
        io->boff = (uint32_t)(pos - io->bpos);
        return 0;
    }
    if (io->push) {
        /* the next refill fetches from there */
        io->bpos = pos;
        io->blen = 0;
        io->boff = 0;
        return 0;
    }
    rc = aar_file_seek(io->fd, pos, AAR_SEEK_SET, &got);
    if (rc != AAR_OK)
        return rc;
    io->bpos = got;
    io->blen = 0;
    io->boff = 0;
    return 0;
}

/* ---- push mode ---- */

static uint32_t push_w(amb_push *p)
{
    aar_acquire((const void *)p->in_w, 4);
    return amb_be32(__atomic_load_n(p->in_w, __ATOMIC_ACQUIRE));
}

static void push_consume(amb_push *p, uint32_t n)
{
    p->r += n;
    __atomic_store_n(p->in_r, amb_be32(p->r), __ATOMIC_RELEASE);
    aar_publish((const void *)p->in_r, 4);
}

/* Up to IO_BLOCK bytes from file offset want into buf: the bytes there, 0 at
 * the end of the file, or a negative error. Waits (p->wait) for them, and
 * asks for another segment when want is not where the bytes are going. */
static int push_fill(amb_io *io, int64_t want, uint32_t *got)
{
    amb_push *p = io->push;

    *got = 0;
    if (want >= io->size)
        return 0;
    for (;;) {
        uint32_t w, avail, n, at, first;
        int64_t cur;
        int rc;

        if (!p->waiting) {
            w = push_w(p);
            if (p->ended && (int32_t)(w - p->end_cnt) > 0)
                w = p->end_cnt;     /* nothing of this segment after its end */
            avail = w - p->r;
            cur = p->seg_off + (int64_t)(p->r - p->seg_cnt);
            if (want == cur && avail) {
                n = avail < IO_BLOCK ? avail : IO_BLOCK;
                if ((int64_t)n > io->size - want)
                    n = (uint32_t)(io->size - want);
                at = p->r & (AMB_IN_BYTES - 1u);
                first = AMB_IN_BYTES - at;
                if (first > n)
                    first = n;
                aar_acquire((const void *)(p->ring + at), first);
                memcpy(io->buf, (const void *)(p->ring + at), first);
                if (n > first) {
                    aar_acquire((const void *)p->ring, n - first);
                    memcpy(io->buf + first, (const void *)p->ring, n - first);
                }
                push_consume(p, n);
                *got = n;
                io->reqs++;
                return 0;
            }
            if (want == cur) {
                if (p->ended)
                    return p->end_rc < 0 ? p->end_rc : 0;   /* the bytes end here */
                /* not here yet: wait */
            } else if (want > cur && want - cur <= (int64_t)avail) {
                push_consume(p, (uint32_t)(want - cur));  /* skipped over */
                continue;
            } else if (want > cur && !p->ended && want - cur <= (int64_t)IO_PUSH_SKIP) {
                push_consume(p, avail);     /* coming soon: wait for it */
            } else {
                /* behind us, far ahead, or past this segment's end: from there */
                p->seg++;
                p->waiting = 1;
                p->ended = 0;
                p->need(p->ctx, p->seg, want);
            }
        }
        if ((rc = p->wait(p->ctx)) != 0)
            return rc;
    }
}

static int refill(amb_io *io)
{
    uint32_t n = 0;
    int rc;

    io->bpos += io->blen;
    io->blen = 0;
    io->boff = 0;
    if (io->push) {
        rc = push_fill(io, io->bpos, &n);
        if (rc)
            return rc;
        io->blen = n;
        return n ? 0 : 1;
    }
    rc = aar_file_read(io->fd, io->buf, IO_BLOCK, &n);
    io->reqs++;
    if (rc != AAR_OK)
        return rc;
    io->blen = n;
    return n ? 0 : 1;
}

int io_read(amb_io *io, void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n) {
        uint32_t have = io->blen - io->boff;
        if (!have) {
            int rc = refill(io);
            if (rc)
                return rc;
            continue;
        }
        if (have > n)
            have = n;
        memcpy(d, io->buf + io->boff, have);
        io->boff += have;
        d += have;
        n -= have;
    }
    return 0;
}

int io_skip(amb_io *io, int64_t n)
{
    return io_seek(io, io_tell(io) + n);
}
