#!/bin/bash
# Guest userspace into $UB_BUILD/tools: static busybox, the nano-ublk binaries
# (static), and fio / perf / bpftrace from the Ubuntu archive (dynamic;
# mkinitramfs copies their libraries).  No root: debs are fetched and unpacked.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
T=$UB_BUILD/tools
mkdir -p "$T"
LR=${LIBURING_ROOT:-}
make -C "$HERE" B="$UB_BUILD/out" ${LR:+LIBURING_ROOT=$LR} >/dev/null
cp "$UB_BUILD"/out/{nano-ublk,nano-ublk-node,zwriter} "$T/"

fetch() {   # dest-root pkg...
  local root=$1; shift
  mkdir -p "$T/debs" "$root"
  (cd "$T/debs" && for p in "$@"; do ls ${p%%:*}_*.deb >/dev/null 2>&1 || apt-get download "$p" >/dev/null 2>&1 || echo "no deb: $p" >&2; done
   for p in "$@"; do for d in ${p%%:*}_*.deb; do if [ -f "$d" ]; then dpkg-deb -x "$d" "$root"; fi; done; done)
}
[ -x "$T/root/usr/bin/fio" ] || fetch "$T/root" fio libaio1t64 libnuma1 libibverbs1 librdmacm1t64 libglusterfs0 \
  libgfapi0 libgfrpc0 libgfxdr0 librbd1 librados2 libnl-3-200 libnl-route-3-200 libpmem1 libndctl6 libdaxctl1 \
  libtcmalloc-minimal4t64 libnbd0 libboost-thread1.83.0 libboost-iostreams1.83.0 libboost-program-options1.83.0 \
  libboost-context1.83.0 libboost-coroutine1.83.0 libboost-filesystem1.83.0 liburing2
# perf: Ubuntu's binary is versioned for its own kernel but runs on any.
PERFV=${PERFV:-6.8.0-151}
if [ ! -x "$T/perf" ]; then
  fetch "$T/root" linux-tools-$PERFV libtraceevent1 libdw1t64 libelf1t64 libunwind8 libslang2 libbabeltrace1 \
    libpython3.12t64 libperl5.38t64 libcap2 libzstd1 liblzma5 libnuma1 libopencsd1 libpfm4 libtracefs1 libdebuginfod1t64 \
    libglib2.0-0t64 libbz2-1.0 libssl3t64 libcrypt1 libexpat1 libffi8 libsqlite3-0 libtinfo6 libncursesw6
  cp "$T/root/usr/lib/linux-tools-$PERFV/perf" "$T/perf" || echo "no perf (only the batch suite needs it)" >&2
fi
# bpftrace pulls in LLVM 18 and bcc; it only goes into the "trace" initramfs.
[ -x "$T/root/usr/bin/bpftrace" ] || fetch "$T/root" bpftrace libbpf1 libbpfcc libclang1-18 libllvm18 libclang-cpp18 \
  libedit2 libxml2 libicu74 libz3-4 libbsd0 libmd0 libelf1t64 libdw1t64 zlib1g
if [ ! -x "$T/busybox" ]; then
  if [ -x "$HOME/nv-build/tools/busybox" ]; then cp "$HOME/nv-build/tools/busybox" "$T/busybox"
  else fetch "$T/bb" busybox-static; cp "$T/bb/usr/bin/busybox" "$T/busybox" 2>/dev/null || cp "$T/bb/bin/busybox" "$T/busybox"; fi
fi
ls -la "$T"/{nano-ublk,nano-ublk-node,zwriter,busybox} "$T/root/usr/bin/fio"
