#!/bin/sh
#
# Copyright (c) 2026 Simon Peter
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Build the boot loader of one Allwinner arm64 board: SPL + TF-A BL31 + U-Boot
# in one file that is written 8 KiB into the SD card, and the boot script
# (boot-sunxi.scr, installed as boot.scr). See sunxi/README.md.
#
#   sh u-boot/build-u-boot-sunxi.sh <board> <tfa-platform> <workdir> <outdir>
#
# <board> names U-Boot's <board>_defconfig and sunxi/nextbsd_<board>_fragment,
# <tfa-platform> is TF-A's PLAT (sun50i_a64 for the A64).
#
# Needs git, make, python3, an aarch64 cross gcc (CROSS_COMPILE, default
# aarch64-linux-gnu-) and U-Boot's host build dependencies. Sources and patch
# hashes are pinned in SOURCES-sunxi; the build stops if any of them differ.
# JOBS limits the parallel compile jobs (default: all processors).
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
USAGE="usage: build-u-boot-sunxi.sh <board> <tfa-platform> <workdir> <outdir>"
BOARD=${1:?$USAGE}
PLAT=${2:?$USAGE}
WORK=${3:?$USAGE}
OUT=${4:?$USAGE}
VERSION=nextbsd1
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
export CROSS_COMPILE
JOBS=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}
FRAGMENT="$HERE/sunxi/nextbsd_${BOARD}_fragment"
test -f "$FRAGMENT" || { echo "ERROR: no $FRAGMENT" >&2; exit 1; }

. "$HERE/SOURCES-sunxi"

mkdir -p "$WORK" "$OUT"
WORK=$(cd "$WORK" && pwd)
OUT=$(cd "$OUT" && pwd)
SRC="$WORK/u-boot"
TFA="$WORK/tf-a"

sha256() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1 || shasum -a 256 "$1" | cut -d' ' -f1; }

# checkout <dir> <url> <tag> <commit>
checkout() {
    test ! -e "$1" || { echo "ERROR: $1 already exists; use an empty workdir" >&2; exit 1; }
    echo "==> $3 from $2"
    git -c advice.detachedHead=false clone -q --depth 1 --branch "$3" "$2" "$1"
    _got=$(git -C "$1" rev-parse HEAD)
    test "$_got" = "$4" || { echo "ERROR: $3 is $_got, expected $4" >&2; exit 1; }
    echo "    commit $_got"
}
checkout "$TFA" "$TFA_GIT" "$TFA_TAG" "$TFA_COMMIT"
checkout "$SRC" "$UBOOT_GIT" "$UBOOT_TAG" "$UBOOT_COMMIT"

# Reproducible timestamps: the release commit's date, not the build's.
SOURCE_DATE_EPOCH=$(git -C "$SRC" log -1 --format=%ct HEAD)
export SOURCE_DATE_EPOCH

echo "==> TF-A BL31 for $PLAT"
make -C "$TFA" -s -j"$JOBS" PLAT="$PLAT" DEBUG=0 bl31
BL31="$TFA/build/$PLAT/release/bl31.bin"
test -s "$BL31" || { echo "ERROR: no $BL31" >&2; exit 1; }

echo "==> patches"
echo "$UBOOT_PATCHES" | while read -r f sum strip; do
    [ -n "$f" ] || continue
    p="$HERE/sunxi/patches/$f"
    got=$(sha256 "$p")
    test "$got" = "$sum" ||
        { echo "ERROR: $f sha256 $got, expected $sum" >&2; exit 1; }
    git -C "$SRC" apply -p"$strip" "$p"
    echo "    applied $f ($sum)"
done

echo "==> config: ${BOARD}_defconfig + $(basename "$FRAGMENT")"
cat "$SRC/configs/${BOARD}_defconfig" "$FRAGMENT" > "$SRC/configs/nextbsd_${BOARD}_defconfig"
make -C "$SRC" -s "nextbsd_${BOARD}_defconfig"

# Every setting in the fragment must have survived Kconfig (an unknown or
# dependency-blocked symbol is dropped silently).
grep -E '^(CONFIG_|# CONFIG_.* is not set$)' "$FRAGMENT" |
while IFS= read -r line; do
    grep -qxF "$line" "$SRC/.config" ||
        { echo "ERROR: not in .config: $line" >&2; exit 1; }
done
# Without the console taken from the environment the display is not probed
# and the kernel gets no framebuffer (see the fragment).
grep -qx 'CONFIG_SYS_CONSOLE_IS_IN_ENV=y' "$SRC/.config" ||
    { echo "ERROR: CONFIG_SYS_CONSOLE_IS_IN_ENV is not set" >&2; exit 1; }
