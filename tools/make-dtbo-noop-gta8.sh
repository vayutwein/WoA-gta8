#!/bin/bash
# make-dtbo-noop-gta8.sh - build the no-op dtbo image for Samsung Galaxy
# Tab A8 10.5 (SM-X200 / gta8 / UMS512).
#
# LK merges the dtbo entry with board_id 0x1100; the stock Android overlay
# corrupts a mainline/UEFI DT, so this empty overlay must be flashed to the
# dtbo partition (mmcblk0p39, 8 MiB).
#
# Usage: tools/make-dtbo-noop-gta8.sh [OUTPUT]
#   OUTPUT default: images/dtbo-noop.img
#
# Environment:
#   AVBTOOL  path to avbtool.py (default: search tools/, ~/tools/avb/)
set -euo pipefail

ROOTDIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOTDIR"

OUT="${1:-$ROOTDIR/images/dtbo-noop.img}"
DTS="$ROOTDIR/tools/dtbo-noop.dts"
PARTITION_SIZE=8388608   # 8 MiB, /dev/disk/by-partlabel/dtbo
# Fixed salt keeps the image reproducible.
SALT=a087e9a3effdab5240800ccfa64a5043de5b89479875b1c1f145ddbf294d822b

if [ -z "${AVBTOOL:-}" ]; then
	for c in "$ROOTDIR/tools/avbtool.py" "$HOME/tools/avb/avbtool.py"; do
		[ -f "$c" ] && { AVBTOOL="$c"; break; }
	done
fi
[ -n "${AVBTOOL:-}" ] || { echo "avbtool.py not found; set AVBTOOL=/path/to/avbtool.py" >&2; exit 1; }
command -v dtc >/dev/null || { echo "dtc not found (apt install device-tree-compiler)" >&2; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "== dtc: dtbo-noop.dts -> noop.dtb"
dtc -q -I dts -O dtb -o "$WORK/noop.dtb" "$DTS"

echo "== DT table (board_id 0x1100, page_size 2048)"
python3 - "$WORK/noop.dtb" "$WORK/noop.img" <<'PY'
import struct, sys
dtb = open(sys.argv[1], 'rb').read()
page = 2048
header_size = 32
entry_size = 32
dt_offset = header_size + entry_size
total = dt_offset + len(dtb)
# Android DT table header (same layout as AOSP mkdtboimg):
# magic 0xd7b7ab1e, total_size, header_size, dt_entry_size, dt_entry_count,
# dt_entries_offset, page_size, version
hdr = struct.pack('<8I', 0xd7b7ab1e, total, header_size, entry_size, 1,
                  header_size, page, 0)
# dt_size, dt_offset, id, rev, custom[4]
entry = struct.pack('<8I', len(dtb), dt_offset, 0x1100, 0, 0, 0, 0, 0)
open(sys.argv[2], 'wb').write(hdr + entry + dtb)
PY

echo "== avbtool add_hash_footer (partition_size=$PARTITION_SIZE, algorithm NONE)"
python3 "$AVBTOOL" add_hash_footer \
	--image "$WORK/noop.img" \
	--partition_name dtbo \
	--partition_size "$PARTITION_SIZE" \
	--salt "$SALT" \
	--algorithm NONE

mkdir -p "$(dirname "$OUT")"
mv "$WORK/noop.img" "$OUT"
ls -l "$OUT"
sha256sum "$OUT"
echo "OK: $OUT"
