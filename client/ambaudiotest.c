/*
 * AmbAudioTest: the 68k side of ambaudio, for testing on a real ZZ9000.
 *
 *   AmbAudioTest APP=ambaudio.elf FILE=MUSIC:song.m4a [TO=RAM:out.raw]
 *                [SEEK=ms [AFTER=ms]] [PLAY] [UNIT=n]
 *                [CARD [AX=FORCE] [VOLUME=percent] [PAUSEAT=ms]]
 *                [DIV=2|4] [MONO] [BITS=8]
 *
 * Loads the AAR app in service mode, serves its file requests with aar_serve,
 * sends OPEN for FILE and reads the PCM ring as Ambiance would:
 *   - PLAY: through ahi.device (16-bit stereo at the track's rate), in real
 *     time;
 *   - TO: into a file of S16BE stereo, as fast as the card gives it;
 *   - neither: thrown away, as fast as the card gives it (a speed test).
 *   - CARD: through AAR's audio group, which on the ZZ9000 plays on the
 *     ZZ9000AX without the PCM crossing the bus (protocol 2). It is taken only
 *     when the card grants the track's rate (firmware from 573ef07 grants 22.05,
 *     44.1 and 48 kHz); otherwise the track falls back to the ring and is read
 *     as above. VOLUME sets the app's volume, PAUSEAT pauses for 2 s there.
 *     Only on a ZZ9000AX: CARD is refused unless AHI's default mode is the
 *     zz9000ax driver's (AX=FORCE tries anyway). The runtime grants the route
 *     on a card without an AX and nothing plays (zz9000-firmware#596), so CARD
 *     also gives up when nothing has played for 3 s.
 *   - DIV, MONO, BITS=8: the ring's format (protocol 3): the rate halved (2)
 *     or quartered (4) on the ARM, one channel, 8-bit samples, as Ambiance
 *     would ask for Paula. PLAY then hands AHI that format; TO writes it.
 *     Ignored by a track that takes CARD's route.
 *   - CARD also reads the history (protocol 4), as Ambiance's pictures would:
 *     the 512 frames playing now, about 25 times a second. It reports how far
 *     the queue ran ahead of what was heard, the peaks of what was playing,
 *     and how long a read takes.
 * SEEK asks for a seek once AFTER ms of sound (default 3000) has been read.
 * At the end it prints the times: wall clock, the 68k's reads of the card,
 * and the app's own decode time (its STATS).
 *
 * Build: see the Makefile (make client). Needs aar.library (ZZ9000 firmware
 * with AAR 0.6) and, for PLAY, AHI.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Brian King
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/tasks.h>
#include <devices/ahi.h>
#include <proto/ahi.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <graphics/gfxbase.h>
#include <intuition/intuition.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <proto/aar.h>
#include <stdio.h>
#include <string.h>

#include <libraries/aar_serve.h>

#include "ambaudio.h"

struct Library *AARBase;
struct GfxBase *GfxBase;
struct IntuitionBase *IntuitionBase;
struct Device *TimerBase;

static const char version[] __attribute__((used)) = "$VER: AmbAudioTest 0.5 (30.12.2026)";

#define TEMPLATE "APP/A,FILE/A,TO/K,SEEK/K/N,AFTER/K/N,PLAY/S,UNIT/K/N,CARD/S,AX/K,VOLUME/K/N,PAUSEAT/K/N," \
                 "DIV/K/N,MONO/S,BITS/K/N"
enum { A_APP, A_FILE, A_TO, A_SEEK, A_AFTER, A_PLAY, A_UNIT, A_CARD, A_AX, A_VOLUME, A_PAUSEAT,
       A_DIV, A_MONO, A_BITS, A_COUNT };

/* ---- time ----------------------------------------------------------------------- */

static struct timerequest *treq;
static ULONG eclock_hz;

static int timer_open(void)
{
    struct MsgPort *p = CreateMsgPort();
    struct EClockVal e;

    if (!p)
        return 0;
    treq = (struct timerequest *)CreateIORequest(p, sizeof *treq);
    if (!treq || OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_ECLOCK, (struct IORequest *)treq, 0)) {
        if (treq)
            DeleteIORequest((struct IORequest *)treq);
        DeleteMsgPort(p);
        treq = NULL;
        return 0;
    }
    TimerBase = treq->tr_node.io_Device;
    eclock_hz = ReadEClock(&e);
    return 1;
}

static void timer_close(void)
{
    if (treq) {
        struct MsgPort *p = treq->tr_node.io_Message.mn_ReplyPort;
        CloseDevice((struct IORequest *)treq);
        DeleteIORequest((struct IORequest *)treq);
        DeleteMsgPort(p);
    }
}

/* Microseconds, from the E clock. */
static unsigned long long now_us(void)
{
    struct EClockVal e;
    unsigned long long t;

    ReadEClock(&e);
    t = ((unsigned long long)e.ev_hi << 32) | e.ev_lo;
    return t * 1000000ULL / eclock_hz;
}

