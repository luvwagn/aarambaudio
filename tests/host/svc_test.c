/*
 * ambaudio: the service protocol, with a simulated client in the same
 * process (host runner only).
 *
 *   svc_test IN REF.raw SEEK_MS [ring|fallback|audio|audioctl]
 *   svc_test IN REF.raw SEEK_MS format DIV FMT [noseek]
 *   svc_test IN REF.raw SEEK_MS push|pushslow|pushnosize
 *
 * ring (default) and fallback: as below; fallback asks for the audio-group
 * route with a track whose rate it cannot take and checks that the ring is
 * used. audio: the audio-group route to the end, no seek; run it with the
 * runner's --audio-null --audio-dump, and the dump must equal REF (as S16LE).
 * audioctl: the audio-group route with PAUSE, VOLUME 0 and a SEEK.
 * Both ask for a ring format too (version 3), which the audio route ignores.
 * audio also checks the history (version 4) as it goes: the 512 frames before
 * R, the frame playing now, must equal the reference's 512 frames before the
 * frame the played count is at, and R must keep step with that count.
 * format (protocol 3): the ring at the track's rate / DIV in format FMT
 * (AMB_FMT_* bits); checks OPENED's words, the ring's counts and the frame
 * alignment, and writes what came before and after the seek to fmt_before.raw
 * and fmt_after.raw (and the reached ms to stdout) for tests/fmtcheck.py,
 * which compares them with its own filtering of REF. noseek plays to the end.
 * push (protocol 5): as ring, but the file's bytes come from the client
 * through the input ring, as a server's would: uneven pieces, NEED answered
 * from the offset asked. pushslow: few bytes, seldom, and the SEEK sent while
 * the app waits for bytes. pushnosize: OPEN without the size (ADTS).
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
static int test_wait(uint32_t us);
static const svc_ops ops = { app_send, app_poll, test_wait };

/* ---- the simulated client ------------------------------------------------------------ */

static uint8_t *ctl, *ring;
static const uint8_t *ref_pcm;   /* the reference decode, S16BE stereo */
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

/* ---- push mode (version 5): the client's side, a simulated server ---------------------- */

static int push_on;              /* this run pushes the file's bytes */
static int push_slow;            /* a slow network: few bytes, seldom */
static uint8_t *file;            /* the whole file, as a server has it */
static uint32_t file_len;
static uint32_t p_seg, p_pos, p_cnt;   /* the segment, its next offset, the input write count */
static uint32_t p_start;               /* the count the last segment was said to start at */
static int p_end_sent;
static uint32_t p_needs, p_calls;
static uint32_t inbox[QN][8];    /* messages for the main loop, NEED taken out */
static int in_head, in_tail;

static uint32_t in_r(void) { return amb_be32(*(volatile uint32_t *)(ctl + AMB_CTL_IN_R(gran))); }
static void set_in_w(uint32_t w) { *(volatile uint32_t *)(ctl + AMB_CTL_IN_W(gran)) = amb_be32(w); }

/* Some bytes of the segment into the input ring, as a network gives them. */
static void push_pump(void)
{
    uint32_t room, n, i;

    if (!push_on)
        return;
    p_calls++;
    if (push_slow && p_calls % 5u)
        return;
    if (p_pos >= file_len) {
        if (!p_end_sent) {
            uint32_t m[8] = { AMB_C_PUSH_END, p_seg, p_cnt, 0, 0, 0, 0, 0 };
            if (q_put(&to_app, m) == AAR_OK)
                p_end_sent = 1;
        }
        return;
    }
    {
        /* the app's read count, or the segment's start until it has taken it */
        uint32_t r = in_r();
        if ((int32_t)(r - p_start) < 0)
            r = p_start;
        room = AMB_IN_BYTES - (p_cnt - r);
    }
    if (room > AMB_IN_BYTES) {
        printf("FAIL: the app read past the input's write count\n");
        exit(1);
    }
    n = push_slow ? (p_calls * 131u) % 1500u + 1u : (p_calls * 7919u) % 30000u + 1u;
    if (n > room)
        n = room;
    if (n > file_len - p_pos)
        n = file_len - p_pos;
    for (i = 0; i < n; i++)
        ctl[AMB_CTL_IN_RING(gran) + ((p_cnt + i) & (AMB_IN_BYTES - 1u))] = file[p_pos + i];
    p_pos += n;
    p_cnt += n;
    set_in_w(p_cnt);
}

/* The app's messages: NEED answered at once (a new fetch from there), the
 * rest kept for the main loop. */
