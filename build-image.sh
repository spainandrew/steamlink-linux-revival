#!/usr/bin/env bash
#
# Build a bootable Arch Linux ARM USB image for the Valve Steam Link.
#
# Run ./build-kernel.sh first. This script then builds the small helper
# programs (tools/build-tools.sh), downloads Arch Linux ARM (armv7) and
# puts it all into a disk image. It runs as a normal user on Linux or WSL2:
# no loop devices or mounting (uses fakeroot + mke2fs -d). Flash the image
# to a USB stick with Rufus, balenaEtcher, Raspberry Pi Imager or dd.
#
#   ./build-image.sh                       # -> steamlink-linux-revival.img (4 GB)
#   ./build-image.sh -s 7G -o my.img       # bigger image
#   ./build-image.sh -r ArchLinuxARM-armv7-latest.tar.gz   # use a local tarball
#   sudo ./build-image.sh -d /dev/sdX      # write straight to a USB drive
#
# Needs (Debian/Ubuntu/WSL): curl fakeroot libarchive-tools e2fsprogs fdisk
#                            zstd gcc-arm-linux-gnueabihf
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ALARM_URL=${ALARM_URL:-http://os.archlinuxarm.org/os/ArchLinuxARM-armv7-latest.tar.gz}
SIZE=4G
OUT=steamlink-linux-revival.img
ROOTFS_TARBALL=
DEVICE=

usage() { sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

while getopts "s:o:r:d:h" opt; do
	case $opt in
	s) SIZE=$OPTARG ;;
	o) OUT=$OPTARG ;;
	r) ROOTFS_TARBALL=$OPTARG ;;
	d) DEVICE=$OPTARG ;;
	h) usage 0 ;;
	*) usage 1 ;;
	esac
done

die() { echo "error: $*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "missing '$1' (apt install $2)"; }
need curl curl
need fakeroot fakeroot
need mke2fs e2fsprogs
need sfdisk fdisk
need zstd zstd
if command -v bsdtar >/dev/null 2>&1; then TAR=bsdtar; else need tar tar; TAR=tar; fi

K=$HERE/out/kernel
[ -s "$K/KERNELRELEASE" ] || die "no kernel in out/kernel: run ./build-kernel.sh first"
KVER=$(cat "$K/KERNELRELEASE")
for f in zImage berlin2cd-valve-steamlink.dtb "modules-$KVER.tar.zst"; do
	[ -s "$K/$f" ] || die "missing out/kernel/$f: run ./build-kernel.sh again"
done

if [ -n "$DEVICE" ]; then
	[ "$(id -u)" = 0 ] || die "-d needs root (sudo)"
	[ -b "$DEVICE" ] || die "$DEVICE is not a block device"
	case "$DEVICE" in *[0-9]) die "give the whole disk (e.g. /dev/sdb), not a partition";; esac
	lsblk -o NAME,SIZE,MODEL,TRAN,MOUNTPOINTS "$DEVICE" || true
	echo
	read -r -p "EVERYTHING on $DEVICE will be erased. Type 'yes' to continue: " ans
	[ "$ans" = yes ] || die "aborted"
	SIZE=$(( $(blockdev --getsize64 "$DEVICE") - 2 * 1024 * 1024 ))
fi

# Filesystem size: image size minus the 1 MiB partition offset.
to_bytes() { numfmt --from=iec "$1" 2>/dev/null || echo "$1"; }
IMG_BYTES=$(to_bytes "$SIZE")
FS_BYTES=$(( IMG_BYTES - 1024 * 1024 ))
[ "$FS_BYTES" -gt $(( 2 * 1024 * 1024 * 1024 )) ] || die "image size must be more than 2G"

# --- Helper programs ---------------------------------------------------------
echo "[1/5] Building helper programs (tools/build-tools.sh)"
"$HERE/tools/build-tools.sh"
T=$HERE/out/tools
for f in kexec kexec_load.ko slprobe steamlink-kmstest; do
	[ -s "$T/$f" ] || die "missing out/tools/$f"
done

# --- Arch Linux ARM rootfs ---------------------------------------------------
if [ -z "$ROOTFS_TARBALL" ]; then
	mkdir -p "$HERE/out/downloads"
	ROOTFS_TARBALL=$HERE/out/downloads/ArchLinuxARM-armv7-latest.tar.gz
	if [ ! -s "$ROOTFS_TARBALL" ]; then
		echo "[2/5] Downloading $ALARM_URL"
		curl -fL --retry 3 -o "$ROOTFS_TARBALL.part" "$ALARM_URL"
		mv "$ROOTFS_TARBALL.part" "$ROOTFS_TARBALL"
	else
		echo "[2/5] Using cached out/downloads/$(basename "$ROOTFS_TARBALL")"
		echo "      (delete it to download the latest)"
	fi
