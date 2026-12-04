#!/bin/bash
# Pack the test initramfs:  scripts/mkinitramfs.sh OUT [trace]
# busybox, nano-ublk binaries, fio, perf, nano_blk.ko, guest scripts; with
# "trace" also bpftrace (which drags in LLVM: ~10x the size).
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
OUT=${1:?out}; FLAVOR=${2:-base}
T=$UB_BUILD/tools
R=$(mktemp -d)
trap 'rm -rf "$R"' EXIT
mkdir -p "$R"/{bin,sbin,dev,proc,sys,tmp,mnt,lib,lib64,usr/bin,usr/sbin,etc,run}
cp "$T/busybox" "$R/bin/busybox"
cp "$T"/{nano-ublk,nano-ublk-node,zwriter} "$R/usr/bin/"
# nano_blk.ko is only a perf baseline; CI caches just bzImage and skips it.
[ -f "$UB_BUILD/mod-nano-blk/nano_blk.ko" ] && cp "$UB_BUILD/mod-nano-blk/nano_blk.ko" "$R/lib/"
cp "$HERE/guest/init" "$R/init"
cp "$HERE/guest/tests.sh" "$HERE/guest/lib.sh" "$R/"
cp "$HERE"/guest/*.bt "$R/" 2>/dev/null || true
chmod +x "$R/init" "$R/tests.sh"
LP=$T/root/usr/lib/x86_64-linux-gnu:$T/root/lib/x86_64-linux-gnu:$T/root/usr/lib/x86_64-linux-gnu/ceph
copy_dyn() {   # binary dest
  cp "$1" "$R/$2"
  LD_LIBRARY_PATH=$LP ldd "$1" | awk '/=>/ {print $3} /^\t\// {print $1}' | while read -r lib; do
    [ -f "$lib" ] || continue
    case $lib in */ld-linux*) cp -L "$lib" "$R/lib64/" ;; *) cp -L "$lib" "$R/lib/" ;; esac
  done
  if LD_LIBRARY_PATH=$LP ldd "$1" | grep -q "not found"; then
    echo "missing libraries for $1:" >&2; LD_LIBRARY_PATH=$LP ldd "$1" | grep "not found" >&2; exit 1
  fi
}
copy_dyn "$T/root/usr/bin/fio" usr/bin/fio
[ -x "$T/perf" ] && copy_dyn "$T/perf" usr/bin/perf
if [ "$FLAVOR" = trace ]; then
  copy_dyn "$T/root/usr/bin/bpftrace" usr/bin/bpftrace
  # No BTF (no pahole on the build box), so bpftrace's clang needs the kernel
  # headers: source include/ + arch/x86/include, and the build's generated ones.
  KS=$UB_BUILD/linux-$KVER; KB=$UB_BUILD/k-ublk; H=$R/kheaders
  mkdir -p "$H/arch/x86" "$H/include"
  cp -rL "$KS/include/." "$H/include/"
  cp -rL "$KS/arch/x86/include" "$H/arch/x86/"
  cp -rL "$KB/include/generated" "$H/include/"
  cp -rL "$KB/arch/x86/include/generated" "$H/arch/x86/include/"
fi
(cd "$R" && find . | cpio -o -H newc --quiet | gzip -1) >"$OUT"
echo "initramfs $OUT ($FLAVOR): $(du -h "$OUT" | cut -f1)"