/* ---- messages --------------------------------------------------------------------- */

static ULONG getw(const AARMessage *m, int i)
{
    ULONG v;
    memcpy(&v, m->bytes + 4 * i, 4); /* big-endian on the wire: native here */
    return v;
}

static LONG send3(AARHandle *h, ULONG type, ULONG w1, ULONG w2, ULONG w3)
{
    AARMessage m;
    ULONG w[8] = { 0 };

    w[0] = type;
    w[1] = w1;
    w[2] = w2;
    w[3] = w3;
    memcpy(m.bytes, w, 32);
    return AARSendMessage(h, &m);
}

static LONG send(AARHandle *h, ULONG type, ULONG w1, ULONG w2)
{
    return send3(h, type, w1, w2, 0);
}

/* OPEN with the ring's format (protocol 3). */
static LONG send_open(AARHandle *h, ULONG len, ULONG flags, ULONG div, ULONG fmt)
{
    AARMessage m;
    ULONG w[8] = { 0 };

    w[0] = AMB_C_OPEN;
    w[1] = len;
    w[3] = flags;
    w[4] = div;
    w[5] = fmt;
    memcpy(m.bytes, w, 32);
    return AARSendMessage(h, &m);
}

/* ---- AHI ---------------------------------------------------------------------------- */

#define AHI_SLOTS 2

typedef struct ahi {
    struct MsgPort    *port;
    struct AHIRequest *req[AHI_SLOTS];
    UBYTE             *buf[AHI_SLOTS];
    int                busy[AHI_SLOTS];
    int                last;          /* the slot sent last, -1 none */
    ULONG              chunk;         /* bytes a slot */
    ULONG              rate;
    ULONG              fb;            /* bytes a frame */
    ULONG              type;          /* AHIST_* */
    int                open;
    ULONG              played;        /* bytes handed to AHI */
} ahi;

static int ahi_open(ahi *a, int unit)
{
    int i;

    memset(a, 0, sizeof *a);
    a->last = -1;
    a->port = CreateMsgPort();
    if (!a->port)
        return 0;
    a->req[0] = (struct AHIRequest *)CreateIORequest(a->port, sizeof(struct AHIRequest));
    if (!a->req[0])
        return 0;
    a->req[0]->ahir_Version = 4;
    if (OpenDevice((CONST_STRPTR)AHINAME, (ULONG)unit, (struct IORequest *)a->req[0], 0))
        return 0;
    a->open = 1;
    for (i = 1; i < AHI_SLOTS; i++) {
        a->req[i] = (struct AHIRequest *)AllocVec(sizeof(struct AHIRequest), MEMF_PUBLIC);
        if (!a->req[i])
            return 0;
        CopyMem(a->req[0], a->req[i], sizeof(struct AHIRequest));
    }
    return 1;
}

static int ahi_buffers(ahi *a, ULONG rate, ULONG fmt)
{
    int i;

    a->rate = rate;
    a->fb = AMB_FMT_FRAME_BYTES(fmt);
    a->type = (fmt & AMB_FMT_S8) ? ((fmt & AMB_FMT_MONO) ? AHIST_M8S : AHIST_S8S)
                                 : ((fmt & AMB_FMT_MONO) ? AHIST_M16S : AHIST_S16S);
    a->chunk = (rate / 10u) * a->fb; /* 100 ms a slot */
    for (i = 0; i < AHI_SLOTS; i++) {
        a->buf[i] = (UBYTE *)AllocVec(a->chunk, MEMF_PUBLIC);
        if (!a->buf[i])
            return 0;
    }
    return 1;
}

/* Takes back the requests AHI has finished. */
static void ahi_reap(ahi *a)
{
    int i;

    for (i = 0; i < AHI_SLOTS; i++)
        if (a->busy[i] && CheckIO((struct IORequest *)a->req[i])) {
            WaitIO((struct IORequest *)a->req[i]);
            a->busy[i] = 0;
        }
}

static int ahi_free_slot(ahi *a)
{
    int i;

    for (i = 0; i < AHI_SLOTS; i++)
        if (!a->busy[i])
            return i;
    return -1;
}

static void ahi_send(ahi *a, int i, ULONG bytes)
{
    struct AHIRequest *r = a->req[i];

    r->ahir_Std.io_Command = CMD_WRITE;
    r->ahir_Std.io_Data = a->buf[i];
    r->ahir_Std.io_Length = bytes;
    r->ahir_Std.io_Offset = 0;
    r->ahir_Frequency = a->rate;
    r->ahir_Type = a->type;
    r->ahir_Volume = 0x10000;
    r->ahir_Position = 0x8000;
    r->ahir_Link = (a->last >= 0 && a->busy[a->last]) ? a->req[a->last] : NULL;
    SendIO((struct IORequest *)r);
    a->busy[i] = 1;
    a->last = i;
    a->played += bytes;
}

