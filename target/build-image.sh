#!/bin/bash
# Build (or rebuild) a QNX 8.0 x86_64 QEMU image that contains TickWarden
# and starts the watchdog + TCP bridge at boot. Linux host (or WSL2).
#
#   source ~/qnx800/qnxsdp-env.sh
#   make                                  # in the repo root
#   target/build-image.sh [vm_dir]        # default: ~/tickwarden-vm
#   target/run-qemu.sh   [vm_dir]
set -euo pipefail
REPO="$(cd "$(dirname "$0")/.." && pwd)"
VM="${1:-$HOME/tickwarden-vm}"
: "${QNX_TARGET:?source qnxsdp-env.sh first}"

mkdir -p "$VM"
cd "$VM"
if [ ! -d local ]; then
    mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=1G \
               --hostname=tickwarden --ssh-ident=none --noprompt
fi
mkdir -p "$VM/stage"
cp "$REPO"/build/x86_64/{tickwardend,ctrl_loop,cpu_hog,twtop,twbridge} "$VM/stage/"
cp "$REPO/target/twdemo.sh" "$VM/stage/twdemo"
: > local/snippets/system_files.custom
for b in tickwardend ctrl_loop cpu_hog twtop twbridge twdemo; do
    echo "[perms=755] bin/$b=$VM/stage/$b" >> local/snippets/system_files.custom
done
cp "$REPO/target/post_start.custom" local/snippets/post_start.custom
mkqnximage --noprompt --build
echo "image ready in $VM/output (run target/run-qemu.sh)"