static void client_drain(void)
{
    uint32_t m[8];

    while (q_get(&to_client, m) == 1) {
        if (m[0] == AMB_A_NEED) {
            uint32_t o[8] = { AMB_C_PUSH_AT, m[1], m[2], 0, 0, 0, 0, 0 };
            if (m[1] != p_seg + 1u) {
                printf("FAIL: NEED for segment %u after %u\n", m[1], p_seg);
                exit(1);
            }
            p_needs++;
            printf("NEED: segment %u from offset %u\n", m[1], m[2]);
            p_seg = m[1];
            p_pos = m[2];
            p_end_sent = 0;
            o[3] = p_cnt;
            p_start = p_cnt;
            q_put(&to_app, o);
            continue;
        }
        if ((in_tail + 1) % QN == in_head) {
            printf("FAIL: client inbox full\n");
            exit(1);
        }
        memcpy(inbox[in_tail], m, 32);
        in_tail = (in_tail + 1) % QN;
    }
}

static int client_get(uint32_t m[8])
{
    client_drain();
    if (in_head == in_tail)
        return 0;
    memcpy(m, inbox[in_head], 32);
    in_head = (in_head + 1) % QN;
    return 1;
}

static uint32_t seek_in_wait;   /* pushslow: a SEEK sent while the app waits (ms + 1) */

/* The app waits for bytes: the network meanwhile (and, slowly, the user's
 * seek, which must end the wait). */
static int test_wait(uint32_t us)
{
    (void)us;
    client_drain();
    if (seek_in_wait) {
        uint32_t m[8] = { AMB_C_SEEK, seek_in_wait - 1u, 0, 0, 0, 0, 0, 0 };
        q_put(&to_app, m);
        seek_in_wait = 0;
        return 0;
    }
    push_pump();
    return 0;
}

/* ---- the audio-group route ---------------------------------------------------------- */

static uint32_t hist_get(uint32_t off)
{
    return amb_be32(*(volatile const uint32_t *)(ctl + AMB_CTL_HIST(gran) + off));
}

/* The n frames playing now, from the history, against the reference at the
 * track's frame p (the played count's). Returns 0 ok, 1 too early, -1 bad. */
static int hist_check(uint32_t p, uint32_t n, uint32_t *r_minus_p)
{
    uint32_t w = hist_get(AMB_HIST_W), r = hist_get(AMB_HIST_R), w2, i;
    const uint8_t *pcm = ctl + AMB_CTL_HIST(gran) + AMB_HIST_PCM;
    uint8_t got[512 * 4];

    if (hist_get(AMB_HIST_SIZE) != AMB_HIST_FRAMES) {
        printf("FAIL: the history's size is %u\n", hist_get(AMB_HIST_SIZE));
        return -1;
    }
    if (r - w < 0x80000000u && r != w) {
        printf("FAIL: the history's R %u is past its W %u\n", r, w);
        return -1;
    }
    if (p < n || r - n < w - AMB_HIST_FRAMES)
        return 1;
    for (i = 0; i < n; i++)
        memcpy(got + 4 * i, pcm + ((r - n + i) & (AMB_HIST_FRAMES - 1)) * 4, 4);
    w2 = hist_get(AMB_HIST_W);
    if (w2 - AMB_HIST_FRAMES > r - n && w2 - AMB_HIST_FRAMES - (r - n) < 0x80000000u)
        return 1; /* overwritten meanwhile: a client would take them again */
    *r_minus_p = r - p;
    if (memcmp(got, ref_pcm + 4u * (p - n), 4u * n)) {
        printf("FAIL: the history's %u frames before R %u are not the track's before frame %u\n", n, r, p);
        return -1;
    }
    return 0;
}

static int tap_read(uint32_t *peaks, uint32_t *seq_out)
{
    const uint8_t *tap = ctl + AMB_CTL_TAP(gran);
    uint32_t a = amb_be32(*(volatile const uint32_t *)(tap + AMB_TAP_SEQ)), b;

    *peaks = amb_be32(*(volatile const uint32_t *)(tap + AMB_TAP_PEAKS));
    b = amb_be32(*(volatile const uint32_t *)(tap + AMB_TAP_SEQ));
    *seq_out = a;
    return a == b && !(a & 1);
}

