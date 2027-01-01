#!/system/bin/sh
umount /mnt/esp 2>/dev/null
umount /mnt/win 2>/dev/null
echo "before:"
sha256sum /dev/block/mmcblk0p37 | head -c 80
echo
dd if=/tmp/boot-pmos-ums.img of=/dev/block/mmcblk0p37 bs=1M
sync
echo "after:"
sha256sum /dev/block/mmcblk0p37 | head -c 80
echo
