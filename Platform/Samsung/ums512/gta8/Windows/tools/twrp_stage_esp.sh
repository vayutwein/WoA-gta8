#!/system/bin/sh
# Stage boot-time diagnostics on the ESP from TWRP.
# Push gta8_diag.ps1 and gta8_run.cmd to /tmp first.
mkdir -p /mnt/esp
mount -t vfat /dev/block/mmcblk0p53 /mnt/esp 2>/dev/null
cp /tmp/gta8_diag.ps1 /mnt/esp/gta8_diag.ps1
cp /tmp/gta8_run.cmd /mnt/esp/gta8_run.cmd
sync
echo "--- esp staged ---"
ls -l /mnt/esp/gta8_run.cmd /mnt/esp/gta8_diag.ps1
sha256sum /mnt/esp/gta8_run.cmd /mnt/esp/gta8_diag.ps1
echo "--- boot p37 current ---"
dd if=/dev/block/mmcblk0p37 bs=1M count=64 2>/dev/null | sha256sum
