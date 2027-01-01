#!/bin/bash
# make-pmos-ums-gta8.sh - rebuild images/boot-pmos-ums.img
#
# Takes a postmarketOS/Android-format boot image for gta8 (e.g. the pmOS boot
# image from librehat/gta8-sm-x200-linux or a backup of it), unpacks its
# initramfs, adds hooks/10-ums.sh which exposes the whole eMMC (/dev/mmcblk0)
# as a single-function USB Mass Storage gadget (serial GTA8EMMC0001), and
# repacks it with mkbootimg (header v2) + AVB hash footer for the 64 MiB boot
# partition. The result is a maintenance image only: it replaces UEFI in the
# boot partition and exports the eMMC to the host for partitioning, DISM
# driver install, raw boot flashing and log collection.
#
# Usage: tools/make-pmos-ums-gta8.sh [BASE_BOOT_IMG] [OUTPUT]
#   BASE_BOOT_IMG default: ~/gta8-backup/boot-current.img
#   OUTPUT         default: images/boot-pmos-ums.img
#
# Requirements: WSL/Linux with zstd, cpio, python3, avbtool.py.
# Environment:
#   AVBTOOL  path to avbtool.py (default: search tools/, ~/tools/avb/)
set -euo pipefail

ROOTDIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOTDIR"

SRC="${1:-$HOME/gta8-backup/boot-current.img}"
OUT="${2:-$ROOTDIR/images/boot-pmos-ums.img}"
PARTITION_SIZE=67108864   # 64 MiB, /dev/disk/by-partlabel/boot

[ -f "$SRC" ] || { echo "base boot image not found: $SRC" >&2; exit 1; }
for t in zstd cpio python3; do
	command -v "$t" >/dev/null || { echo "missing tool: $t" >&2; exit 1; }
done
if [ -z "${AVBTOOL:-}" ]; then
	for c in "$ROOTDIR/tools/avbtool.py" "$HOME/tools/avb/avbtool.py"; do
		[ -f "$c" ] && { AVBTOOL="$c"; break; }
	done
