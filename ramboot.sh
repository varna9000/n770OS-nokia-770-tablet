#!/usr/bin/env bash
# Safe, non-destructive RAM-boot script for Nokia 770 over USB via NOLO + 0xFFFF.
# NEVER flashes NAND or touches NOLO.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ZIMAGE="${1:-${SCRIPT_DIR}/dist/zImage}"
CMDLINE="${2:-root=/dev/mmcblk0p1 rootwait rw console=tty0 consoleblank=0 loglevel=4}"
FLASHER="${SCRIPT_DIR}/dist/0xFFFF"
MAX_BYTES=2097152

if [[ ! -x "${FLASHER}" ]]; then
  echo "Error: ${FLASHER} not found or not executable." >&2
  exit 1
fi

if [[ ! -f "${ZIMAGE}" ]]; then
  echo "Error: kernel image ${ZIMAGE} not found." >&2
  exit 1
fi

SIZE=$(stat -f%z "${ZIMAGE}")
if (( SIZE >= MAX_BYTES )); then
  echo "Error: ${ZIMAGE} is ${SIZE} bytes, which exceeds NOLO's 2 MiB (${MAX_BYTES} bytes) limit." >&2
  exit 1
fi

echo "Kernel:  ${ZIMAGE} (${SIZE} bytes < ${MAX_BYTES} bytes)"
echo "Cmdline: ${CMDLINE}"
echo ""
echo "Put the Nokia 770 into NOLO USB mode:"
echo "  1. Power off the tablet completely."
echo "  2. Hold the Home button (center top hardware button) while plugging in USB"
echo "     (or power on while holding Home with USB connected)."
echo "  3. Wait for 0xFFFF to detect the Nokia 770 and load zImage into RAM..."
echo ""

# -l loads into RAM only; -b boots loaded kernel with cmdline (does NOT flash NAND)
exec "${FLASHER}" -m "kernel:${ZIMAGE}" -l -b "${CMDLINE}"
