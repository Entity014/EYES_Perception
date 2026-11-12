#!/bin/sh
# Write the Luckfox Pico Mini A SD image (the per-partition .img files) to a card in a USB reader,
# with the rootfs partition grown to fill the card (the stock image fixes it at 6 GB).
# Offsets are the sector numbers from the image's sd_update.txt (512-byte sectors).
#
# usage: sudo sh flash-sd.sh [--env-only] /dev/sdX /path/to/Luckfox_Pico_Mini_MicroSD_250607
#   (default)   ERASES the card and writes every partition image.
#   --env-only  rewrites only the 32 KiB U-Boot environment (the partition table) on a card that
#               already holds this image. Nothing else on the card changes, so a deployed camd,
#               rkipc.ini and recordings survive; the board grows the filesystem at its next boot.
# ROOTFS_SIZE=58G overrides the automatic size (card size - 0.8 GiB for the boot area - 256 MiB spare).
set -eu

env_only=0
if [ "${1:-}" = --env-only ]; then env_only=1; shift; fi
dev=${1:?usage: flash-sd.sh [--env-only] /dev/sdX IMAGE_DIR}
img=${2:?usage: flash-sd.sh [--env-only] /dev/sdX IMAGE_DIR}
name=$(basename "$dev")
here=$(cd "$(dirname "$0")" && pwd)

# Refuse anything that is not a removable USB disk, so a typo cannot wipe the PC's own drive.
[ -b "$dev" ] || { echo "$dev is not a block device"; exit 1; }
[ "$(cat /sys/block/$name/removable 2>/dev/null)" = 1 ] || { echo "$dev is not removable; refusing"; exit 1; }
udevadm info --query=property --name="$dev" | grep -q '^ID_BUS=usb$' || { echo "$dev is not on USB; refusing"; exit 1; }
for f in env idblock uboot boot oem userdata rootfs; do
    [ -f "$img/$f.img" ] || { echo "missing $img/$f.img"; exit 1; }
done

# rootfs starts at sector 0x190640 (sd_update.txt). Leave 256 MiB spare at the end of the card.
card_bytes=$(($(cat /sys/block/$name/size) * 512))
start_bytes=$((0x190640 * 512))
auto_gib=$(((card_bytes - start_bytes - 268435456) / 1073741824))
[ $auto_gib -ge 6 ] || auto_gib=6
rootfs=${ROOTFS_SIZE:-${auto_gib}G}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
python3 "$here/make-env.py" "$img/env.img" "$rootfs" "$tmp/env.img" >/dev/null

echo "Card: $dev, $((card_bytes / 1000000000)) GB ($(cat /sys/block/$name/device/model 2>/dev/null | tr -s ' '))."
echo "New partition table: rootfs = $rootfs (the stock image has 6G)."
if [ $env_only = 1 ]; then
    # The card must already hold a Luckfox image: its env must parse and end in '(rootfs)'.
    dd if="$dev" of="$tmp/card-env.img" bs=512 count=64 status=none
    python3 "$here/make-env.py" "$tmp/card-env.img" 6G /dev/null >/dev/null 2>&1 ||
        { echo "$dev does not hold a Luckfox image (no valid env at sector 0). Run without --env-only."; exit 1; }
    echo "Mode: --env-only. Only the 32 KiB environment at sector 0 is rewritten."
else
    echo "Mode: full. This ERASES the card."
    lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$dev"
fi
printf 'Type YES to continue: '
read -r answer
[ "$answer" = YES ] || { echo "aborted"; exit 1; }

# Unmount every partition of the card (the desktop auto-mounts them).
for p in $(lsblk -nrpo NAME "$dev" | tail -n +2); do
    umount "$p" 2>/dev/null || true
done

src() { if [ "$1" = env ]; then echo "$tmp/env.img"; else echo "$img/$1.img"; fi; }
write() {   # write IMAGE at SECTOR
    echo "writing $1.img at sector $2"
    dd if="$(src "$1")" of="$dev" bs=512 seek=$(($2)) conv=fsync status=none
}

if [ $env_only = 1 ]; then
    list="env:0x0"
    write env 0x0
else
    # Clear the old partition table so the desktop does not mount stale partitions afterwards.
    wipefs -a "$dev" >/dev/null
    list="env:0x0 idblock:0x40 uboot:0x440 boot:0x640 oem:0x10640 userdata:0x110640 rootfs:0x190640"
    write env      0x0
    write idblock  0x40
    write uboot    0x440
    write boot     0x640
    write oem      0x10640
    write userdata 0x110640
    write rootfs   0x190640
fi
sync
blockdev --flushbufs "$dev"            # drop cached blocks so the check below reads the card itself
echo 3 > /proc/sys/vm/drop_caches

# Read back each image and compare, so a fake or failing card is caught here, not on the board.
bad=0
for pair in $list; do
    f=${pair%%:*}; s=$((${pair#*:}))
    n=$(stat -c %s "$(src "$f")")
    if cmp -n "$n" "$(src "$f")" "$dev" -i 0:$((s * 512)) >/dev/null; then
        echo "verify $f.img: ok"
    else
        echo "verify $f.img: MISMATCH"; bad=1
    fi
done
[ $bad = 0 ] && echo "Done. Put the card in the board and power it on." || { echo "Verification FAILED: do not use this card."; exit 1; }