static int run_audio(svc *s, const char *in, uint32_t ref_len, uint32_t seek_ms, int ctl_test)
{
    uint32_t m[8], idle, w, last_w = 0, start = 0, final = 0, rate = 0, iter = 0;
    uint32_t paused_at = 0, still = 0, seq0 = 0, peaks = 0, seq = 0;
    uint32_t hist_ok = 0, rp = 0, rp0 = 0, last_r = 0;
    int opened = 0, ended = 0, stage = 0;

    strcpy((char *)ctl + AMB_CTL_REQ(gran), in);
    {
        /* the ring's format asked too: the audio route must ignore it (version 3) */
        uint32_t o[8] = { AMB_C_OPEN, (uint32_t)strlen(in), 0, AMB_OPEN_AUDIO | AMB_OPEN_FORMAT, 2,
                          AMB_FMT_MONO | AMB_FMT_S8, 0, 0 };
        q_put(&to_app, o);
    }
    for (;;) {
        if (svc_step(s, &idle)) {
            printf("FAIL: QUIT?\n");
            return 1;
        }
        aar_yield(); /* the runner's null output plays what is queued */
        while (q_get(&to_client, m) == 1) {
            switch (m[0]) {
            case AMB_A_OPENED:
                if (m[1] || AMB_OPENED_ROUTE(m[6]) != AMB_ROUTE_AUDIO) {
                    printf("FAIL: OPENED status %d, route %u, why %u\n", (int)m[1],
                           AMB_OPENED_ROUTE(m[6]), AMB_OPENED_AUDIO_WHY(m[6]));
                    return 1;
                }
                rate = m[2];
                start = m[7];
                opened = 1;
                printf("OPENED: %u Hz on the audio route, start %u\n", rate, start);
                break;
            case AMB_A_SEEKED:
                printf("SEEKED: status %d, reached %u ms, start %u\n", (int)m[1], m[2], m[7]);
                stage = 5;
                break;
            case AMB_A_END:
                final = m[2];
                ended = 1;
                printf("END: status %d, final %u\n", (int)m[1], final);
                break;
            default:
                break;
            }
        }
        w = get_w();
        if (w - last_w > 0x80000000u) {
            printf("FAIL: the played count went backwards\n");
            return 1;
        }
        if (ended && w - final < 0x80000000u && w != final) {
            printf("FAIL: played past END's final count\n");
            return 1;
        }
        last_w = w;
        {
            uint32_t r_now = hist_get(AMB_HIST_R);
            if (r_now - last_r > 0x80000000u) {
                printf("FAIL: the history's R went backwards (%u after %u)\n", r_now, last_r);
                return 1;
            }
            last_r = r_now;
        }
        if (!ctl_test && opened && w != start && iter % 7u == 0) {
            int h = hist_check((w - start) / 4u, 512, &rp);
            if (h < 0)
                return 1;
            if (h == 0) {
                if (hist_ok && rp != rp0) {
                    printf("FAIL: the history's R moved against the played count (%u, was %u)\n", rp, rp0);
                    return 1;
                }
                rp0 = rp;
                hist_ok++;
            }
        }
        if (ended && w == final)
            break;
        if (ctl_test && opened && rate) {
            uint32_t played_ms = (uint32_t)((uint64_t)(w - start) / 4u * 1000u / rate);
            if (stage == 0 && played_ms >= 3000) {
                uint32_t o[8] = { AMB_C_PAUSE, 1, 0, 0, 0, 0, 0, 0 };
                q_put(&to_app, o);
                stage = 1;
                still = 0;
            } else if (stage == 1) {
                /* After the queue (at most 0.2 s) has played, nothing moves. */
                if (w == paused_at) {
                    if (++still == 400) {
                        uint32_t o[8] = { AMB_C_PAUSE, 0, 0, 0, 0, 0, 0, 0 };
                        printf("paused: the played count stood at %u ms for 400 steps\n", played_ms);
                        q_put(&to_app, o);
                        o[0] = AMB_C_VOLUME;
                        o[1] = 0;
                        q_put(&to_app, o);
                        tap_read(&peaks, &seq0);
                        stage = 2;
                    }
                } else {
                    paused_at = w;
                    still = 0;
                }
            } else if (stage == 2) {
                /* Two tap updates after VOLUME 0 must be silent. */
                if (tap_read(&peaks, &seq) && seq - seq0 >= 6) {
                    uint32_t o[8] = { AMB_C_VOLUME, 65536, 0, 0, 0, 0, 0, 0 };
                    if (peaks != 0) {
                        printf("FAIL: VOLUME 0, but the tap's peaks are 0x%08x\n", peaks);
                        return 1;
                    }
                    printf("volume 0: the tap's peaks are 0\n");
                    q_put(&to_app, o);
                    seq0 = seq;
                    stage = 3;
                }
            } else if (stage == 3) {
                if (tap_read(&peaks, &seq) && seq - seq0 >= 6 && peaks) {
                    uint32_t o[8] = { AMB_C_SEEK, seek_ms, 0, 0, 0, 0, 0, 0 };
                    printf("volume back: peaks 0x%08x; seeking to %u ms\n", peaks, seek_ms);
                    q_put(&to_app, o);
                    stage = 4;
                }
            }
        }
        if (++iter > 50000000u) {
            printf("FAIL: no end (stage %d)\n", stage);
            return 1;
        }
    }
    if (!ctl_test && final - start != ref_len) {
        printf("FAIL: played %u bytes, the reference has %u\n", final - start, ref_len);
        return 1;
    }
    if (ctl_test && stage != 5) {
        printf("FAIL: stopped at stage %d\n", stage);
        return 1;
    }
    {
        uint32_t o[8] = { AMB_C_STATS, 0, 0, 0, 0, 0, 0, 0 };
        q_put(&to_app, o);
        svc_step(s, &idle);
        if (q_get(&to_client, m) == 1 && m[0] == AMB_A_STATS)
            printf("STATS: %u frames decoded, %u ms of sound, %u underruns\n", m[1], m[3], m[6]);
    }
    if (!ctl_test && hist_ok < 20) {
        printf("FAIL: the history was checked only %u times\n", hist_ok);
        return 1;
    }
    if (!ctl_test)
        printf("history: %u checks, the 512 frames before R equal the track's at the played count\n", hist_ok);
    printf("played %u bytes on the audio route, to END's final count\n", final - start);
    {
        uint32_t o[8] = { AMB_C_CLOSE, 0, 0, 0, 0, 0, 0, 0 };
        q_put(&to_app, o);
        svc_step(s, &idle);
        if (q_get(&to_client, m) != 1 || m[0] != AMB_A_CLOSED) {
            printf("FAIL: no CLOSED\n");
            return 1;
        }
        o[0] = AMB_C_QUIT;
        q_put(&to_app, o);
        if (svc_step(s, &idle) != 1) {
            printf("FAIL: QUIT not taken\n");
            return 1;
        }
    }
    svc_free(s);
    printf("PASS\n");
    return 0;
}

