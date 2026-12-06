#!/bin/sh
#
# steamlink-linux-revival boot hook.
#
# The stock Valve firmware runs this from /etc/init.d/startup/S01config
# (very early, before the Steam UI starts) when it finds a USB drive with
# /steamlink/factory_test/run.sh on it. The drive is mounted at /mnt/disk.
#
# We record some diagnostics and start late-kexec.sh, which kexecs into the
# mainline kernel on the same drive once the Steam UI is up. Unplug the
# drive to get the stock firmware back; nothing on the device is changed.

DISK=/mnt/disk
SL=$DISK/boot/steamlink
LOG=$SL/boot.log

mkdir -p "$SL"
# Keep the log from growing forever.
[ -f "$LOG" ] && [ "$(wc -c < "$LOG")" -gt 262144 ] && mv "$LOG" "$LOG.old"
exec >>"$LOG" 2>&1
echo "===== steamlink-linux-revival run.sh, stock uptime $(cut -d' ' -f1 /proc/uptime)s ====="

echo "Resetting crash counter"
fts-set steamlink.crashcounter 0

# --- Diagnostics from the stock kernel ------------------------------------
# What state is the HDMI output in right now?
if [ -x "$SL/slprobe" ]; then
	"$SL/slprobe" -v > "$SL/probe-stock.txt" 2>&1
	head -3 "$SL/probe-stock.txt"
fi
{
	echo "--- uname"; uname -a
	echo "--- cmdline"; cat /proc/cmdline
	echo "--- meminfo"; head -3 /proc/meminfo
	echo "--- iomem"; cat /proc/iomem
	echo "--- interrupts"; cat /proc/interrupts
	echo "--- modules"; cat /proc/modules
	echo "--- fb"; ls -l /sys/class/graphics/ 2>&1; cat /proc/fb 2>&1
	echo "--- dmesg (galois/vpp/fastlogo/hdmi)"; dmesg | grep -iE 'galois|vpp|logo|hdmi|avio|disp' | tail -60
} > "$SL/stock-info.txt" 2>&1

# --- Wi-Fi/Bluetooth firmware ----------------------------------------------
# Mainline mwifiex/btmrvl need mrvl/sd8897_uapsta.bin. Arch's linux-firmware
# ships it, but if it's missing, borrow the copy from the stock firmware.
FW=mrvl/sd8897_uapsta.bin
if [ ! -e "$DISK/usr/lib/firmware/$FW" ] && [ ! -e "$DISK/usr/lib/firmware/$FW.zst" ] \
   && [ ! -e "$DISK/usr/lib/firmware/$FW.xz" ] && [ -e "/lib/firmware/$FW" ]; then
	echo "Copying $FW from stock firmware"
	mkdir -p "$DISK/usr/lib/firmware/mrvl"
	cp "/lib/firmware/$FW" "$DISK/usr/lib/firmware/$FW"
fi

# --- Hand over to the new kernel ------------------------------------------
# boot/steamlink/stay_stock on the drive: don't hand over, keep running the
# stock firmware (SSH root/steamlink123). stay_stock.once does it for one boot.
if [ -f "$SL/stay_stock.once" ]; then
	rm -f "$SL/stay_stock.once"
	echo "stay_stock.once: staying on the stock firmware for this boot"
	exit 0
fi
if [ -f "$SL/stay_stock" ]; then
	echo "stay_stock: staying on the stock firmware"
	exit 0
fi

# Let the stock firmware bring up HDMI and the Steam UI (and with it the
# display pipeline), then kexec from the background; Arch's steamlink-drm
# driver keeps the display running. See late-kexec.sh. run.sh has to return
# for the stock boot to continue.
DEV=$(awk -v d="$DISK" '$2 == d { print $1 }' /proc/mounts)
echo "Late hand-over: kexec from the background once the Steam UI is up ($DEV)"
cp "$DISK/steamlink/factory_test/late-kexec.sh" "$SL/slprobe" /tmp/
sh /tmp/late-kexec.sh "$DEV" </dev/null >/dev/null 2>&1 &
exit 0
