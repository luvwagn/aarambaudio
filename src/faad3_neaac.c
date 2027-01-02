/*
 * ambaudio (and aac.library's ambaacfpu.library, the same file): the part
 * of FAAD2's NeAACDec* interface that aac.c uses, over libfaad3 (FAAC's
 * decoder, third_party/faac, unchanged). The ZZ9000's ARM and the 68060
 * thus decode AAC with the same code.
 *
 * As FAAD2 did:
 * - the first frame after Init gives no samples (FAAD2's output lagged a
 *   frame), so positions and seeks land where they did;
 * - downMatrix makes more than two channels two.
 * Unlike FAAD2, mono comes as one channel (aac.c makes it stereo), and
 * dontUpSampleImplicitSBR is not followed: libfaad3 has no switch for it,
 * and its core rate would only halve the output, as it runs the whole SBR
 * either way (on the 68060, 25.0 s against 25.5 for 30 s of HE-AAC).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2027 Brian King
 */
#include <stdlib.h>
#include <string.h>
#include "neaacdec.h"
#include "faad3.h"

typedef struct {
    NeAACDecConfiguration cfg;
    faad_decoder *d;
    int16_t *pcm;
    uint32_t pcm_bytes;
    uint32_t rate, channels;
    int skip_first;             /* the first frame's samples are dropped */
} A3;

static const uint32_t rates[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

NeAACDecHandle NeAACDecOpen(void)
{
    A3 *a = (A3 *)calloc(1, sizeof(A3));
    if (!a)
        return NULL;
    a->cfg.defObjectType = LC;
    a->cfg.defSampleRate = 44100;
    a->cfg.outputFormat = FAAD_FMT_16BIT;
    return (NeAACDecHandle)a;
}

NeAACDecConfigurationPtr NeAACDecGetCurrentConfiguration(NeAACDecHandle h)
{
    return h ? &((A3 *)h)->cfg : NULL;
}

unsigned char NeAACDecSetConfiguration(NeAACDecHandle h, NeAACDecConfigurationPtr c)
{
    if (!h || !c || c->outputFormat != FAAD_FMT_16BIT)
        return 0;
    ((A3 *)h)->cfg = *c;
    return 1;
}

/* the decoder, for ADTS (asc NULL) or from an AudioSpecificConfig */
static int start(A3 *a, const unsigned char *asc, unsigned long asc_len)
{
    faad_config fc;
    faad_stream_info si;
    if (a->d)
        faad_decoder_close(&a->d);
    free(a->pcm);
    a->pcm = NULL;
    if (faad_config_init(&fc, sizeof(fc)) != FAAD_OK)
        return -1;
    fc.stream_format = asc ? FAAD_STREAM_RAW : FAAD_STREAM_ADTS;
    fc.output_format = FAAD_OUTPUT_16BIT;
    fc.downmix_mode = a->cfg.downMatrix ? FAAD_DOWNMIX_STEREO : FAAD_DOWNMIX_NONE;
    if (faad_decoder_open(&fc, asc, (uint32_t)asc_len, &a->d) != FAAD_OK)
        return -1;
    memset(&si, 0, sizeof(si));
    si.struct_size = sizeof(si);
    if (faad_decoder_get_info(a->d, &si) != FAAD_OK || !si.max_output_bytes)
        return -1;
    a->pcm_bytes = si.max_output_bytes;
    if (!(a->pcm = (int16_t *)malloc(a->pcm_bytes)))
        return -1;
    a->rate = si.sample_rate;
    a->channels = si.channels;
    a->skip_first = 1;
    return 0;
}

long NeAACDecInit(NeAACDecHandle h, unsigned char *buf, unsigned long size,
                  unsigned long *samplerate, unsigned char *channels)
{
    A3 *a = (A3 *)h;
    uint32_t cc;
    if (!a || !buf || size < 7 || buf[0] != 0xff || (buf[1] & 0xf6) != 0xf0)
        return -1;
    if (start(a, NULL, 0))
        return -1;
    /* what the ADTS header says (the first frame's samples tell the rest:
     * aac.c takes the rate from them) */
    a->rate = rates[(buf[2] >> 2) & 15];
    cc = (uint32_t)((buf[2] & 1) << 2 | buf[3] >> 6);
    a->channels = cc == 0 || cc > 2 ? 2 : cc;
    if (!a->rate)
        return -1;
    *samplerate = a->rate;
    *channels = (unsigned char)a->channels;
    return 0;                   /* nothing to skip */
}

char NeAACDecInit2(NeAACDecHandle h, unsigned char *asc, unsigned long size,
                   unsigned long *samplerate, unsigned char *channels)
{
    A3 *a = (A3 *)h;
    if (!a || !asc || !size || start(a, asc, size))
        return -1;
    *samplerate = a->rate;
    *channels = (unsigned char)(a->channels > 2 && a->cfg.downMatrix ? 2 : a->channels);
    return 0;
}

void *NeAACDecDecode(NeAACDecHandle h, NeAACDecFrameInfo *fi, unsigned char *buf, unsigned long size)
{
    A3 *a = (A3 *)h;
    uint32_t used = 0, wrote = 0, flags = 0;
    faad_status st;
    memset(fi, 0, sizeof(*fi));
    if (!a || !a->d || !buf) {
        fi->error = 1;
        return NULL;
    }
    st = faad_decode_frame(a->d, buf, (uint32_t)size, &used, a->pcm, a->pcm_bytes, &wrote, &flags);
    fi->bytesconsumed = used;
    if (st != FAAD_OK) {
        fi->error = (unsigned char)(st == FAAD_ERR_NEED_MORE_DATA ? 2 : 1);
        return NULL;
    }
    if (flags & FAAD_FRAME_FORMAT_CHANGED) {
        faad_stream_info si;
        memset(&si, 0, sizeof(si));
        si.struct_size = sizeof(si);
        if (faad_decoder_get_info(a->d, &si) == FAAD_OK) {
            a->rate = si.sample_rate;
            a->channels = si.channels;
        }
    }
    fi->samplerate = a->rate;
    fi->channels = (unsigned char)a->channels;
    if (a->skip_first) {
        a->skip_first = 0;
        return NULL;            /* (FAAD2's first frame: no samples) */
    }
    fi->samples = wrote / 2;
    return wrote ? a->pcm : NULL;
}

void NeAACDecClose(NeAACDecHandle h)
{
    A3 *a = (A3 *)h;
    if (!a)
        return;
    if (a->d)
        faad_decoder_close(&a->d);
    free(a->pcm);
    free(a);
}
