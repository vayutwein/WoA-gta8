#!/bin/bash
# make-vbmeta-disabled-gta8.sh - build the 4 KiB disabled vbmeta image used on
# Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8) to disable AVB verification
# (avbtool flags=2, no descriptors). Flash to the vbmeta partition
# (mmcblk0p26, 1 MiB).
#
# Usage: tools/make-vbmeta-disabled-gta8.sh [OUTPUT]
#   OUTPUT default: images/vbmeta-disabled.img
#
# Environment:
#   AVBTOOL  path to avbtool.py (default: search tools/, ~/tools/avb/)
set -euo pipefail

ROOTDIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOTDIR"

OUT="${1:-$ROOTDIR/images/vbmeta-disabled.img}"

if [ -z "${AVBTOOL:-}" ]; then
	for c in "$ROOTDIR/tools/avbtool.py" "$HOME/tools/avb/avbtool.py"; do
		[ -f "$c" ] && { AVBTOOL="$c"; break; }
	done
fi
[ -n "${AVBTOOL:-}" ] || { echo "avbtool.py not found; set AVBTOOL=/path/to/avbtool.py" >&2; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

python3 "$AVBTOOL" make_vbmeta_image \
	--flags 2 \
	--padding_size 4096 \
	--output "$WORK/vbmeta.img"

mkdir -p "$(dirname "$OUT")"
mv "$WORK/vbmeta.img" "$OUT"
ls -l "$OUT"
sha256sum "$OUT"
echo "OK: $OUT"
