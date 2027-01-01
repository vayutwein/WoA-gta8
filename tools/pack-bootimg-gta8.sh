#!/bin/bash
# pack-bootimg-gta8.sh - pack the gta8 UEFI (BootShim + FD) into a
# Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8) boot.img.
#
# Layout matches what Samsung LK on gta8 expects (see pmOS deviceinfo):
#   header v2, pagesize 2048, base 0
#   kernel_offset  0x00008000
#   ramdisk_offset 0x05400000
#   tags_offset    0x00000100
#   dtb_offset     0x01f00000
#   partition_size 64 MiB with AVB hash footer (algorithm NONE, vbmeta disabled)
#
# Usage: tools/pack-bootimg-gta8.sh [KERNEL] [DTB] [OUTPUT]
#   KERNEL default: workspace/uefi-gta8-kernel
#   DTB    default: Platform/Samsung/ums512/FdtBlob_compat/gta8.dtb
#   OUTPUT default: images/boot-gta8.img
#
# Environment:
#   AVBTOOL  path to avbtool.py (default: search tools/, ~/tools/avb/)
#   SKIP_AVB 1 to skip the AVB hash footer (for inspection only)
set -euo pipefail

ROOTDIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOTDIR"

KERNEL="${1:-$ROOTDIR/workspace/uefi-gta8-kernel}"
DTB="${2:-$ROOTDIR/Platform/Samsung/ums512/FdtBlob_compat/gta8.dtb}"
OUTPUT="${3:-$ROOTDIR/images/boot-gta8.img}"
PARTITION_SIZE=67108864   # 64 MiB, /dev/disk/by-partlabel/boot

[ -f "$KERNEL" ] || { echo "kernel not found: $KERNEL" >&2; exit 1; }
[ -f "$DTB" ]    || { echo "dtb not found: $DTB" >&2; exit 1; }

if [ -z "${AVBTOOL:-}" ]; then
	for c in "$ROOTDIR/tools/avbtool.py" "$HOME/tools/avb/avbtool.py"; do
		[ -f "$c" ] && { AVBTOOL="$c"; break; }
	done
fi
if [ "${SKIP_AVB:-0}" != "1" ] && [ -z "${AVBTOOL:-}" ]; then
	echo "avbtool.py not found; set AVBTOOL=/path/to/avbtool.py" >&2
	exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
# 1-byte dummy ramdisk (same convention as build.sh's `echo > ramdisk`):
# header v2 gets a non-zero ramdisk_load_address (0x05400000) and LK always
# has a valid ramdisk buffer, without touching the kernel/dtb area.
printf '\0' > "$WORK/empty-ramdisk"

echo "== mkbootimg (header v2, pagesize 2048)"
python3 "$ROOTDIR/tools/mkbootimg.py" \
	--header_version 2 \
	--os_version 12.0.0 --os_patch_level 2099-12 \
	--kernel "$KERNEL" \
	--ramdisk "$WORK/empty-ramdisk" \
	--dtb "$DTB" \
	--pagesize 2048 --base 0 \
	--kernel_offset 0x00008000 \
	--ramdisk_offset 0x05400000 \
	--tags_offset 0x00000100 \
	--dtb_offset 0x01f00000 \
	-o "$WORK/boot.img"

if [ "${SKIP_AVB:-0}" != "1" ]; then
	echo "== avbtool add_hash_footer (partition_size=$PARTITION_SIZE, algorithm NONE)"
	python3 "$AVBTOOL" add_hash_footer \
		--image "$WORK/boot.img" \
		--partition_name boot \
		--partition_size "$PARTITION_SIZE" \
		--algorithm NONE
fi

mkdir -p "$(dirname "$OUTPUT")"
mv "$WORK/boot.img" "$OUTPUT"
ls -l "$OUTPUT"
echo "OK: $OUTPUT"