fi
[ -n "${AVBTOOL:-}" ] || { echo "avbtool.py not found; set AVBTOOL=/path/to/avbtool.py" >&2; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
ROOT="$WORK/root"
mkdir -p "$ROOT"

echo "== extract base boot image: $SRC"
python3 - "$SRC" "$WORK" <<'PY'
import os, struct, sys
src, out = sys.argv[1], sys.argv[2]
d = open(src, 'rb').read()
magic, ks, ka, rs, ra, ss, sa, tags, page, hv, osv = struct.unpack_from('<8sIIIIIIIIII', d, 0)
assert magic == b'ANDROID!' and hv == 2, 'expected Android boot image header v2'
def align(n):
    return (n + page - 1) // page * page
o = page
ksec = d[o:o + ks]; o += align(ks)
rsec = d[o:o + rs]; o += align(rs)
o += align(ss)  # signature section (empty on gta8)
rec_size = struct.unpack_from('<I', d, 1632)[0]
hdr_size = struct.unpack_from('<I', d, 1644)[0]
dtb_size = struct.unpack_from('<I', d, 1648)[0]
if rec_size:
    o += align(rec_size)
dtbsec = d[o:o + dtb_size]
assert dtbsec[:4] == b'\xd7\xb7\xab\x1e', 'base image dtb is not an Android DT table'
assert rsec[:4] == b'\x28\xb5\x2f\xfd', 'base image ramdisk is not zstd-compressed'
open(os.path.join(out, 'kernel.bin'), 'wb').write(ksec)
open(os.path.join(out, 'ramdisk.zst'), 'wb').write(rsec)
open(os.path.join(out, 'dtb.bin'), 'wb').write(dtbsec)
cmd = d[64:576].split(b'\0', 1)[0].decode('ascii')
toks = [t for t in cmd.split() if t != 'splash']
open(os.path.join(out, 'cmdline.txt'), 'w').write(' '.join(toks))
print('kernel', ks, 'ramdisk', rs, 'dtb', dtb_size, 'page', page)
PY

echo "== unpack initramfs"
(
	cd "$ROOT"
	zstd -dc "$WORK/ramdisk.zst" | cpio -idmu --quiet 2>/dev/null || true
)

echo "== add hooks/10-ums.sh"
mkdir -p "$ROOT/hooks"
cat > "$ROOT/hooks/10-ums.sh" <<'EOS'
#!/bin/sh
# Expose the whole eMMC as a clean single-function USB Mass Storage gadget.
# Runs from pmOS initramfs /hooks before rootfs mount; never returns.
log() { echo "[ums] $*" > /dev/kmsg 2>/dev/null || true; }
log "hook starting"
i=0
while [ ! -b /dev/mmcblk0 ] && [ "$i" -lt 150 ]; do
	sleep 0.2
	i=$((i+1))
done
if [ ! -b /dev/mmcblk0 ]; then
	log "/dev/mmcblk0 not found; block devices:"
	ls -l /dev/mmcblk* /dev/block 2>&1 > /dev/kmsg || true
	sleep 3
	exit 1
fi
log "mmcblk0 found, reconfiguring USB gadget"

CFG=/sys/kernel/config/usb_gadget
# Unbind the default network gadget created in stage 1.
if [ -e "$CFG/g1/UDC" ]; then
	echo "" > "$CFG/g1/UDC" 2>/dev/null || true
fi
# Remove any leftover gadget from an earlier run, if configfs allows.
if [ -d "$CFG/ums" ]; then
	echo "" > "$CFG/ums/UDC" 2>/dev/null || true
	rm -f "$CFG/ums/configs/c.1/mass_storage.0" 2>/dev/null || true
	rmdir "$CFG/ums/functions/mass_storage.0" 2>/dev/null || true
	rmdir "$CFG/ums/configs/c.1/strings/0x409" 2>/dev/null || true
	rmdir "$CFG/ums/configs/c.1" 2>/dev/null || true
	rmdir "$CFG/ums/strings/0x409" 2>/dev/null || true
	rmdir "$CFG/ums" 2>/dev/null || true
fi

U="$CFG/ums"
mkdir -p "$U"
cd "$U" || exit 1
echo 0x05F9 > idVendor
echo 0x1234 > idProduct
echo 0x0200 > bcdUSB
echo 0x0100 > bcdDevice
mkdir -p strings/0x409
echo "Silicium" > strings/0x409/manufacturer
echo "gta8 eMMC" > strings/0x409/product
echo "GTA8EMMC0001" > strings/0x409/serialnumber
mkdir -p configs/c.1/strings/0x409
echo "Mass Storage" > configs/c.1/strings/0x409/configuration
echo 500 > configs/c.1/MaxPower
mkdir -p functions/mass_storage.0
echo /dev/mmcblk0 > functions/mass_storage.0/lun.0/file
echo 0 > functions/mass_storage.0/lun.0/ro
echo 0 > functions/mass_storage.0/lun.0/removable
ln -sf functions/mass_storage.0 configs/c.1/

UDC="$(ls /sys/class/udc 2>/dev/null | head -n1)"
log "binding UDC=$UDC"
echo "$UDC" > UDC
log "ready: /dev/mmcblk0 exposed as USB mass storage"
while true; do sleep 3600; done
EOS
chmod 755 "$ROOT/hooks/10-ums.sh"

echo "== repack initramfs (zstd)"
(
	cd "$ROOT"
	find . -print0 | cpio --null -o -H newc --owner=0:0 2>/dev/null | zstd -T0 -15 -q -o "$WORK/ramdisk-new.zst"
)
ls -l "$WORK/ramdisk-new.zst"

echo "== mkbootimg (header v2, pagesize 2048)"
CMDLINE="$(cat "$WORK/cmdline.txt")"
python3 "$ROOTDIR/tools/mkbootimg.py" \
	--header_version 2 --os_version 12.0.0 --os_patch_level 2099-12 \
	--kernel "$WORK/kernel.bin" \
	--ramdisk "$WORK/ramdisk-new.zst" \
	--dtb "$WORK/dtb.bin" \
	--cmdline "$CMDLINE" \
	--pagesize 2048 --base 0 \
	--kernel_offset 0x00008000 \
	--ramdisk_offset 0x05400000 \
	--tags_offset 0x00000100 \
	--dtb_offset 0x01f00000 \
	-o "$WORK/boot.img"

echo "== avbtool add_hash_footer (partition_size=$PARTITION_SIZE, algorithm NONE)"
python3 "$AVBTOOL" add_hash_footer \
	--image "$WORK/boot.img" \
	--partition_name boot \
	--partition_size "$PARTITION_SIZE" \
	--algorithm NONE

mkdir -p "$(dirname "$OUT")"
mv "$WORK/boot.img" "$OUT"
ls -l "$OUT"
sha256sum "$OUT"
echo "OK: $OUT"
