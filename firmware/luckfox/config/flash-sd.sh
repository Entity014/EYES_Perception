#!/bin/sh
# Write the Luckfox Pico Mini A SD image (the per-partition .img files) to a card in a USB reader.
# ERASES the card. Offsets are the sector numbers from the image's sd_update.txt (512-byte sectors).
#
# usage: sudo sh flash-sd.sh /dev/sdX /path/to/Luckfox_Pico_Mini_MicroSD_250607
set -eu

dev=${1:?usage: flash-sd.sh /dev/sdX IMAGE_DIR}
img=${2:?usage: flash-sd.sh /dev/sdX IMAGE_DIR}
name=$(basename "$dev")

# Refuse anything that is not a removable USB disk, so a typo cannot wipe the PC's own drive.
[ -b "$dev" ] || { echo "$dev is not a block device"; exit 1; }
[ "$(cat /sys/block/$name/removable 2>/dev/null)" = 1 ] || { echo "$dev is not removable; refusing"; exit 1; }
udevadm info --query=property --name="$dev" | grep -q '^ID_BUS=usb$' || { echo "$dev is not on USB; refusing"; exit 1; }
for f in env idblock uboot boot oem userdata rootfs; do
    [ -f "$img/$f.img" ] || { echo "missing $img/$f.img"; exit 1; }
done

size=$(($(cat /sys/block/$name/size) * 512 / 1000000000))
echo "About to ERASE $dev (${size} GB, $(cat /sys/block/$name/device/model 2>/dev/null | tr -s ' '))."
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$dev"
printf 'Type YES to continue: '
read -r answer
[ "$answer" = YES ] || { echo "aborted"; exit 1; }

# Unmount every partition of the card (the desktop auto-mounts them).
for p in $(lsblk -nrpo NAME "$dev" | tail -n +2); do
    umount "$p" 2>/dev/null || true
done

# Clear the old partition table so the desktop does not mount stale partitions afterwards.
wipefs -a "$dev" >/dev/null

write() {   # write IMAGE at SECTOR
    echo "writing $1.img at sector $2"
    dd if="$img/$1.img" of="$dev" bs=512 seek=$(($2)) conv=fsync status=none
}
write env      0x0
write idblock  0x40
write uboot    0x440
write boot     0x640
write oem      0x10640
write userdata 0x110640
write rootfs   0x190640
sync
blockdev --flushbufs "$dev"            # drop cached blocks so the check below reads the card itself
echo 3 > /proc/sys/vm/drop_caches

# Read back each image and compare, so a fake or failing card is caught here, not on the board.
bad=0
for pair in env:0x0 idblock:0x40 uboot:0x440 boot:0x640 oem:0x10640 userdata:0x110640 rootfs:0x190640; do
    f=${pair%%:*}; s=$((${pair#*:}))
    n=$(stat -c %s "$img/$f.img")
    if cmp -n "$n" "$img/$f.img" "$dev" -i 0:$((s * 512)) >/dev/null; then
        echo "verify $f.img: ok"
    else
        echo "verify $f.img: MISMATCH"; bad=1
    fi
done
[ $bad = 0 ] && echo "Done. Put the card in the board and power it on." || { echo "Verification FAILED: do not use this card."; exit 1; }