else
	echo "[2/5] Using $ROOTFS_TARBALL"
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/steamlink-img.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# MBR disk id -> PARTUUID of partition 1 is "<id>-01"
DISKID=$(od -An -N4 -tx4 /dev/urandom | tr -d ' \n')
PARTUUID="$DISKID-01"
# ip=dhcp: the kernel itself asks the router for an address before mounting
# root, so the Steam Link shows up on the network even if Arch fails to start.
# loglevel=4: only kernel warnings and errors on the screen (dmesg has the rest).
CMDLINE="root=PARTUUID=$PARTUUID rootfstype=ext4 rootwait rw console=ttyS0,115200n8 console=tty1 loglevel=4 clk_ignore_unused usbcore.autosuspend=-1 ip=dhcp init=/usr/lib/systemd/systemd"

# --- Assemble the root filesystem inside one fakeroot session ----------------
echo "[3/5] Unpacking rootfs and adding Steam Link files (fakeroot)"
ROOT=$WORK/root
FSIMG=$WORK/rootfs.ext3
mkdir -p "$ROOT"

export ROOT FSIMG FS_BYTES HERE K T KVER CMDLINE PARTUUID TAR ROOTFS_TARBALL
# shellcheck disable=SC2016  # variables are exported and expanded inside fakeroot
fakeroot -- bash -euo pipefail -c '
	if [ "$TAR" = bsdtar ]; then
		bsdtar -xpf "$ROOTFS_TARBALL" -C "$ROOT"
	else
		tar -xpf "$ROOTFS_TARBALL" -C "$ROOT" --warning=no-unknown-keyword
	fi

	# Kernel, DTB and kexec bits live in /boot/steamlink, away from the
	# files pacman manages for the stock linux-armv7 package.
	B=$ROOT/boot/steamlink
	install -d -m 755 "$B"
	install -m 644 "$K/zImage" "$K/berlin2cd-valve-steamlink.dtb" "$T/kexec_load.ko" "$B/"
	install -m 755 "$T/kexec" "$T/slprobe" "$B/"
	echo "$CMDLINE" > "$B/cmdline.txt"

	# Kernel modules (the tarball holds lib/modules/<release>)
	zstd -dc "$K/modules-$KVER.tar.zst" | tar -x -C "$ROOT/usr"
	install -D -m 755 "$T/steamlink-kmstest" "$ROOT/usr/local/bin/steamlink-kmstest"

	# Files the stock firmware looks for on the USB drive
	install -d -m 755 "$ROOT/steamlink/factory_test" "$ROOT/steamlink/config/system"
	install -m 755 "$HERE/usb/steamlink/factory_test/run.sh" \
		"$HERE/usb/steamlink/factory_test/late-kexec.sh" "$ROOT/steamlink/factory_test/"
	echo True > "$ROOT/steamlink/config/system/enable_ssh.txt"

	# Our changes to the Arch userspace. Set modes explicitly: checkouts on
	# Windows/WSL (/mnt/c) make every file 0777, and systemd complains
	# about executable unit files.
	(cd "$HERE/rootfs-overlay" && find . -type f) | while read -r f; do
		case $f in ./usr/local/bin/*) m=755 ;; *) m=644 ;; esac
		install -D -m "$m" "$HERE/rootfs-overlay/$f" "$ROOT/$f"
	done
	# Load steamlink-drm and the HDMI audio driver after the hand-over
	# (late-kexec.sh adds steamlink.handoff=late to the command line).
	install -d "$ROOT/etc/systemd/system/sysinit.target.wants"
	ln -sf ../steamlink-display.service "$ROOT/etc/systemd/system/sysinit.target.wants/"
	echo "PARTUUID=$PARTUUID  /  ext4  defaults,noatime  0 1" >> "$ROOT/etc/fstab"

	# ext3 so the stock 3.8 kernel can mount it to find run.sh.
	mke2fs -q -F -t ext3 -L steamlink -d "$ROOT" "$FSIMG" "$(( FS_BYTES / 1024 ))k"
'

# --- Partition table + filesystem -> disk image ------------------------------
if [ -n "$DEVICE" ]; then
	echo "[4/5] Partitioning $DEVICE"
	TARGET=$DEVICE
	wipefs -a "$DEVICE" >/dev/null
else
	echo "[4/5] Creating $OUT ($SIZE)"
	TARGET=$OUT
	rm -f "$OUT"
	truncate -s "$IMG_BYTES" "$OUT"
fi
printf 'label: dos\nlabel-id: 0x%s\nstart=2048, type=83, bootable\n' "$DISKID" | sfdisk -q "$TARGET"
dd if="$FSIMG" of="$TARGET" bs=1M seek=1 conv=notrunc,sparse status=none
sync

echo "[5/5] Done"
echo
echo "  Kernel:        $KVER"
echo "  Root PARTUUID: $PARTUUID"
if [ -z "$DEVICE" ]; then
	echo "  Image:         $OUT"
	echo
	echo "Flash it to a USB stick (Rufus / balenaEtcher / dd), plug it into the"
	echo "Steam Link and power it on. See README.md for logging in."
fi