static int ahi_idle(ahi *a)
{
    int i;
    for (i = 0; i < AHI_SLOTS; i++)
        if (a->busy[i])
            return 0;
    return 1;
}

static void ahi_close(ahi *a)
{
    int i;

    for (i = 0; i < AHI_SLOTS; i++)
        if (a->busy[i]) {
            AbortIO((struct IORequest *)a->req[i]);
            WaitIO((struct IORequest *)a->req[i]);
        }
    if (a->open)
        CloseDevice((struct IORequest *)a->req[0]);
    for (i = 0; i < AHI_SLOTS; i++)
        if (a->buf[i])
            FreeVec(a->buf[i]);
    for (i = 1; i < AHI_SLOTS; i++)
        if (a->req[i])
            FreeVec(a->req[i]);
    if (a->req[0])
        DeleteIORequest((struct IORequest *)a->req[0]);
    if (a->port)
        DeleteMsgPort(a->port);
}

/* ---- the client -------------------------------------------------------------------- */

typedef struct client {
    AARHandle          *h;
    struct AARSharedMap ctl, ring;
    int                 have_ctl, have_ring;
    ULONG               gran, ring_bytes;
    ULONG               r;            /* read count */
    ULONG               rate;
    ULONG               fb;           /* the ring's bytes a frame */
    ULONG               fmt;          /* AMB_FMT_* of this track's ring */
    int                 opened, seeking, ended, closed, stats;
    int                 route;        /* AMB_ROUTE_* of this track */
    ULONG               start;        /* write count where the track starts */
    ULONG               taps, peak_l, peak_r, tap_seq;
    ULONG               hreads, hretry, h_ahead_max, h_peak_l, h_peak_r;
    unsigned long long  h_us, h_last;
    ULONG               final;
    LONG                status;
    int                 asked_format; /* OPEN carried AMB_OPEN_FORMAT */
    /* statistics */
    unsigned long long  copy_us, t_open, t_first;
    ULONG               copied;
    ULONG               st_frames, st_decode_ms, st_audio_ms, st_heap_kib, st_underruns;
} client;

static ULONG ring_write_count(client *c)
{
    volatile ULONG *w = (volatile ULONG *)((UBYTE *)c->ctl.base + AMB_CTL_WRITE(c->gran));

    AARSharedAcquire(c->h, &c->ctl, AMB_CTL_WRITE(c->gran), 4);
    return *w;
}

static void set_read(client *c, ULONG r)
{
    volatile ULONG *p = (volatile ULONG *)((UBYTE *)c->ctl.base + AMB_CTL_READ(c->gran));

    c->r = r;
    *p = r;
    AARSharedPublish(c->h, &c->ctl, AMB_CTL_READ(c->gran), 4);
}

/* Copies up to n bytes of PCM out of the ring, whole frames. */
static ULONG take(client *c, UBYTE *dst, ULONG n)
{
    ULONG w = ring_write_count(c), avail = w - c->r, pos, first;
    unsigned long long t0;

    if (c->ended && c->r + avail > c->final)
        avail = c->final - c->r;
    if (n > avail)
        n = avail;
    n -= n % c->fb;
    if (!n)
        return 0;
    t0 = now_us();
    pos = c->r & (c->ring_bytes - 1);
    first = c->ring_bytes - pos;
    if (first > n)
        first = n;
    AARSharedAcquire(c->h, &c->ring, pos, first);
    CopyMem((UBYTE *)c->ring.base + pos, dst, first);
    if (n > first) {
        AARSharedAcquire(c->h, &c->ring, 0, n - first);
        CopyMem(c->ring.base, dst + first, n - first);
    }
    c->copy_us += now_us() - t0;
    c->copied += n;
    set_read(c, c->r + n);
    return n;
}

