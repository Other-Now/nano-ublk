#!/bin/bash
# Build nano_blk.ko (github.com/Other-Now/nano-blk, the blk-mq RAM driver) against
# the guest kernel, as an in-kernel RAM-disk baseline.  NANO_BLK_SRC: a local
# checkout; otherwise it is cloned.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
SRC=${NANO_BLK_SRC:-$UB_BUILD/nano-blk-src}
if [ ! -f "$SRC/nano_blk.c" ]; then git clone -q --depth 1 https://github.com/Other-Now/nano-blk "$SRC"; fi
W=$UB_BUILD/mod-nano-blk
rm -rf "$W" && mkdir -p "$W"
cp "$SRC"/nano_blk.c "$SRC"/nano_blk_test.c "$SRC"/Makefile "$W"/
make -C "$W" KDIR="$UB_BUILD/k-ublk" >/dev/null
make -C "$UB_BUILD/linux-$KVER" O="$UB_BUILD/k-ublk" -s kernelrelease
ls -l "$W/nano_blk.ko"
