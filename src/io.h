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

/* Push mode (protocol 5): the file's bytes come through the input ring the
 * client fills (ambaudio.h); svc.c owns this and answers the waits. */
typedef struct amb_push {
    volatile uint8_t  *ring;      /* AMB_IN_BYTES */
    volatile uint32_t *in_w;      /* the client's write count (big-endian) */
    volatile uint32_t *in_r;      /* ours */
    uint32_t r;                   /* our read count, host order */
    uint32_t seg;                 /* the segment the bytes belong to */
    uint32_t seg_cnt;             /* the count of seg_off's byte */
    int64_t  seg_off;
    int      waiting;             /* NEED sent for seg, PUSH_AT not yet come */
    int      ended;               /* PUSH_END for seg: no bytes after end_cnt */
    uint32_t end_cnt;
    int      end_rc;
    /* Wait a little for bytes or an answer; 0 go on, or why to stop
     * (AMB_E_ABORT). need: ask for offset (a new segment). */
    int    (*wait)(void *ctx);
    void   (*need)(void *ctx, uint32_t seg, int64_t off);
    void    *ctx;
} amb_push;

/* Bytes arriving further ahead than this are waited for, not asked for again. */
#define IO_PUSH_SKIP (192u * 1024u)

typedef struct amb_io {
    int      fd;
    amb_push *push;    /* push mode, or NULL: the file through AAR's file calls */
    int64_t  size;     /* file size, bytes */
    int64_t  bpos;     /* file offset of buf[0] */
    uint32_t blen;     /* valid bytes in buf */
    uint32_t boff;     /* next byte to give, within buf */
    uint32_t reqs;     /* aar_file_read calls made (statistics) */
    uint8_t  buf[IO_BLOCK];
} amb_io;

int     io_open(amb_io *io, const char *path);   /* 0 or AAR_E_* */
/* Push mode: size 0 unknown. The push state's segment is already set. */
void    io_open_push(amb_io *io, amb_push *push, int64_t size);
void    io_close(amb_io *io);
int64_t io_tell(const amb_io *io);
int     io_seek(amb_io *io, int64_t pos);        /* 0 or AAR_E_* */
/* Reads exactly n bytes: 0, or 1 at end of file before n, or AAR_E_* (or,
 * in push mode, AMB_E_ABORT). */
int     io_read(amb_io *io, void *dst, uint32_t n);
int     io_skip(amb_io *io, int64_t n);

#endif