static void on_message(client *c, const AARMessage *m)
{
    ULONG t = getw(m, 0);
    LONG rc;

    switch (t) {
    case AMB_A_HELLO:
        c->gran = getw(m, 4);
        c->ring_bytes = getw(m, 6);
        printf("HELLO: protocol %lu, granule %lu, ring %lu bytes, codecs 0x%lx\n",
               (unsigned long)getw(m, 1), (unsigned long)c->gran, (unsigned long)c->ring_bytes,
               (unsigned long)getw(m, 7));
        memset(&c->ctl, 0, sizeof c->ctl);
        c->ctl.size = sizeof c->ctl;
        rc = AARSharedMap(c->h, getw(m, 2), getw(m, 3), 0, &c->ctl);
        if (rc == AAR_OK) {
            c->have_ctl = 1;
            memset(&c->ring, 0, sizeof c->ring);
            c->ring.size = sizeof c->ring;
            rc = AARSharedMap(c->h, getw(m, 5), getw(m, 6), 0, &c->ring);
            if (rc == AAR_OK)
                c->have_ring = 1;
        }
        if (rc != AAR_OK)
            printf("AARSharedMap failed (%ld)\n", (long)rc);
        else
            printf("  maps: ctl flags 0x%lx, ring flags 0x%lx (1 uncached, 2 coherent)\n",
                   (unsigned long)c->ctl.flags, (unsigned long)c->ring.flags);
        break;
    case AMB_A_OPENED:
        c->status = (LONG)getw(m, 1);
        if (c->status) {
            printf("OPENED: failed (%ld)\n", (long)c->status);
            c->ended = 1;
            c->final = c->r;
            break;
        }
        c->rate = getw(m, 2);
        c->route = (int)AMB_OPENED_ROUTE(getw(m, 6));
        c->start = getw(m, 7);
        if (c->route == AMB_ROUTE_AUDIO)
            c->fmt = 0;                 /* the audio route: the track's own format */
        c->fb = AMB_FMT_FRAME_BYTES(c->fmt);
        if (c->asked_format)
            printf("OPENED: the track %lu Hz, %lu channels; the ring %lu Hz, %s, %s; ",
                   (unsigned long)AMB_OPENED_SRC_RATE(getw(m, 3)),
                   (unsigned long)AMB_OPENED_SRC_CHANNELS(getw(m, 3)), (unsigned long)c->rate,
                   (c->fmt & AMB_FMT_MONO) ? "mono" : "stereo", (c->fmt & AMB_FMT_S8) ? "8-bit" : "16-bit");
        printf("OPENED: %lu Hz, %lu channels, %lu ms, %lu bit/s (in %lu ms), %s",
               (unsigned long)c->rate, (unsigned long)(c->asked_format ? AMB_OPENED_SRC_CHANNELS(getw(m, 3)) : getw(m, 3)),
               (unsigned long)getw(m, 4),
               (unsigned long)getw(m, 5), (unsigned long)((now_us() - c->t_open) / 1000ULL),
               c->route == AMB_ROUTE_AUDIO ? "on the card's audio route\n" : "through the ring");
        if (c->route != AMB_ROUTE_AUDIO) {
            if (AMB_OPENED_AUDIO_WHY(getw(m, 6)))
                printf(" (audio route refused: -%lu)", (unsigned long)AMB_OPENED_AUDIO_WHY(getw(m, 6)));
            printf("\n");
        }
        set_read(c, c->start);
        c->opened = 1;
        break;
    case AMB_A_SEEKED:
        printf("SEEKED: status %ld, at %lu ms\n", (long)(LONG)getw(m, 1), (unsigned long)getw(m, 2));
        if (c->route == AMB_ROUTE_AUDIO)
            c->copied += getw(m, 7) - c->r; /* nothing skipped on this route */
        set_read(c, getw(m, 7));
        c->seeking = 0;
        break;
    case AMB_A_END:
        c->final = getw(m, 2);
        c->ended = 1;
        if (getw(m, 1))
            printf("END: error %ld\n", (long)(LONG)getw(m, 1));
        break;
    case AMB_A_CLOSED:
        c->closed = 1;
        break;
    case AMB_A_STATS:
        c->st_frames = getw(m, 1);
        c->st_decode_ms = getw(m, 2);
        c->st_audio_ms = getw(m, 3);
        c->st_heap_kib = getw(m, 5);
        c->st_underruns = getw(m, 6);
        c->stats = 1;
        break;
    default:
        break;
    }
}

/* Audio route: follows the played count and the tap (meters). */
static void follow_audio(client *c)
{
    const UBYTE *tap = (const UBYTE *)c->ctl.base + AMB_CTL_TAP(c->gran);
    ULONG w = ring_write_count(c), a, b, peaks;

    if (w != c->r) {
        c->copied += w - c->r;
        c->r = w;
    }
    AARSharedAcquire(c->h, &c->ctl, AMB_CTL_TAP(c->gran), AMB_TAP_PCM);
    a = *(volatile const ULONG *)(tap + AMB_TAP_SEQ);
    peaks = *(volatile const ULONG *)(tap + AMB_TAP_PEAKS);
    b = *(volatile const ULONG *)(tap + AMB_TAP_SEQ);
    if (a == b && !(a & 1) && a != c->tap_seq) {
        c->tap_seq = a;
        c->taps++;
        if ((peaks >> 16) > c->peak_l)
            c->peak_l = peaks >> 16;
        if ((peaks & 0xffff) > c->peak_r)
            c->peak_r = peaks & 0xffff;
    }
}

/* Audio route: the 512 frames playing now, from the history (protocol 4), as a
 * spectrum or a visual plug-in would take them; at most 25 times a second. */
