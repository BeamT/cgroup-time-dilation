#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Builds the module against one kernel, boots that kernel in a throwaway QEMU
# VM and runs dilation_test.c inside it. The host's own kernel is never touched.
#
#   tests/vm/run.sh <vmlinuz> <kernel headers directory>
#   tests/vm/run.sh /boot/vmlinuz-$(uname -r) /lib/modules/$(uname -r)/build
#
# Needs gcc, make, cpio, busybox (static) and qemu-system-x86_64. Uses KVM when
# /dev/kvm is usable and falls back to emulation, which is slower but passes
# the same checks.
set -euo pipefail

vmlinuz="$(readlink -f "$1")"
kdir="$(readlink -f "$2")"
here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cp "$here"/../../kernel/{time_dilation.c,Makefile} "$work/"
make -s -C "$work" KDIR="$kdir"

root="$work/root"
mkdir -p "$root"/{bin,dev,proc,sys}
cp "$(command -v busybox)" "$root/bin/busybox"
cp "$work/time_dilation.ko" "$root/"
gcc -O2 -Wall -static -pthread -o "$root/dilation_test" "$here/dilation_test.c"
cp "$here/init" "$root/init"
chmod +x "$root/init"
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -1) >"$work/initramfs.gz"

accel=(-accel tcg,thread=multi -cpu max)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    accel=(-accel kvm -cpu host)
fi

# clocksource=tsc: the scaled vDSO clock needs the TSC, and an emulated machine
# does not always pick it by itself.
timeout "${VM_TIMEOUT:-300}" qemu-system-x86_64 "${accel[@]}" -smp 4 -m 1024 \
    -kernel "$vmlinuz" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 quiet panic=-1 tsc=reliable clocksource=tsc" \
    -nographic -no-reboot -nic none </dev/null | tee "$work/log"

grep -q '^VM-TEST-RESULT 0' "$work/log"