echo "    fragment settings all present in .config"

echo "==> build"
# SCP=/dev/null: no firmware for the power management core; TF-A provides PSCI
# without it.
make -C "$SRC" -s -j"$JOBS" LOCALVERSION= BL31="$BL31" SCP=/dev/null all
make -C "$SRC" -s LOCALVERSION= u-boot-initial-env

IMG="$SRC/u-boot-sunxi-with-spl.bin"
test -s "$IMG" || { echo "ERROR: no $IMG" >&2; exit 1; }
# The image must end before the first partition (FAT at 4 MiB in the NextBSD
# image, 1 MiB at the least), or writing it at 8 KiB would hit the partition.
SIZE=$(wc -c < "$IMG" | tr -d ' ')
test $((8192 + SIZE)) -le 1048576 ||
    { echo "ERROR: image of $SIZE bytes does not fit below 1 MiB" >&2; exit 1; }

ENVF="$SRC/u-boot-initial-env"
# The built-in environment is what the board will actually run.
for want in 'bootdelay=0' 'stdin=serial,usbkbd' 'stdout=serial,vidconsole' \
    'preboot=cls; setenv stdout serial; setenv stderr serial; usb start'; do
    grep -qxF "$want" "$ENVF" || { echo "ERROR: env lacks $want" >&2; exit 1; }
done
grep -q '^menucmd=.*setenv stdout serial,vidconsole;.*setenv nextbsd_verbose 1;.*boot$' "$ENVF" ||
    { echo "ERROR: menucmd is not the verbose boot" >&2; exit 1; }
grep -q '^menucmd_u=.*setenv nextbsd_usb 1;.*boot$' "$ENVF" ||
    { echo "ERROR: menucmd_u is not the USB boot" >&2; exit 1; }
BANNER=$(strings -a "$SRC/u-boot.bin" | grep -m1 -F "U-Boot 2026.10-$VERSION " || true)
test -n "$BANNER" || { echo "ERROR: no 'U-Boot 2026.10-$VERSION' banner in u-boot.bin" >&2; exit 1; }

echo "==> boot script and trial image"
"$SRC/tools/mkimage" -A arm64 -T script -C none -n "NextBSD Allwinner boot" \
    -d "$HERE/sunxi/boot.cmd" "$OUT/boot-sunxi.scr" > /dev/null
# U-Boot proper behind a Linux Image header, for trying this build from the
# installed loader without replacing it (sunxi/README.md).
TEXT_BASE=$(sed -n 's/^CONFIG_TEXT_BASE=//p' "$SRC/.config")
eval "RAM_BASE=\${RAM_BASE_$PLAT:-}"
test -n "$TEXT_BASE" && test -n "$RAM_BASE" ||
    { echo "ERROR: no link address in .config or no RAM_BASE_$PLAT in SOURCES-sunxi" >&2; exit 1; }
python3 "$HERE/sunxi/mk-trial-image.py" "$SRC/u-boot.bin" "$TEXT_BASE" "$RAM_BASE" \
    "$OUT/u-boot-sunxi-$BOARD-trial.img"

cp "$IMG" "$OUT/u-boot-sunxi-$BOARD.bin"
cp "$SRC/.config" "$OUT/u-boot-sunxi-$BOARD.config"
cp "$ENVF" "$OUT/u-boot-sunxi-$BOARD-initial-env"
{
    echo "u-boot: $UBOOT_GIT $UBOOT_TAG $UBOOT_COMMIT"
    echo "tf-a: $TFA_GIT $TFA_TAG $TFA_COMMIT PLAT=$PLAT"
    echo "defconfig: ${BOARD}_defconfig + $(basename "$FRAGMENT")"
    echo "$UBOOT_PATCHES" | while read -r f sum strip; do
        if [ -n "$f" ]; then echo "patch: $f sha256=$sum"; fi
    done
    echo "SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH"
    echo "banner: $BANNER"
    echo "cc: $(${CROSS_COMPILE}gcc --version | head -1)"
    for f in "u-boot-sunxi-$BOARD.bin" "u-boot-sunxi-$BOARD-trial.img" boot-sunxi.scr; do
        echo "$f sha256=$(sha256 "$OUT/$f") size=$(wc -c < "$OUT/$f" | tr -d ' ')"
    done
} > "$OUT/BUILDINFO-sunxi-$BOARD"
cat "$OUT/BUILDINFO-sunxi-$BOARD"
grep -E '^(bootcmd|bootdelay|preboot|boot_targets|menucmd|menucmd_u)=' "$ENVF" | sed 's/^/env: /'
