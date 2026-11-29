/*
 * ambaudio: the service protocol, with a simulated client in the same
 * process (host runner only).
 *
 *   svc_test IN REF.raw SEEK_MS
 *
 * Plays IN through svc.c as Ambiance would: HELLO, OPEN, reading the PCM
 * ring in uneven chunks, one SEEK after 3 s of sound, then to the END. The
 * PCM before the seek must equal REF (the command line's S16BE output for
 * IN) byte for byte, and the PCM after it must match REF from the sample the
 * seek reached.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aar/app.h"
#include "aar_host.h"
#include "ambaudio.h"
#include "svc.h"

/* ---- loopback message queues ------------------------------------------------------- */

#define QN 64
typedef struct q { uint32_t m[QN][8]; int head, tail; } q;
static q to_client, to_app;

static int q_put(q *x, const uint32_t w[8])
{
    if ((x->tail + 1) % QN == x->head)
        return AAR_E_BUSY;
    memcpy(x->m[x->tail], w, 32);
    x->tail = (x->tail + 1) % QN;
    return AAR_OK;
}

static int q_get(q *x, uint32_t w[8])
{
    if (x->head == x->tail)
        return 0;
    memcpy(w, x->m[x->head], 32);
    x->head = (x->head + 1) % QN;
    return 1;
}

static int app_send(const uint32_t w[8]) { return q_put(&to_client, w); }
static int app_poll(uint32_t w[8]) { return q_get(&to_app, w); }
static const svc_ops ops = { app_send, app_poll };

/* ---- the simulated client ------------------------------------------------------------ */

static uint8_t *ctl, *ring;
static uint32_t gran, ring_bytes;

static uint32_t get_w(void) { return amb_be32(*(volatile uint32_t *)(ctl + AMB_CTL_WRITE(gran))); }
static void set_r(uint32_t r) { *(volatile uint32_t *)(ctl + AMB_CTL_READ(gran)) = amb_be32(r); }

static void csend(uint32_t t, uint32_t a, uint32_t b)
{
    uint32_t m[8] = { t, a, b, 0, 0, 0, 0, 0 };
    if (q_put(&to_app, m) != AAR_OK) {
        printf("FAIL: client queue full\n");
        exit(1);
    }
}

static uint8_t *load(const char *path, uint32_t *len)
{
    int fd = aar_file_open(path, AAR_FILE_READ);
    int64_t end = 0, z;
    uint8_t *p;
    uint32_t n = 0;

    if (fd < 0)
        return 0;
    aar_file_seek(fd, 0, AAR_SEEK_END, &end);
    aar_file_seek(fd, 0, AAR_SEEK_SET, &z);
    p = (uint8_t *)malloc((size_t)end + 1);
    aar_file_read(fd, p, (uint32_t)end, &n);
    aar_file_close(fd);
    *len = n;
    return p;
}

