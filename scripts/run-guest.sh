#!/bin/bash
# Boot the guest kernel and run one suite:  scripts/run-guest.sh SUITE [MEM_MB] [SMP]
# Console log: results/raw/<suite>.log.  "NUB {json}" lines -> results/<suite>.jsonl;
# fio JSON blocks are parsed by scripts/parse.py.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
SUITE=${1:?suite}; MEM=${2:-2048}; SMP=${3:-4}
TIMEOUT=${UB_TIMEOUT:-3000}
K=$UB_BUILD/k-ublk/arch/x86/boot/bzImage
FLAVOR=base; [ "$SUITE" = trace ] && FLAVOR=trace
INITRD=$UB_BUILD/initramfs-$FLAVOR.cpio.gz
"$HERE/scripts/mkinitramfs.sh" "$INITRD" "$FLAVOR"
mkdir -p "$HERE/results/raw"
LOG=$HERE/results/raw/$SUITE.log
accel=(-accel tcg)
[ -w /dev/kvm ] && accel=(-enable-kvm -cpu host)
# null_blk: one mq device, no data (memory_backed=0), completes in the submitting
# context (irqmode=0) -- the in-kernel twin of nano-ublk's null backend.
CMD="console=ttyS0 nub.suite=$SUITE panic=-1 loglevel=4 null_blk.nr_devices=1 null_blk.queue_mode=2 \
null_blk.irqmode=0 null_blk.gb=1 null_blk.hw_queue_depth=128 brd.rd_nr=1 brd.rd_size=262144 ${UB_CMDLINE:-}"
echo "booting suite=$SUITE mem=${MEM}M smp=$SMP"
start=$(date +%s)
timeout --foreground "$TIMEOUT" $QEMU_X86 "${accel[@]}" -smp "$SMP" -m "$MEM" -kernel "$K" -append "$CMD" \
  -initrd "$INITRD" -nographic -no-reboot -nic none -monitor none -serial stdio </dev/null >"$LOG" 2>&1 \
  || echo "qemu exit $? (124 = host timeout)"
echo "guest ran $(( $(date +%s) - start )) s"
tr -d '\r' <"$LOG" | grep -o 'NUB {.*' | cut -c5- >"$HERE/results/$SUITE.jsonl" || true
cat "$HERE/results/$SUITE.jsonl"
grep -q '^NUB-END' <(tr -d '\r' <"$LOG") || { echo "guest did not finish (see $LOG)"; exit 1; }
