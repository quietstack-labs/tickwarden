#!/bin/bash
# Boot the TickWarden QNX 8.0 image in QEMU with user-mode networking
# (no bridge or root needed). Host ports:
#   127.0.0.1:7777 -> twbridge on the target (dashboard feed)
#   127.0.0.1:4444 -> target serial console (e.g. `nc 127.0.0.1 4444`)
# Pass --console to put the serial console on this terminal instead.
set -euo pipefail
VM="${1:-$HOME/tickwarden-vm}"
[ "${1:-}" = "--console" ] && VM="$HOME/tickwarden-vm"
cd "$VM"
MAC=$(grep '^OPT_MACADDR=' output/options | cut -d"'" -f2 || true)
ACCEL=(-cpu max)
[ -w /dev/kvm ] && ACCEL=(-enable-kvm -cpu host)
SERIAL=(-serial tcp:127.0.0.1:4444,server=on,wait=off)
[[ " $* " == *" --console "* ]] && SERIAL=(-serial mon:stdio)

exec qemu-system-x86_64 -name tickwarden -smp 4 "${ACCEL[@]}" -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:7777-:7777 \
  -device virtio-net-pci,netdev=net0,mac="${MAC:-52:54:00:7e:57:01}" \
  -kernel output/ifs.bin -display none "${SERIAL[@]}" \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0
