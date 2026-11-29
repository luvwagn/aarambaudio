#!/bin/sh
# Builds the PIC newlib sysroot that AAR apps link against, from Ubuntu's
# packages, for when the AAR SDK image (Arm GNU Toolchain 15.3 + newlib 4.6)
# cannot be used. Ubuntu 24.04: gcc-arm-none-eabi 13.2 and newlib-source 4.4.
# The configure options are those of the SDK's build_pic_newlib.sh.
#
#   sudo apt-get install gcc-arm-none-eabi newlib-source
#   AAR_SYSROOT_A32=/opt/aar-sysroot-a32 sh tools/build-sysroot.sh
#
# SPDX-License-Identifier: MIT
set -eu
PREFIX=${AAR_SYSROOT_A32:-/opt/aar-sysroot-a32}
SRC=$(ls /usr/src/newlib/newlib-*.tar.xz 2>/dev/null | head -1)
[ -n "$SRC" ] || { echo "newlib-source is not installed" >&2; exit 2; }
B=${TMPDIR:-/tmp}/aar-pic-newlib
mkdir -p "$B/src" "$B/build"
tar -xJf "$SRC" -C "$B/src" --strip-components=1
cd "$B/build"
F='-mcpu=cortex-a9 -marm -mfpu=neon -mfloat-abi=hard -fPIC -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections'
"$B/src/configure" --target=arm-none-eabi --prefix="$PREFIX" --disable-shared \
    --disable-multilib --disable-nls --disable-newlib-supplied-syscalls \
    --disable-newlib-multithread --enable-newlib-io-long-long \
    --enable-newlib-io-c99-formats --enable-newlib-retargetable-locking >/dev/null
make -j"${JOBS:-4}" MAKEINFO=true CC_FOR_TARGET=arm-none-eabi-gcc AR_FOR_TARGET=arm-none-eabi-ar \
    RANLIB_FOR_TARGET=arm-none-eabi-ranlib CFLAGS_FOR_TARGET="$F" CXXFLAGS_FOR_TARGET="$F" >/dev/null
make install MAKEINFO=true >/dev/null
printf '%s\n' "$F" > "$PREFIX/.aar-pic-newlib-cflags"
basename "$SRC" .tar.xz | sed 's/newlib-//' > "$PREFIX/.aar-pic-newlib-version"
echo a32 > "$PREFIX/.aar-pic-newlib-profile"
echo "PIC newlib installed in $PREFIX"