static void follow_history(client *c)
{
    const UBYTE *hist = (const UBYTE *)c->ctl.base + AMB_CTL_HIST(c->gran);
    static UBYTE got[512 * AMB_FRAME_BYTES];
    ULONG w, r, w2, i, n = 512, rate, ahead;
    unsigned long long t0 = now_us();

    if (t0 - c->h_last < 40000ULL)
        return;
    c->h_last = t0;
    AARSharedAcquire(c->h, &c->ctl, AMB_CTL_HIST(c->gran), AMB_HIST_PCM);
    w = *(volatile const ULONG *)(hist + AMB_HIST_W);
    r = *(volatile const ULONG *)(hist + AMB_HIST_R);
    rate = *(volatile const ULONG *)(hist + AMB_HIST_RATE);
    if (r - n < w - AMB_HIST_FRAMES || w - r > AMB_HIST_FRAMES)
        return;
    {
        /* in at most two pieces: the history is a ring */
        ULONG at = (r - n) & (AMB_HIST_FRAMES - 1), k = AMB_HIST_FRAMES - at;
        if (k > n)
            k = n;
        AARSharedAcquire(c->h, &c->ctl, AMB_CTL_HIST(c->gran) + AMB_HIST_PCM + at * AMB_FRAME_BYTES,
                         k * AMB_FRAME_BYTES);
        CopyMem((APTR)(hist + AMB_HIST_PCM + at * AMB_FRAME_BYTES), got, k * AMB_FRAME_BYTES);
        if (n > k) {
            AARSharedAcquire(c->h, &c->ctl, AMB_CTL_HIST(c->gran) + AMB_HIST_PCM, (n - k) * AMB_FRAME_BYTES);
            CopyMem((APTR)(hist + AMB_HIST_PCM), got + k * AMB_FRAME_BYTES, (n - k) * AMB_FRAME_BYTES);
        }
    }
    AARSharedAcquire(c->h, &c->ctl, AMB_CTL_HIST(c->gran) + AMB_HIST_W, 4);
    w2 = *(volatile const ULONG *)(hist + AMB_HIST_W);
    if (w2 - AMB_HIST_FRAMES > r - n && w2 - AMB_HIST_FRAMES - (r - n) < 0x80000000UL) {
        c->hretry++;            /* overwritten while copying: the next one */
        return;
    }
    ahead = rate ? (w - r) * 1000UL / rate : 0;
    if (ahead > c->h_ahead_max)
        c->h_ahead_max = ahead;
    for (i = 0; i < n; i++) {
        WORD l = (WORD)((got[4 * i] << 8) | got[4 * i + 1]), rr = (WORD)((got[4 * i + 2] << 8) | got[4 * i + 3]);
        ULONG al = (ULONG)(l < 0 ? -l : l), ar = (ULONG)(rr < 0 ? -rr : rr);
        if (al > c->h_peak_l) c->h_peak_l = al;
        if (ar > c->h_peak_r) c->h_peak_r = ar;
    }
    c->hreads++;
    c->h_us += now_us() - t0;
}

/* Is AHI's default mode (the Music unit's) played by the ZZ9000AX? Its
 * driver's name, from a moment's AHI_AllocAudio; drv gets it ("" none). */
static int ax_probe(char *drv, ULONG len)
{
    struct MsgPort *port;
    struct AHIRequest *io;
    struct AHIAudioCtrl *ctrl;
    struct TagItem t[3];
    int ax = 0;
    char low[64];
    ULONG i;

    drv[0] = 0;
    if (!(port = CreateMsgPort()))
        return 0;
    if ((io = (struct AHIRequest *)CreateIORequest(port, sizeof(struct AHIRequest)))) {
        io->ahir_Version = 4;
        if (!OpenDevice((CONST_STRPTR)AHINAME, AHI_NO_UNIT, (struct IORequest *)io, 0)) {
            struct Library *AHIBase = (struct Library *)io->ahir_Std.io_Device;
            t[0].ti_Tag = AHIA_AudioID;
            t[0].ti_Data = AHI_DEFAULT_ID;
            t[1].ti_Tag = AHIA_MixFreq;
            t[1].ti_Data = AHI_DEFAULT_FREQ;
            t[2].ti_Tag = TAG_DONE;
            if ((ctrl = AHI_AllocAudioA(t))) {
                t[0].ti_Tag = AHIDB_Driver;
                t[0].ti_Data = (ULONG)drv;
                t[1].ti_Tag = AHIDB_BufferLen;
                t[1].ti_Data = len;
                t[2].ti_Tag = TAG_DONE;
                if (!AHI_GetAudioAttrsA(AHI_INVALID_ID, ctrl, t))
                    strcpy(drv, "?");
                AHI_FreeAudio(ctrl);
            } else
                strcpy(drv, "(AHI_AllocAudio failed)");
            CloseDevice((struct IORequest *)io);
        }
        DeleteIORequest((struct IORequest *)io);
    }
    DeleteMsgPort(port);
    for (i = 0; i + 1 < sizeof low && drv[i]; i++)
        low[i] = (char)(drv[i] >= 'A' && drv[i] <= 'Z' ? drv[i] + 32 : drv[i]);
    low[i] = 0;
    ax = strstr(low, "zz9000ax") != NULL;
    return ax;
}

