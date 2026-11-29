/*
 * ambaudio: buffered reading of a file through AAR's file calls.
 *
 * Every aar_file_read is a request the Amiga side serves, and on the ZZ9000
 * the client notices requests at the vertical blank, so reads are made in
 * large blocks (IO_BLOCK) and served from memory.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#ifndef AMB_IO_H
#define AMB_IO_H

#include <stdint.h>

#define IO_BLOCK (64u * 1024u)

typedef struct amb_io {
    int      fd;
    int64_t  size;     /* file size, bytes */
    int64_t  bpos;     /* file offset of buf[0] */
    uint32_t blen;     /* valid bytes in buf */
    uint32_t boff;     /* next byte to give, within buf */
    uint32_t reqs;     /* aar_file_read calls made (statistics) */
    uint8_t  buf[IO_BLOCK];
} amb_io;

int     io_open(amb_io *io, const char *path);   /* 0 or AAR_E_* */
void    io_close(amb_io *io);
int64_t io_tell(const amb_io *io);
int     io_seek(amb_io *io, int64_t pos);        /* 0 or AAR_E_* */
/* Reads exactly n bytes: 0, or 1 at end of file before n, or AAR_E_*. */
int     io_read(amb_io *io, void *dst, uint32_t n);
int     io_skip(amb_io *io, int64_t n);

#endif
