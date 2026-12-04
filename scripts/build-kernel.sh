#!/bin/bash
# Build the guest kernel: x86_64 defconfig + kernel/ublk.config.
# Output: $UB_BUILD/k-ublk.  No root.  Seeds from nano-nvmeof's/nano-blk's
# tree when present so the build is incremental.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
SRC=$UB_BUILD/linux-$KVER
mkdir -p "$UB_BUILD"
if [ ! -e "$SRC" ]; then
  if [ -d "$HOME/nb-build/linux-$KVER" ]; then ln -s "$HOME/nb-build/linux-$KVER" "$SRC"
  else curl -fsSL "https://cdn.kernel.org/pub/linux/kernel/v${KVER%%.*}.x/linux-$KVER.tar.xz" | tar -C "$UB_BUILD" -xJ; fi
fi
OUT=$UB_BUILD/k-ublk
SEED=${SEED:-$HOME/nv-build/k-nvmf}
if [ ! -f "$OUT/.config" ] && [ -f "$SEED/vmlinux" ]; then cp -a "$SEED" "$OUT"; fi
mkdir -p "$OUT"
M="make -C $SRC O=$OUT ARCH=x86_64"
[ -f "$OUT/.config" ] || $M defconfig >/dev/null
(cd "$OUT" && ARCH=x86_64 "$SRC/scripts/kconfig/merge_config.sh" -m -O "$OUT" .config "$HERE/kernel/ublk.config" >/dev/null)
$M olddefconfig >/dev/null
for line in $(grep -hE '^CONFIG_[A-Z0-9_]+=' "$HERE"/kernel/*.config); do
  grep -qx "$line" "$OUT/.config" || [ "${line#*=}" = n ] || echo "config: wanted $line, got: $(grep "^${line%%=*}=" "$OUT/.config" || echo unset)"
done
time $M -j"$(nproc)" bzImage modules   # modules: Module.symvers for nano_blk.ko
echo "built $OUT"
