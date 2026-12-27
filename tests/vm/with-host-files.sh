#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Runs one command as root in a throwaway QEMU VM that sees this machine's files
# (changes are kept in memory and thrown away) but runs its own kernel with the
# module loaded. For trying the examples without loading anything on the host.
#
#   tests/vm/with-host-files.sh <vmlinuz> <kernel headers> <modules root> <command...>
#
# <modules root> holds lib/modules/<version>, so it is / for an installed kernel.
set -euo pipefail

vmlinuz="$(readlink -f "$1")"
kdir="$(readlink -f "$2")"
modules_root="$(readlink -f "$3")"
shift 3
here="$(cd "$(dirname "$0")" && pwd)"
version="$(cat "$kdir/include/config/kernel.release")"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cp "$here"/../../kernel/{time_dilation.c,Makefile} "$work/"
make -s -C "$work" KDIR="$kdir" >"$work/make.log" 2>&1 || { cat "$work/make.log"; exit 1; }

root="$work/root"
mkdir -p "$root"/{bin,proc,sys,modules,lower,upper,new}
cp "$(command -v busybox)" "$root/bin/busybox"
cp "$work/time_dilation.ko" "$root/"
# Just enough modules to reach the host's files, in the order they load.
n=100
for name in 9pnet_virtio 9p overlay; do
    modprobe -d "$modules_root" -S "$version" --show-depends "$name" | while read -r what path _; do
        [ "$what" = insmod ] && echo "$path"
    done
done | awk '!seen[$0]++' | while read -r path; do
    n=$((n + 1))
    file="$root/modules/$n-$(basename "${path%.zst}")"
    case "$path" in *.zst) zstd -q -d "$path" -o "$file" ;; *) cp "$path" "$file" ;; esac
done

printf '%q ' "$@" >"$root/command"
echo "cd $(printf '%q' "$PWD") && $(cat "$root/command")" >"$root/command"
echo "$modules_root/lib/modules" >"$root/modules-path"
cat >"$root/init" <<'INIT'
#!/bin/busybox sh
bb=/bin/busybox
$bb mount -t proc proc /proc
$bb mount -t sysfs sysfs /sys
for m in /modules/*.ko; do $bb insmod "$m"; done
$bb mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=262144,cache=loose host /lower
$bb mount -t tmpfs tmpfs /upper
$bb mkdir /upper/data /upper/work
$bb mount -t overlay -o lowerdir=/lower,upperdir=/upper/data,workdir=/upper/work overlay /new
$bb insmod /time_dilation.ko
$bb mkdir -p /new/lib/modules /new/tmp /new/run
$bb mount -t tmpfs tmpfs /new/run
$bb mount -t tmpfs tmpfs /new/tmp
$bb mount -t proc proc /new/proc
$bb mount -t sysfs sysfs /new/sys
$bb mount -t devtmpfs devtmpfs /new/dev
$bb mount -t cgroup2 cgroup2 /new/sys/fs/cgroup
$bb mount -o bind "/new$($bb cat /modules-path)" /new/lib/modules
$bb cp /command /new/run/command
$bb chroot /new /bin/bash -c '
    export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
    for m in tun bridge veth; do modprobe $m; done
    ip link set lo up
    . /run/command
    echo "VM-RESULT $?"'
$bb dmesg | $bb grep -E 'BUG|WARNING|Oops|Call Trace'
$bb poweroff -f
INIT
chmod +x "$root/init"
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -1) >"$work/initramfs.gz"

accel=(-accel tcg,thread=multi -cpu max)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    accel=(-accel kvm -cpu host)
fi
timeout "${VM_TIMEOUT:-900}" qemu-system-x86_64 "${accel[@]}" -smp 4 -m 4096 \
    -kernel "$vmlinuz" -initrd "$work/initramfs.gz" \
    -virtfs local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap \
    -append "console=ttyS0 quiet panic=-1 tsc=reliable clocksource=tsc" \
    -nographic -no-reboot -nic none </dev/null | tee "$work/log"
grep -q '^VM-RESULT 0' "$work/log"
