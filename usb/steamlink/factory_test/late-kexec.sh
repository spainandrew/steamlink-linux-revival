#!/bin/sh
#
# steamlink-linux-revival hand-over (started in the background by run.sh).
#
# Instead of kexec'ing before the Steam UI starts, let the stock firmware
# bring the display up (HDMI mode, scaler, graphics plane), then freeze its
# display process and kexec. The new kernel's steamlink-drm driver takes
# over feeding the graphics plane, so Arch gets a 1280x720 display
# (/dev/dri/card0, /dev/fb0) with page flips and vblank events.
#
#   late-kexec.sh DEVICE     DEVICE: the USB partition run.sh was started from
#
# Runs from /tmp (S01config unmounts the drive once run.sh returns).

DEV=$1
DISK=/mnt/disk
SL=$DISK/boot/steamlink
P=/tmp/slprobe
TLOG=/tmp/late-kexec.log
SETTLE=${SETTLE:-8}

log() { echo "[late $(cut -d' ' -f1 /proc/uptime)s] $*" >> "$TLOG"; }
r32() { "$P" --r32 "$1" | cut -d' ' -f2; }

log "waiting for the Steam UI (device $DEV)"
display=0
for i in $(seq 180); do
	if pidof PE_Single_CPU >/dev/null && pidof shell >/dev/null &&
	   [ $(( 0x$(r32 0xF7D10F00) & 0x200 )) -ne 0 ]; then
		display=1
		break
	fi
	sleep 1
done
if [ $display = 1 ]; then
	log "Steam UI is up, settling for ${SETTLE}s"
	sleep "$SETTLE"
else
	# No HDMI connected, or the UI failed: boot Arch anyway, without a display.
	log "Steam UI did not come up within 180 s; handing over without a display"
fi

grep -q " $DISK " /proc/mounts || mount "$DEV" "$DISK" || { log "mount $DEV failed"; exit 1; }
cat "$TLOG" >> "$SL/boot.log"
: > "$TLOG"
exec >>"$SL/boot.log" 2>&1

echo "--- late hand-over: display state"
"$P" | head -3
"$P" --r32 0xF7B50148
"$P" > "$SL/probe-late.txt" 2>&1

CMDLINE=$(cat "$SL/cmdline.txt")
if [ $display = 1 ]; then
	# The stock kernel's galois_pe reboot notifier zeroes the HDMI TX
	# amplitude settings (VPP HDMI_ctrl) during kexec, which kills the HDMI
	# signal. Pass the current values to steamlink-drm, which writes them
	# back. steamlink.handoff=late makes steamlink-display.service load it.
	HDMI_CTRL="0x$(r32 0xF7F700C0),0x$(r32 0xF7F700C4)"
	CMDLINE="$CMDLINE steamlink.handoff=late steamlink_drm.hdmi_ctrl=$HDMI_CTRL"
fi
echo "kexec cmdline: $CMDLINE"
mount -t proc proc "$DISK/proc"
mount -o rbind /sys "$DISK/sys"
mount -o rbind /dev "$DISK/dev"
insmod "$SL/kexec_load.ko" || echo "insmod kexec_load.ko failed (already loaded?)"
if ! chroot "$DISK" /boot/steamlink/kexec -l /boot/steamlink/zImage \
	--dtb /boot/steamlink/berlin2cd-valve-steamlink.dtb \
	--command-line "$CMDLINE"; then
	echo "kexec -l failed; staying on stock firmware"
	umount -l "$DISK/dev" "$DISK/sys" "$DISK/proc"
	exit 1
fi

# Freeze the Steam UI and the display process (PE_Single_CPU), so the
# picture stays put and nothing reacts to Wi-Fi going away below.
UI=$(pidof shell)
PE=$(pidof PE_Single_CPU)
[ -n "$UI$PE" ] && kill -STOP $UI $PE

# Wi-Fi/Bluetooth: the stock drivers leave the SD8897 running its firmware.
# Mainline mwifiex then skips the firmware download ("WLAN FW already
# running") and times out talking to it, and btmrvl floods the log. Do what
# the stock S10wifi script does to recover the chip: stop the daemons (and
# the wrapper scripts that restart them), unload the drivers, and pulse the
# chip's reset line with /bin/wifi_reset (about 4 s).
echo "--- stopping stock Wi-Fi/Bluetooth"
WRAP=$(pgrep -f '[w]pa_supplicant.sh|[c]onnmand.sh|[b]luetooth.sh')
[ -n "$WRAP" ] && kill -9 $WRAP
killall -9 connmand wpa_supplicant bluetoothd bluealsa 2>/dev/null
hciconfig hci0 down 2>/dev/null
for i in mlan0 uap0 wfd0; do ifconfig $i down 2>/dev/null; done
for m in bt8xxx sd8897 8897mlan; do rmmod $m; done
/bin/wifi_reset
grep -E '^(bt8xxx|sd8897|8897mlan) ' /proc/modules && echo "warning: stock Wi-Fi/BT modules still loaded"

# The stock watchdog daemon runs the DesignWare watchdog at 0xf7e82000 with a
# 4 s timeout, and a DesignWare watchdog can't be stopped once enabled. Kill
# the daemon without letting it close the device, set the longest timeout
# (TORR top = 15: 2^31 cycles, ~21 s) and restart the counter, so the new
# kernel has time to reach dw_wdt, which then keeps it fed (wdt4 in the DT).
WDT=0xF7E82000
killall -9 watchdog
"$P" --w32 0xF7E82004 0xff
"$P" --w32 0xF7E8200C 0x76
echo "watchdog: CR $(r32 $WDT) TORR $(r32 0xF7E82004) CCVR $(r32 0xF7E82008)"

# PE_Single_CPU keeps one command list queued in BCM Q0; wait for it to run
# so the hardware doesn't fetch lists from memory the new kernel will reuse.
i=0
while [ $(( 0x$(r32 0xF7B50148) & 1 )) -eq 0 ] && [ $i -lt 50 ]; do
	usleep 20000
	i=$((i + 1))
done
echo "BCM EMP_STS after freeze: $(r32 0xF7B50148) (waited $i x 20 ms)"
echo "kexec -e"
sync
"$P" --w32 0xF7E8200C 0x76 >/dev/null
chroot "$DISK" /boot/steamlink/kexec -e

echo "kexec -e returned; resuming the stock firmware"
watchdog -t 2 -T 4 /dev/watchdog	# restores the 4 s timeout too
[ -n "$UI$PE" ] && kill -CONT $PE $UI
umount -l "$DISK/dev" "$DISK/sys" "$DISK/proc"
# Bring Wi-Fi/Bluetooth back the way the stock init scripts do.
/etc/init.d/startup/S10wifi
/etc/init.d/startup/S13bluetooth.sh
/etc/init.d/wpa_supplicant.sh </dev/null >/dev/null 2>&1 &
/etc/init.d/connmand.sh </dev/null >/dev/null 2>&1 &
exit 1
