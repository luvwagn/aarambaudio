# ambaudio: the AAR app (A32, for the ZZ9000) and its host build.
#
#   make             build/a32/ambaudio.elf, checked with aar-check
#   make host        build-host/ambaudio (the app under AAR's SDL host runner)
#   make test        host build + decode tests against faad's own output
#
# Needs AAR_SDK (a checkout of BlitterStudio/aar) and AAR_SYSROOT_A32 (its PIC
# newlib); see README.md.
#
# SPDX-License-Identifier: MIT

AAR_SDK ?= $(HOME)/blitterstudio/aar
AAR_SYSROOT_A32 ?= /opt/aar-sysroot-a32
export AAR_SYSROOT_A32
AAR_PROFILE ?= a32

# libfaad3, FAAC's AAC decoder (a git submodule, unchanged: clone with
# --recursive, or git submodule update --init): AAC-LC and HE-AAC v1/v2,
# its USAC, DAB and MPEG-D DRC left out. Only the decoder's files are built.
FAAC := third_party/faac
ifeq ($(filter client clean,$(MAKECMDGOALS)),)
ifeq ($(wildcard $(FAAC)/libfaad/decoder.c),)
$(error $(FAAC) is empty: run git submodule update --init)
endif
endif
FAAD_SRCS := $(addprefix $(FAAC)/libfaad/,decoder.c bits.c asc.c huffman.c syntax.c dequant.c \
	stereo.c tns.c imdct.c coupling.c sbr.c ps.c sbr_dec_tables.c) \
	$(addprefix $(FAAC)/common/,fft.c sfb_tables.c sbr_tables.c)

APP := ambaudio
SRCS := src/main.c src/svc.c src/half.c src/aac.c src/mp4.c src/io.c src/faad3_neaac.c $(FAAD_SRCS)

FAAD_DEFS := -DCOMMON_PREFIX=faad_ -DFAAD_DISABLE_USAC -DFAAD_DISABLE_UNIDRC -DFAAD_DISABLE_DAB
CFLAGS += -Iinclude -Isrc -I$(FAAC)/include $(FAAD_DEFS) $(if $(FAST),-ffast-math)

.DEFAULT_GOAL := checked

include $(AAR_SDK)/mk/aar.mk

# A change of flags here rebuilds everything.
$(APP_OBJS): Makefile

# libfaad3 is built as it is (GNU C11, its own headers): its warnings are
# not ours to fix.
$(OBJ)/third_party/%: AAR_APP_CFLAGS += -std=gnu11 -w -Wno-error -I$(FAAC)/common -I$(FAAC)/libfaad

checked: $(BUILD)/$(APP).elf
	python3 $(AAR_SDK)/tools/aar-check $(BUILD)/$(APP).elf
	@arm-none-eabi-size $(BUILD)/$(APP).elf

host:
	cmake -S tests/host -B build-host -DAAR_SDK=$(AAR_SDK) -DCMAKE_BUILD_TYPE=Release >/dev/null
	cmake --build build-host -j8

test: host
	sh tests/run.sh

.PHONY: checked host test

# The 68k test client (needs m68k-amigaos-gcc on PATH).
M68K_CC ?= m68k-amigaos-gcc
CLIENT_SRCS := client/ambaudiotest.c $(AAR_SDK)/client/serve/aar_serve.c $(AAR_SDK)/client/serve/aar_serve_core.c

client: build/m68k/AmbAudioTest

build/m68k/AmbAudioTest: $(CLIENT_SRCS) include/ambaudio.h
	@mkdir -p build/m68k
	$(M68K_CC) -std=gnu11 -noixemul -m68020 -O2 -Wall -Wextra -Iinclude \
		-I$(AAR_SDK)/client/include -I$(AAR_SDK)/include -o $@ $(CLIENT_SRCS) -lamiga

.PHONY: client
