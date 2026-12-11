#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# FreeBSD 14.5 test VM for the Soloist-on-PS5 work (PS5 is FreeBSD-derived).
#   scripts/vm.sh setup   overlay disk + SSH key + cloud-init seed (once)
#   scripts/vm.sh start   boot headless (serial log in $VM/serial.log)
#   scripts/vm.sh ssh [cmd...]
#   scripts/vm.sh stop
# Reachable only from this host: SSH on 127.0.0.1:2222. linux.ko stays unloaded:
# translating Linux binaries is exactly what we have to do ourselves on the PS5.
set -euo pipefail
[ -f "$(dirname "$0")/../.env.local" ] && . "$(dirname "$0")/../.env.local"
VM=${VM:-$HOME/.cache/ps5dev-vm}
BASE=$VM/FreeBSD-14.5-RELEASE-amd64-BASIC-CLOUDINIT-ufs.qcow2
DISK=$VM/disk.qcow2
KEY=$VM/id_ed25519
PORT=2222
SSH=(ssh -F /dev/null -i "$KEY" -p "$PORT" -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile="$VM/known_hosts"
     -o ConnectTimeout=5 freebsd@127.0.0.1)

case ${1:-} in
setup)
  [[ -f $DISK ]] || { qemu-img create -q -f qcow2 -F qcow2 -b "$BASE" "$DISK" 30G; echo "overlay disk: $DISK"; }
  [[ -f $KEY ]] || ssh-keygen -q -t ed25519 -N "" -C "freebsd-vm" -f "$KEY"
  seed=$(mktemp -d)
  printf 'instance-id: ps5dev-2\nlocal-hostname: ps5dev\n' > "$seed/meta-data"
  cat > "$seed/user-data" <<EOF
#cloud-config
ssh_authorized_keys:
  - $(cat "$KEY.pub")
packages:
  - sudo
runcmd:
  - mkdir -p /usr/local/etc/sudoers.d
  - echo 'freebsd ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/freebsd
  - chmod 440 /usr/local/etc/sudoers.d/freebsd
EOF
  genisoimage -quiet -output "$VM/seed.iso" -volid cidata -joliet -rock "$seed/user-data" "$seed/meta-data"
  rm -rf "$seed"
  echo "seed: $VM/seed.iso"
  ;;
start)
  [[ -f $VM/qemu.pid ]] && kill -0 "$(cat "$VM/qemu.pid")" 2>/dev/null && { echo "already running"; exit 0; }
  qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 2048 -name ps5dev \
    -drive file="$DISK",if=virtio,cache=writeback \
    -drive file="$VM/seed.iso",if=virtio,media=cdrom,readonly=on \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$PORT-:22 -device virtio-net-pci,netdev=n0 \
    -display none -serial file:"$VM/serial.log" -monitor unix:"$VM/monitor.sock",server,nowait \
    -daemonize -pidfile "$VM/qemu.pid"
  echo "booting; waiting for SSH..."
  for _ in $(seq 1 60); do "${SSH[@]}" -o BatchMode=yes true 2>/dev/null && { echo "up"; exit 0; }; sleep 3; done
  echo "no SSH yet; see $VM/serial.log"; exit 1
  ;;
ssh) shift; exec "${SSH[@]}" "$@" ;;
fwd)  # scripts/vm.sh fwd PORT [hostaddr]: expose a guest TCP port on this host (pairing tests)
  printf 'hostfwd_add tcp:%s:%s-:%s\n' "${3:-0.0.0.0}" "$2" "$2" | python3 -I -c 'import socket,sys,time;s=socket.socket(socket.AF_UNIX);s.connect(sys.argv[1]);time.sleep(.2);s.recv(4096);s.sendall(sys.stdin.buffer.read());time.sleep(.3);r=s.recv(4096).decode(errors="replace");sys.exit(1 if "rror" in r or "nvalid" in r else 0)' "$VM/monitor.sock" && echo "forwarded ${3:-0.0.0.0}:$2 -> guest:$2" ;;
unfwd)
  printf 'hostfwd_remove tcp:%s:%s\n' "${3:-0.0.0.0}" "$2" | python3 -I -c 'import socket,sys,time;s=socket.socket(socket.AF_UNIX);s.connect(sys.argv[1]);time.sleep(.2);s.recv(4096);s.sendall(sys.stdin.buffer.read());time.sleep(.3);r=s.recv(4096).decode(errors="replace");sys.exit(1 if "rror" in r or "nvalid" in r else 0)' "$VM/monitor.sock" && echo "removed $2" ;;
stop)
  "${SSH[@]}" -o BatchMode=yes 'sudo shutdown -p now || doas shutdown -p now' 2>/dev/null || true
  sleep 5
  [[ -f $VM/qemu.pid ]] && kill "$(cat "$VM/qemu.pid")" 2>/dev/null || true
  rm -f "$VM/qemu.pid"
  ;;
*) sed -n '2,8p' "$0"; exit 1 ;;
esac
