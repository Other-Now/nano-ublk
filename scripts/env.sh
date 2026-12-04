# Source me. On the dev box QEMU is unpacked from Ubuntu debs (no root);
# on CI it comes from apt and these paths do not exist.
QH_DEPS=${QH_DEPS:-$HOME/qh-deps/root}
if [ -d "$QH_DEPS" ]; then
  export LD_LIBRARY_PATH=$QH_DEPS/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
  export QEMU_X86="$QH_DEPS/usr/bin/qemu-system-x86_64 -L $QH_DEPS/usr/share/qemu -L $QH_DEPS/usr/share/seabios"
else
  export QEMU_X86=qemu-system-x86_64
fi
export UB_BUILD=${UB_BUILD:-$HOME/ub-build}
export KVER=${KVER:-6.18.62}
