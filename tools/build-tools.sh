#!/usr/bin/env bash
#
# Build the small ARM programs that go on the USB stick, into out/tools/:
#
#   kexec              kexec-tools, static (runs under the stock firmware)
#   kexec_load.ko      kexec for the stock 3.8 kernel (downloaded, see below)
#   slprobe            register peek/poke helper used by the boot scripts
#   steamlink-kmstest  KMS test pattern (installed in /usr/local/bin)
#
# Called by build-image.sh; can also be run on its own.
# Needs: curl, tar, xz, make, gcc-arm-linux-gnueabihf (with linux-libc-dev
#        for armhf, which provides the DRM headers)
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=$HERE/out/tools
DL=$HERE/out/downloads
CC=${CROSS_COMPILE:-arm-linux-gnueabihf-}gcc
mkdir -p "$OUT" "$DL"

die() { echo "error: $*" >&2; exit 1; }
command -v "$CC" >/dev/null || die "missing $CC (apt install gcc-arm-linux-gnueabihf)"

fetch() {	# fetch URL FILE SHA256
	local url=$1 file=$DL/$2 sum=$3
	if [ ! -s "$file" ]; then
		echo "  downloading $url"
		curl -fsSL --retry 3 -o "$file.part" "$url"
		mv "$file.part" "$file"
	fi
	echo "$sum  $file" | sha256sum -c --quiet - || die "checksum mismatch for $file (delete it to retry)"
}

# kexec-tools, from source. Static, so it doesn't depend on any libc on the
# stick; the stock firmware runs it (inside a chroot of the Arch root).
KEXEC_VER=2.0.32
KEXEC_SHA=8f81422a5fd2362cf6cb001b511e535565ed0f32c2f4451fb5eb68fed6710a5d
if [ ! -x "$OUT/kexec" ]; then
	fetch "https://www.kernel.org/pub/linux/utils/kernel/kexec/kexec-tools-$KEXEC_VER.tar.xz" \
	      "kexec-tools-$KEXEC_VER.tar.xz" "$KEXEC_SHA"
	B=$(mktemp -d)
	tar -xJf "$DL/kexec-tools-$KEXEC_VER.tar.xz" -C "$B"
	echo "  building kexec-tools $KEXEC_VER"
	if ! (cd "$B/kexec-tools-$KEXEC_VER" &&
	      ./configure --host=arm-linux-gnueabihf CC="$CC" LDFLAGS=-static \
			--without-zlib --without-lzma --without-xen &&
	      make -j"$(nproc)") > "$B/build.log" 2>&1; then
		tail -30 "$B/build.log"
		die "kexec-tools build failed"
	fi
	install -m 755 "$B/kexec-tools-$KEXEC_VER/build/sbin/kexec" "$OUT/kexec"
	${CROSS_COMPILE:-arm-linux-gnueabihf-}strip "$OUT/kexec"
	rm -rf "$B"
	echo "  built kexec $KEXEC_VER"
fi

# kexec_load.ko: adds kexec to Valve's stock kernel (3.8.13-mrvl), which
# was built without it. This is the same binary earlier Steam Link Linux
# projects use; its source code hasn't been published, so it is downloaded
# from a pinned commit of github.com/regmibijay/steamlink-archlinux rather
# than kept in this repository. A from-source replacement (built against
# the kernel in Valve's steamlink-sdk) would be welcome.
KLOAD_URL=https://raw.githubusercontent.com/regmibijay/steamlink-archlinux/f908b5373ba0d9dc2890173c5c77c8badee0068d/kexec_load.ko
KLOAD_SHA=b1b8a7964a06d7ebcd45170b6565f6d9e348c5fc885eba3ae7fc818f404b1956
fetch "$KLOAD_URL" kexec_load.ko "$KLOAD_SHA"
install -m 644 "$DL/kexec_load.ko" "$OUT/kexec_load.ko"

# Our own helpers
"$CC" -static -O2 -Wall -o "$OUT/slprobe" "$HERE/tools/slprobe.c"
"$CC" -static -O2 -Wall -o "$OUT/steamlink-kmstest" "$HERE/tools/slkmstest.c"
echo "  built slprobe, steamlink-kmstest"
