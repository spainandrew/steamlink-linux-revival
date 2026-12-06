#!/usr/bin/env bash
#
# Build the Steam Link kernel: mainline stable (kernel/VERSION) plus
# kernel/patches/*.patch, with kernel/config. Results go to out/kernel/:
#
#   zImage, berlin2cd-valve-steamlink.dtb, modules-<release>.tar.zst,
#   KERNELRELEASE
#
#   ./build-kernel.sh                 # the version in kernel/VERSION
#   ./build-kernel.sh v7.3.8          # try another stable tag
#   ./build-kernel.sh --menuconfig    # change the config (saved to kernel/config)
#
# The source is cloned once into out/src/linux-<tag> (about 250 MB) and
# reused. Takes 10-30 minutes on a typical PC.
#
# Needs (Debian/Ubuntu/WSL): git build-essential gcc-arm-linux-gnueabihf bc bison flex
#                            libssl-dev zstd
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
MENU=0
TAG=
for a in "$@"; do
	case $a in
	--menuconfig) MENU=1 ;;
	-h|--help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) TAG=$a ;;
	esac
done
TAG=${TAG:-$(cat "$HERE/kernel/VERSION")}
SRC=${KSRC:-$HERE/out/src/linux-$TAG}
OUT=$HERE/out/kernel
export ARCH=arm CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
# Don't embed the builder's user and host name in the kernel version string.
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-builder}
export KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-steamlink-linux-revival}

die() { echo "error: $*" >&2; exit 1; }
for t in git make gcc bc bison flex zstd "${CROSS_COMPILE}gcc"; do
	command -v "$t" >/dev/null || die "missing '$t' (see the Needs: line at the top of this script)"
done

if [ ! -d "$SRC" ]; then
	echo "Cloning Linux $TAG"
	mkdir -p "$(dirname "$SRC")"
	rm -rf "$SRC.part"
	git clone --depth 1 --branch "$TAG" \
		https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git "$SRC.part"
	echo "Applying kernel/patches"
	git -C "$SRC.part" apply "$HERE"/kernel/patches/*.patch
	mv "$SRC.part" "$SRC"
fi

cp "$HERE/kernel/config" "$SRC/.config"
make -C "$SRC" olddefconfig >/dev/null
if [ $MENU = 1 ]; then
	make -C "$SRC" menuconfig
	cp "$SRC/.config" "$HERE/kernel/config"
	echo "Saved kernel/config"
fi

mkdir -p "$OUT"
LOG=$HERE/out/kernel-build.log
echo "Building Linux $TAG (log: out/kernel-build.log)"
make -C "$SRC" LOCALVERSION= -j"$(nproc)" zImage modules synaptics/berlin2cd-valve-steamlink.dtb \
	> "$LOG" 2>&1 || { tail -30 "$LOG"; die "kernel build failed"; }

KREL=$(make -s -C "$SRC" LOCALVERSION= kernelrelease)
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
make -C "$SRC" LOCALVERSION= INSTALL_MOD_PATH="$STAGE" INSTALL_MOD_STRIP=1 modules_install >/dev/null
rm -f "$STAGE/lib/modules/$KREL/build" "$STAGE/lib/modules/$KREL/source"

rm -f "$OUT"/zImage "$OUT"/*.dtb "$OUT"/modules-*.tar.zst
cp "$SRC/arch/arm/boot/zImage" "$OUT/"
cp "$SRC/arch/arm/boot/dts/synaptics/berlin2cd-valve-steamlink.dtb" "$OUT/"
tar -C "$STAGE" --owner=0 --group=0 -cf - lib | zstd -19 -T0 -q -o "$OUT/modules-$KREL.tar.zst"
echo "$KREL" > "$OUT/KERNELRELEASE"
echo "Built $KREL in out/kernel/"