int aar_main(int argc, char **argv)
{
    static svc s;
    uint32_t m[8], idle, r = 0, w, rate = 0, final = 0, seek_ms, reached = 0;
    uint32_t ref_len = 0, before = 0, after_len = 0, iter = 0, last_w = 0;
    uint8_t *ref, *before_buf, *after_buf;
    void *p;
    int opened = 0, seeking = 0, seeked = 0, ended = 0, i;
    const char *mode = argc > 4 ? argv[4] : "ring";
    int fmt_mode = !strcmp(mode, "format");
    int nosize = !strcmp(mode, "pushnosize");
    uint32_t div = fmt_mode && argc > 5 ? (uint32_t)atoi(argv[5]) : 1u;
    uint32_t fmt = fmt_mode && argc > 6 ? (uint32_t)atoi(argv[6]) : 0u;
    int noseek = fmt_mode && argc > 7 && !strcmp(argv[7], "noseek");
    uint32_t fb = AMB_FMT_FRAME_BYTES(fmt), src_rate = 0;

    if (argc < 4) {
        printf("usage: svc_test IN REF.raw SEEK_MS\n");
        return 5;
    }
    seek_ms = (uint32_t)atoi(argv[3]);
    ref = load(argv[2], &ref_len);
    ref_pcm = ref;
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

    if (!strcmp(mode, "audio") || !strcmp(mode, "audioctl"))
        return run_audio(&s, argv[1], ref_len, seek_ms, !strcmp(mode, "audioctl"));

    push_on = !strncmp(mode, "push", 4);
    push_slow = !strcmp(mode, "pushslow");
    if (push_on) {
        /* the bytes from the "server", from offset 0, the input count left
         * somewhere odd so the counts wrap the ring unevenly */
        file = load(argv[1], &file_len);
        if (!file) {
            printf("FAIL: no %s\n", argv[1]);
            return 1;
        }
        p_cnt = 0xfffff123u;
        p_start = p_cnt;
        set_in_w(p_cnt);
        /* as after an earlier track: the app's read count a little behind
         * (it never reads the rest of that track's bytes) */
        *(volatile uint32_t *)(ctl + AMB_CTL_IN_R(gran)) = amb_be32(p_cnt - 1000u);
        {
            uint32_t o[8] = { AMB_C_OPEN, 0, 0, AMB_OPEN_PUSH, 0, 0, p_cnt, nosize ? 0u : file_len };
            q_put(&to_app, o);
        }
        printf("push: %u bytes%s%s\n", file_len, push_slow ? ", slowly" : "",
               nosize ? ", size not given" : "");
    } else {
        strcpy((char *)ctl + AMB_CTL_REQ(gran), argv[1]);
        {
            uint32_t o[8] = { AMB_C_OPEN, (uint32_t)strlen(argv[1]), 0,
                              !strcmp(mode, "fallback") ? AMB_OPEN_AUDIO : fmt_mode ? AMB_OPEN_FORMAT : 0u,
                              div, fmt, 0, 0 };
            q_put(&to_app, o);
        }
    }

    while (!ended || r != final) {
        push_pump();
        if (svc_step(&s, &idle)) {
            printf("FAIL: QUIT?\n");
            return 1;
        }
        while (client_get(m) == 1) {
            switch (m[0]) {
            case AMB_A_OPENED:
                if (m[1]) {
                    printf("FAIL: OPENED status %d\n", (int)m[1]);
                    return 1;
                }
                rate = m[2];
                printf("OPENED: %u Hz, %u ch, %u ms, %u bit/s, codec %u, route %u (why %u), start %u\n",
                       m[2], m[3], m[4], m[5], AMB_OPENED_CODEC(m[6]), AMB_OPENED_ROUTE(m[6]),
                       AMB_OPENED_AUDIO_WHY(m[6]), m[7]);
                src_rate = AMB_OPENED_SRC_RATE(m[3]);
                if (fmt_mode && (AMB_OPENED_SRC_RATE(m[3]) / div != m[2] || m[7] % fb)) {
                    printf("FAIL: OPENED rate %u, source %u Hz / %u, start %u (frame %u bytes)\n",
                           m[2], AMB_OPENED_SRC_RATE(m[3]), div, m[7], fb);
                    return 1;
                }
                if (AMB_OPENED_ROUTE(m[6]) != AMB_ROUTE_RING ||
                    (!strcmp(mode, "fallback") && AMB_OPENED_AUDIO_WHY(m[6]) != (uint32_t)-AMB_E_RATE)) {
                    printf("FAIL: expected the ring route%s\n",
                           !strcmp(mode, "fallback") ? " (rate refused)" : "");
                    return 1;
                }
                r = m[7];
                set_r(r);
                opened = 1;
                break;
            case AMB_A_SEEKED:
                if ((int)m[1] == AMB_E_ABORT) {
                    printf("FAIL: SEEKED aborted\n");
                    return 1;
                }
                reached = m[2];
                printf("SEEKED: status %d, reached %u ms, start %u\n", (int)m[1], m[2], m[7]);
                if (m[7] < r || m[7] % fb) {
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
            uint32_t want = ((iter * 7919u) % 40000u + 4u) / fb * fb, n = w - r;
            if ((w - r) % fb && !ended) {
                printf("FAIL: the write count is not on a frame (%u bytes)\n", w - r);
                return 1;
            }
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
            if (!seeked && !noseek && rate && before >= 3u * rate * fb) {
                if (push_slow)
                    seek_in_wait = seek_ms + 1u;   /* the next wait sends it */
                else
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

    if (fmt_mode) {
        int fd = aar_file_open("fmt_before.raw", AAR_FILE_WRITE | AAR_FILE_CREATE | AAR_FILE_TRUNCATE);
        uint32_t nw;
        if (fd >= 0) {
            aar_file_write(fd, before_buf, before, &nw);
            aar_file_close(fd);
        }
        fd = aar_file_open("fmt_after.raw", AAR_FILE_WRITE | AAR_FILE_CREATE | AAR_FILE_TRUNCATE);
        if (fd >= 0) {
            aar_file_write(fd, after_buf, after_len, &nw);
            aar_file_close(fd);
        }
        printf("REACHED %u\nSRCRATE %u\nRATE %u\nbefore %u bytes, after %u bytes\n", reached, src_rate, rate, before, after_len);
        csend(AMB_C_CLOSE, 0, 0);
        svc_step(&s, &idle);
        if (q_get(&to_client, m) != 1 || m[0] != AMB_A_CLOSED) {
            printf("FAIL: no CLOSED\n");
            return 1;
        }
        svc_free(&s);
        printf("PASS\n");
        return 0;
    }

    if (push_on)
        printf("push: %u NEEDs, %u segments; the app waited %u times, %u ended by a message\n",
               p_needs, p_seg + 1u, s.push_waits, s.push_aborts);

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
    if (client_get(m) != 1 || m[0] != AMB_A_CLOSED) {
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