int aar_main(int argc, char **argv)
{
    static svc s;
    uint32_t m[8], idle, r = 0, w, rate = 0, final = 0, seek_ms, reached = 0;
    uint32_t ref_len = 0, before = 0, after_len = 0, iter = 0, last_w = 0;
    uint8_t *ref, *before_buf, *after_buf;
    void *p;
    int opened = 0, seeking = 0, seeked = 0, ended = 0, i;

    if (argc < 4) {
        printf("usage: svc_test IN REF.raw SEEK_MS\n");
        return 5;
    }
    seek_ms = (uint32_t)atoi(argv[3]);
    ref = load(argv[2], &ref_len);
    if (!ref) {
        printf("FAIL: no %s\n", argv[2]);
        return 1;
    }
    before_buf = (uint8_t *)malloc(ref_len + 65536);
    after_buf = (uint8_t *)malloc(ref_len + 65536);

    if (svc_init(&s, &ops)) {
        printf("FAIL: svc_init\n");
        return 1;
    }
    if (q_get(&to_client, m) != 1 || m[0] != AMB_A_HELLO || m[1] != AMB_PROTO_VERSION) {
        printf("FAIL: no HELLO\n");
        return 1;
    }
    gran = m[4];
    ring_bytes = m[6];
    if (aar_host_shared_resolve(m[2], 0, m[3], &p) != AAR_OK)
        return 1;
    ctl = (uint8_t *)p;
    if (aar_host_shared_resolve(m[5], 0, m[6], &p) != AAR_OK)
        return 1;
    ring = (uint8_t *)p;
    printf("HELLO: granule %u, ring %u bytes, codecs 0x%x\n", gran, ring_bytes, m[7]);

    strcpy((char *)ctl + AMB_CTL_REQ(gran), argv[1]);
    csend(AMB_C_OPEN, (uint32_t)strlen(argv[1]), 0);

    while (!ended || r != final) {
        if (svc_step(&s, &idle)) {
            printf("FAIL: QUIT?\n");
            return 1;
        }
        while (q_get(&to_client, m) == 1) {
            switch (m[0]) {
            case AMB_A_OPENED:
                if (m[1]) {
                    printf("FAIL: OPENED status %d\n", (int)m[1]);
                    return 1;
                }
                rate = m[2];
                printf("OPENED: %u Hz, %u ch, %u ms, %u bit/s, codec %u, start %u\n",
                       m[2], m[3], m[4], m[5], m[6], m[7]);
                r = m[7];
                set_r(r);
                opened = 1;
                break;
            case AMB_A_SEEKED:
                reached = m[2];
                printf("SEEKED: status %d, reached %u ms, start %u\n", (int)m[1], m[2], m[7]);
                if (m[7] < r) {
                    printf("FAIL: start before the read count\n");
                    return 1;
                }
                r = m[7];
                set_r(r);
                seeking = 0;
                seeked = 1;
                break;
            case AMB_A_END:
                printf("END: status %d, final %u\n", (int)m[1], m[2]);
                final = m[2];
                ended = 1;
                break;
            default:
                printf("message 0x%x\n", m[0]);
            }
        }
        w = get_w();
        if (w - last_w > 0x80000000u) {
            printf("FAIL: write count went backwards\n");
            return 1;
        }
        last_w = w;
        if (w - r > ring_bytes) {
            printf("FAIL: the app overran the ring\n");
            return 1;
        }
        if (opened && !seeking) {
            /* Uneven reads: as a client woken at odd times would make. */
            uint32_t want = ((iter * 7919u) % 40000u + 4u) & ~3u, n = w - r;
            if (n > want)
                n = want;
            if (ended && r + n > final)
                n = final - r;
            for (i = 0; i < (int)n; i++) {
                uint8_t b = ring[(r + (uint32_t)i) & (ring_bytes - 1)];
                if (!seeked) {
                    if (before < ref_len + 65536)
                        before_buf[before++] = b;
                } else if (after_len < ref_len + 65536) {
                    after_buf[after_len++] = b;
                }
            }
            r += n;
            set_r(r);
            if (!seeked && rate && before >= 3u * rate * 4u) {
                csend(AMB_C_SEEK, seek_ms, 0);
                seeking = 1;
            }
        }
        iter++;
        if (iter > 50000000u) {
            printf("FAIL: no end\n");
            return 1;
        }
    }

    /* Before the seek: a prefix of the reference. */
    if (before > ref_len || memcmp(before_buf, ref, before)) {
        printf("FAIL: PCM before the seek differs from the reference\n");
        return 1;
    }
    printf("before the seek: %u bytes, equal to the reference\n", before);

    /* After: find where it sits in the reference (a seek restarts the decoder,
     * so the first frames differ); compare a second of sound from 8192 frames
     * in. */
    {
        uint32_t guess = (uint32_t)((uint64_t)reached * rate / 1000u) * 4u, skip = 8192u * 4u;
        uint32_t win = rate * 4u, found = 0xffffffffu;
        int64_t d;
        if (after_len < skip + win) {
            printf("FAIL: too little after the seek (%u bytes)\n", after_len);
            return 1;
        }
        for (d = -16384 * 4; d <= 16384 * 4; d += 4) {
            int64_t at = (int64_t)guess + skip + d;
            if (at < 0 || at + win > ref_len)
                continue;
            if (!memcmp(after_buf + skip, ref + at, win)) {
                found = (uint32_t)(at - skip);
                break;
            }
        }
        if (found == 0xffffffffu) {
            int fd = aar_file_open("after.raw", AAR_FILE_WRITE | AAR_FILE_CREATE | AAR_FILE_TRUNCATE);
            uint32_t nw;
            if (fd >= 0) {
                aar_file_write(fd, after_buf, after_len, &nw);
                aar_file_close(fd);
            }
            printf("FAIL: PCM after the seek not found in the reference (written to after.raw)\n");
            return 1;
        }
        printf("after the seek: %u bytes; matches the reference from frame %u (%u ms; "
               "SEEKED said %u ms)\n", after_len, found / 4u,
               (uint32_t)((uint64_t)found / 4u * 1000u / rate), reached);
        if (found + after_len != ref_len) {
            printf("FAIL: ends at %u, the reference at %u\n", found + after_len, ref_len);
            return 1;
        }
        if (memcmp(after_buf + skip, ref + found + skip, after_len - skip)) {
            printf("FAIL: the rest after the seek differs\n");
            return 1;
        }
        printf("the rest after the seek equals the reference, to the end\n");
    }

    csend(AMB_C_CLOSE, 0, 0);
    svc_step(&s, &idle);
    if (q_get(&to_client, m) != 1 || m[0] != AMB_A_CLOSED) {
        printf("FAIL: no CLOSED\n");
        return 1;
    }
    csend(AMB_C_QUIT, 0, 0);
    if (svc_step(&s, &idle) != 1) {
        printf("FAIL: QUIT not taken\n");
        return 1;
    }
    svc_free(&s);
    printf("PASS\n");
    return 0;
}
