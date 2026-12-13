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

FAAD := third_party/faad2
FAAD_SRCS := $(sort $(wildcard $(FAAD)/libfaad/*.c))

APP := ambaudio
SRCS := src/main.c src/svc.c src/half.c src/aac.c src/mp4.c src/io.c $(FAAD_SRCS)

# FAAD2's own build defines these (its CMakeLists.txt).
FAAD_DEFS := -DHAVE_INTTYPES_H=1 -DHAVE_MEMCPY=1 -DHAVE_STRING_H=1 -DHAVE_STRINGS_H=1 \
	-DHAVE_SYS_TYPES_H=1 -DHAVE_LRINTF=1 -DAPPLY_DRC -DPACKAGE_VERSION=\"2.11.2\"
CFLAGS += -Iinclude -Isrc -I$(FAAD)/include -I$(FAAD)/libfaad $(FAAD_DEFS) $(if $(FAST),-ffast-math)

.DEFAULT_GOAL := checked

include $(AAR_SDK)/mk/aar.mk

# A change of flags here rebuilds everything.
$(APP_OBJS): Makefile

# FAAD2 is built as it is: its warnings are not ours to fix.
$(OBJ)/third_party/%: AAR_APP_CFLAGS += -w -Wno-error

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