static int stack_ok(void)
{
    struct Task *task = FindTask(NULL);
    return (ULONG)task->tc_SPUpper - (ULONG)task->tc_SPLower >= AAR_SERVE_MIN_STACK;
}

int main(void)
{
    static client c;
    static ahi a;
    static UBYTE sink[32768];
    LONG args[A_COUNT] = { 0 };
    struct RDArgs *rd;
    const char *app_argv[1] = { "ambaudio" };
    aar_serve *s = NULL;
    aar_serve_config cfg;
    struct aar_serve_result res;
    BPTR out = 0;
    ULONG reason = 0, seek_ms = 0, after_ms = 3000, unit = AHI_DEFAULT_UNIT;
    ULONG volume = 100, pause_at = 0, div = 1, fmt = 0;
    int play, card, want_seek = 0, sent_seek = 0, code = 20, quit_sent = 0, pause_state = 0;
    unsigned long long t_pause = 0;
    unsigned long long t_moved = 0;     /* CARD: when the played count last moved */
    ULONG last_r = 0;
    unsigned long long t_start = 0;
    LONG rc;

    (void)version;
    rd = ReadArgs((CONST_STRPTR)TEMPLATE, args, NULL);
    if (!rd) {
        PrintFault(IoErr(), (CONST_STRPTR)"AmbAudioTest");
        return 10;
    }
    card = args[A_CARD] != 0;
    if (card) {
        char drv[64];
        int ax = ax_probe(drv, sizeof drv);
        printf("AHI's default mode: driver %s: %s\n", drv[0] ? drv : "(none)",
               ax ? "the ZZ9000AX" : "not the ZZ9000AX");
        if (!ax && !(args[A_AX] && !strcmp((char *)args[A_AX], "FORCE"))) {
            puts("AmbAudioTest: CARD plays on the ZZ9000AX, and AHI isn't using one here "
                 "(AX=FORCE tries anyway).");
            FreeArgs(rd);
            return 5;
        }
    }
    play = args[A_PLAY] != 0 && !card;
    if (args[A_VOLUME])
        volume = *(ULONG *)args[A_VOLUME];
    if (args[A_PAUSEAT])
        pause_at = *(ULONG *)args[A_PAUSEAT];
    if (args[A_SEEK]) {
        seek_ms = *(ULONG *)args[A_SEEK];
        want_seek = 1;
    }
    if (args[A_AFTER])
        after_ms = *(ULONG *)args[A_AFTER];
    if (args[A_UNIT])
        unit = *(ULONG *)args[A_UNIT];
    if (args[A_DIV])
        div = *(ULONG *)args[A_DIV];
    if (args[A_MONO])
        fmt |= AMB_FMT_MONO;
    if (args[A_BITS] && *(ULONG *)args[A_BITS] == 8)
        fmt |= AMB_FMT_S8;
    if (div != 1 && div != 2 && div != 4) {
        puts("AmbAudioTest: DIV is 1, 2 or 4");
        FreeArgs(rd);
        return 10;
    }
    c.fmt = fmt;
    c.fb = AMB_FMT_FRAME_BYTES(fmt);
    c.asked_format = div != 1 || fmt != 0;
    if (!stack_ok()) {
        puts("AmbAudioTest: run Stack 32768 first.");
        FreeArgs(rd);
        return 10;
    }
    if (!timer_open()) {
        puts("AmbAudioTest: no timer.device");
        FreeArgs(rd);
        return 20;
    }

    AARBase = OpenLibrary((CONST_STRPTR)AAR_LIB_NAME, AAR_LIB_VERSION);
    GfxBase = (struct GfxBase *)OpenLibrary((CONST_STRPTR)"graphics.library", 39);
    IntuitionBase = (struct IntuitionBase *)OpenLibrary((CONST_STRPTR)"intuition.library", 39);
    if (!AARBase || !GfxBase || !IntuitionBase) {
        puts("AmbAudioTest: needs aar.library (ZZ9000 firmware with AAR) and OS 3.0+");
        goto done;
    }
    {
        AARInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (AARQuery(&info) == AAR_OK)
            printf("aar.library %ld.%ld: API %lu.%lu, platform %lu, shared granule %lu\n",
                   (long)AARBase->lib_Version, (long)AARBase->lib_Revision,
                   (unsigned long)info.api_major, (unsigned long)info.api_minor,
                   (unsigned long)info.platform_id, (unsigned long)info.shared_granule);
    }
    if (play && !ahi_open(&a, (int)unit)) {
        puts("AmbAudioTest: cannot open ahi.device");
        goto done;
    }
    if (args[A_TO]) {
        out = Open((CONST_STRPTR)args[A_TO], MODE_NEWFILE);
        if (!out) {
            PrintFault(IoErr(), (CONST_STRPTR)args[A_TO]);
            goto done;
        }
    }

    rc = AAROpen(&c.h, NULL, &reason);
    if (rc != AAR_OK) {
        printf("AmbAudioTest: no claim (%ld, reason %lu)\n", (long)rc, (unsigned long)reason);
        goto done;
    }
    t_start = now_us();
    rc = AARLoadFile(c.h, (const char *)args[A_APP]);
    if (rc == AAR_OK)
        rc = AARStart(c.h, app_argv, 1);
    if (rc != AAR_OK) {
        printf("AmbAudioTest: cannot start %s (%ld)\n", (char *)args[A_APP], (long)rc);
        goto done;
    }
    printf("app loaded and started in %lu ms\n", (unsigned long)((now_us() - t_start) / 1000ULL));

    aar_serve_config_default(&cfg);
    cfg.flags = AAR_SERVEF_USE_SIGNAL | AAR_SERVEF_NO_INPUT_WINDOW | AAR_SERVEF_KEEP_MESSAGES |
                AAR_SERVEF_ABS_PATHS;
    cfg.groups = AAR_GROUP_SERVICES; /* no display or audio served */
    cfg.poll_us = 10000UL;
    cfg.screen_title = (CONST_STRPTR)"AmbAudioTest";
    rc = aar_serve_create(c.h, &cfg, &s);
    if (rc != AAR_OK) {
        printf("AmbAudioTest: cannot serve (%ld)\n", (long)rc);
        AARStop(c.h);
        goto done;
    }

    for (;;) {
        ULONG mine = SIGBREAKF_CTRL_C | (play ? 1UL << a.port->mp_SigBit : 0UL);
        ULONG got;
        AARMessage m;
        int busy = 0;

        /* Without PLAY, read as fast as the card gives; the heartbeat wakes us. */
        got = Wait(mine | aar_serve_sigmask(s));
        do {
            if (got & SIGBREAKF_CTRL_C) {
                puts("*** Break");
                aar_serve_stop(s);
                got &= ~SIGBREAKF_CTRL_C;
            }
            rc = aar_serve_step(s, got);
            got = 0;
            if (rc != AAR_SERVE_CONTINUE)
                break;
            while (AARGetMessage(c.h, &m) == AAR_OK) {
                on_message(&c, &m);
                if (getw(&m, 0) == AMB_A_HELLO && c.have_ring) {
                    UBYTE *req = (UBYTE *)c.ctl.base + AMB_CTL_REQ(c.gran);
                    ULONG len = strlen((char *)args[A_FILE]);
                    if (len >= AMB_REQ_BYTES)
                        len = AMB_REQ_BYTES - 1;
                    CopyMem((APTR)args[A_FILE], req, len);
                    req[len] = 0;
                    AARSharedPublish(c.h, &c.ctl, AMB_CTL_REQ(c.gran), AMB_REQ_BYTES);
                    c.t_open = now_us();
                    send_open(c.h, len, (card ? AMB_OPEN_AUDIO : 0) | (c.asked_format ? AMB_OPEN_FORMAT : 0),
                              div, fmt);
                }
                if (getw(&m, 0) == AMB_A_OPENED && c.opened && c.route == AMB_ROUTE_AUDIO &&
                    volume != 100)
                    send(c.h, AMB_C_VOLUME, volume >= 100 ? 65536UL : volume * 65536UL / 100UL, 0);
                if (getw(&m, 0) == AMB_A_OPENED && c.opened && play && !ahi_buffers(&a, c.rate, c.fmt)) {
                    puts("AmbAudioTest: no memory for AHI buffers");
                    aar_serve_stop(s);
                }
            }
            busy = 0;
            if (c.opened && !c.seeking && !quit_sent) {
                ULONG played_ms = c.rate ? (ULONG)((unsigned long long)(c.copied / c.fb) *
                                                   1000ULL / c.rate) : 0;
                if (c.route == AMB_ROUTE_AUDIO) {
                    follow_audio(&c);
                    follow_history(&c);
                    {
                        /* nothing played for 3 s (not paused): no AX, or it stopped */
                        unsigned long long tn = now_us();
                        if (!t_moved || c.copied != last_r || pause_state == 1) {
                            t_moved = tn;
                            last_r = c.copied;
                        } else if (tn - t_moved >= 3000000ULL && !c.ended) {
                            printf("card: nothing played for 3 s at %lu ms: no ZZ9000AX playing it; "
                                   "stopping\n", (unsigned long)played_ms);
                            aar_serve_stop(s);
                            t_moved = tn;
                        }
                    }
                    if (!c.t_first && c.copied)
                        c.t_first = now_us();
                    if (pause_at && pause_state == 0 && played_ms >= pause_at) {
                        send(c.h, AMB_C_PAUSE, 1, 0);
                        printf("PAUSE at %lu ms for 2 s\n", (unsigned long)played_ms);
                        t_pause = now_us();
                        pause_state = 1;
                    } else if (pause_state == 1 && now_us() - t_pause >= 2000000ULL) {
                        send(c.h, AMB_C_PAUSE, 0, 0);
                        printf("resumed at %lu ms\n", (unsigned long)played_ms);
                        pause_state = 2;
                    }
                } else if (play) {
                    int i;
                    ahi_reap(&a);
                    while ((i = ahi_free_slot(&a)) >= 0) {
                        ULONG n = take(&c, a.buf[i], a.chunk);
                        if (!n)
                            break;
                        if (!c.t_first)
                            c.t_first = now_us();
                        ahi_send(&a, i, n);
                    }
                } else {
                    ULONG n = take(&c, sink, sizeof sink);
                    if (n) {
                        if (!c.t_first)
                            c.t_first = now_us();
                        if (out)
                            Write(out, sink, n);
                        busy = 1;
                    }
                }
                if (want_seek && !sent_seek && c.rate &&
                    (unsigned long long)(c.copied / c.fb) * 1000ULL / c.rate >= after_ms) {
                    send(c.h, AMB_C_SEEK, seek_ms, 0);
                    c.seeking = 1;
                    sent_seek = 1;
                }
                if (c.route == AMB_ROUTE_AUDIO && c.ended)
                    follow_audio(&c);
                if (c.ended && c.r == c.final && (!play || ahi_idle(&a)) && !c.stats) {
                    send(c.h, AMB_C_STATS, 0, 0);
                    c.stats = -1;
                }
            }
            if (c.stats == 1 && !quit_sent) {
                send(c.h, AMB_C_QUIT, 0, 0);
                quit_sent = 1;
            }
        } while (busy);
        if (rc != AAR_SERVE_CONTINUE)
            break;
    }

    {
        unsigned long long wall = now_us() - c.t_open;
        ULONG audio_ms = c.rate ? (ULONG)((unsigned long long)(c.copied / c.fb) * 1000ULL / c.rate) : 0;
        ULONG copy_ms = (ULONG)(c.copy_us / 1000ULL);
        printf("\n%lu ms of sound (%lu bytes) %s in %lu ms from OPEN; first PCM after %lu ms\n",
               (unsigned long)audio_ms, (unsigned long)c.copied,
               c.route == AMB_ROUTE_AUDIO ? "played by the card" : "read from the ring",
               (unsigned long)(wall / 1000ULL),
               (unsigned long)(c.t_first ? (c.t_first - c.t_open) / 1000ULL : 0));
        if (copy_ms)
            printf("68k reads of the ring: %lu ms, %lu KB/s\n", (unsigned long)copy_ms,
                   (unsigned long)((unsigned long long)c.copied * 1000ULL / 1024ULL / (c.copy_us / 1000ULL)));
        if (c.stats == 1)
            printf("app: %lu frames decoded in %lu ms of ARM time for %lu ms of sound (%lu.%02lux real time), heap %lu KiB\n",
                   (unsigned long)c.st_frames, (unsigned long)c.st_decode_ms,
                   (unsigned long)c.st_audio_ms,
                   (unsigned long)(c.st_decode_ms ? c.st_audio_ms / c.st_decode_ms : 0),
                   (unsigned long)(c.st_decode_ms ? (c.st_audio_ms * 100UL / c.st_decode_ms) % 100UL : 0),
                   (unsigned long)c.st_heap_kib);
        if (play)
            printf("AHI: %lu bytes played\n", (unsigned long)a.played);
        if (c.route == AMB_ROUTE_AUDIO) {
            printf("card: %lu tap updates, peaks L %lu R %lu (of 32767), %lu underruns\n",
                   (unsigned long)c.taps, (unsigned long)c.peak_l, (unsigned long)c.peak_r,
                   (unsigned long)c.st_underruns);
            printf("history: %lu reads of the 512 frames playing (%lu retried), %lu us a read; "
                   "the queue ran at most %lu ms ahead; peaks L %lu R %lu\n",
                   (unsigned long)c.hreads, (unsigned long)c.hretry,
                   (unsigned long)(c.hreads ? c.h_us / c.hreads : 0), (unsigned long)c.h_ahead_max,
                   (unsigned long)c.h_peak_l, (unsigned long)c.h_peak_r);
        }
    }
    memset(&res, 0, sizeof res);
    res.size = sizeof res;
    if (aar_serve_result(s, &res) == AAR_OK) {
        printf("app ended: exit %ld, end reason %lu\n", (long)res.exit_code, (unsigned long)res.end_reason);
        code = c.status ? 10 : 0;
    }

done:
    if (s)
        aar_serve_destroy(s);
    if (c.h) {
        if (c.have_ring)
            AARSharedUnmap(c.h, &c.ring);
        if (c.have_ctl)
            AARSharedUnmap(c.h, &c.ctl);
        AARClose(c.h);
    }
    if (play)
        ahi_close(&a);
    if (out)
        Close(out);
    if (IntuitionBase)
        CloseLibrary((struct Library *)IntuitionBase);
    if (GfxBase)
        CloseLibrary((struct Library *)GfxBase);
    if (AARBase)
        CloseLibrary(AARBase);
    timer_close();
    FreeArgs(rd);
    return code;
}
