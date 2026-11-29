/*
 * ambaudio: buffered reading of a file through AAR's file calls.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include "io.h"

#include <string.h>

#include "aar/app.h"

int io_open(amb_io *io, const char *path)
{
    int64_t end = 0, zero = 0;
    int fd, rc;

    io->fd = -1;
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

void io_close(amb_io *io)
{
    if (io->fd >= 0)
        aar_file_close(io->fd);
    io->fd = -1;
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
    rc = aar_file_seek(io->fd, pos, AAR_SEEK_SET, &got);
    if (rc != AAR_OK)
        return rc;
    io->bpos = got;
    io->blen = 0;
    io->boff = 0;
    return 0;
}

static int refill(amb_io *io)
{
    uint32_t n = 0;
    int rc;

    io->bpos += io->blen;
    io->blen = 0;
    io->boff = 0;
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
