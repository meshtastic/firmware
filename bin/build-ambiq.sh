#!/usr/bin/env bash

set -e

VERSION=$(bin/buildinfo.py long)

BUILDDIR=.pio/build/$1
OUTDIR=release

rm -f $OUTDIR/firmware*
rm -r $OUTDIR/* || true

# Important to pull latest version of libs into all device flavors, otherwise some devices might be stale
bin/pio-pkg-install.sh "$1"

echo "Building for $1 with $PLATFORMIO_BUILD_FLAGS"
rm -f $BUILDDIR/firmware*

# The shell vars the build tool expects to find
export APP_VERSION=$VERSION

basename=firmware-$1-$VERSION

pio run --environment $1 -t mtjson # -v

cp $BUILDDIR/$basename.elf $OUTDIR/$basename.elf

echo "Copying linker scripts and map file"
cp $BUILDDIR/$basename.*.ld $OUTDIR/ 2>/dev/null || true
cp $BUILDDIR/$basename.map $OUTDIR/ 2>/dev/null || true

echo "Copying bin (RAK bootloader upload) and hex (SWD) files"
cp $BUILDDIR/$basename.bin $OUTDIR/$basename.bin
cp $BUILDDIR/$basename.hex $OUTDIR/$basename.hex

echo "Copying manifest"
cp $BUILDDIR/$basename.mt.json $OUTDIR/$basename.mt.json || true
