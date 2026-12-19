#!/bin/bash
# Flash n770OS rootfs.ext4(.gz) onto a Nokia 770 RS-MMC card on macOS
# and verify the written bytes via SHA256 before ejecting.
#
# Usage:
#   sudo ./scripts/flash-sd.sh              # auto-detect 1.0 GB FDisk RS-MMC
#   sudo ./scripts/flash-sd.sh /dev/disk4   # specify disk manually (never disk0)

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IMG="$REPO_DIR/dist/rootfs.ext4"
IMG_GZ="$REPO_DIR/dist/rootfs.ext4.gz"

if [ ! -f "$IMG" ] || { [ -f "$IMG_GZ" ] && [ "$IMG_GZ" -nt "$IMG" ]; }; then
  if [ -f "$IMG_GZ" ]; then
    echo "Decompressing $IMG_GZ -> $IMG..."
    gzip -dkf "$IMG_GZ"
  else
    echo "ERROR: Neither $IMG nor $IMG_GZ found!"
    exit 1
  fi
fi

if [ -n "${1:-}" ]; then
  DISK="$1"
else
  DISK="$(diskutil list physical | awk '
    /^\/dev\/disk[1-9]/ { cur=$1 }
    /FDisk_partition_scheme/ && /1\.0 GB/ { print cur; exit }
  ')"
fi

if [ -z "$DISK" ] || [ "$DISK" = "/dev/disk0" ]; then
  echo "ERROR: Could not safely identify RS-MMC card (refusing /dev/disk0)."
  echo "Pass your RS-MMC disk explicitly, e.g.: sudo $0 /dev/disk4"
  echo ""
  diskutil list physical
  exit 1
fi

RAW="$(printf '%s' "$DISK" | sed 's|^/dev/disk|/dev/rdisk|')s1"
SIZE_MB=$(( ($(stat -f %z "$IMG") + 1048575) / 1048576 ))
EXP="$(shasum -a 256 "$IMG" | awk '{print $1}')"

echo "Target : $DISK ($RAW)"
echo "Image  : $IMG (${SIZE_MB} MiB)"
echo "Expect : $EXP"

diskutil unmountDisk "$DISK"
dd if="$IMG" of="$RAW" bs=1m status=progress
sync

echo "Verifying SHA256 directly from card..."
GOT="$(dd if="$RAW" bs=1m count="$SIZE_MB" 2>/dev/null | shasum -a 256 | awk '{print $1}')"
echo "Card   : $GOT"

if [ "$GOT" != "$EXP" ]; then
  echo "ERROR: SHA256 MISMATCH! Card write corrupted — do not eject yet, retry!"
  exit 1
fi

echo "VERIFIED OK!"
diskutil eject "$DISK"
