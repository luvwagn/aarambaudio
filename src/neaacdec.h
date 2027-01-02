/*
 * ambaudio: the part of FAAD2's interface (neaacdec.h) that aac.c uses,
 * answered by faad3_neaac.c over libfaad3. The names and meanings are
 * FAAD2's; only what aac.c needs is here.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2027 Brian King
 */
#ifndef AMB_NEAACDEC_H
#define AMB_NEAACDEC_H

#define LC 2
#define FAAD_FMT_16BIT 1

typedef void *NeAACDecHandle;

typedef struct NeAACDecConfiguration {
    unsigned char defObjectType;
    unsigned long defSampleRate;
    unsigned char outputFormat;
    unsigned char downMatrix;       /* more than two channels made two */
    unsigned char useOldADTSFormat;
    unsigned char dontUpSampleImplicitSBR; /* (not followed: libfaad3 has no such switch) */
} NeAACDecConfiguration, *NeAACDecConfigurationPtr;

typedef struct NeAACDecFrameInfo {
    unsigned long bytesconsumed;
    unsigned long samples;          /* all channels' */
    unsigned char channels;
    unsigned char error;            /* 0, or not */
    unsigned long samplerate;
} NeAACDecFrameInfo;

NeAACDecHandle NeAACDecOpen(void);
NeAACDecConfigurationPtr NeAACDecGetCurrentConfiguration(NeAACDecHandle h);
unsigned char NeAACDecSetConfiguration(NeAACDecHandle h, NeAACDecConfigurationPtr c);
long NeAACDecInit(NeAACDecHandle h, unsigned char *buf, unsigned long size,
                  unsigned long *samplerate, unsigned char *channels);
char NeAACDecInit2(NeAACDecHandle h, unsigned char *asc, unsigned long size,
                   unsigned long *samplerate, unsigned char *channels);
void *NeAACDecDecode(NeAACDecHandle h, NeAACDecFrameInfo *fi, unsigned char *buf, unsigned long size);
void NeAACDecClose(NeAACDecHandle h);

#endif
