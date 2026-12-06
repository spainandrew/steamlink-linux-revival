# steamlink-linux-revival

Run current Arch Linux ARM, on a current mainline kernel, on the original
Valve Steam Link (2015, Marvell Berlin BG2CD), from a USB stick and without
modifying the device. Unlike earlier attempts, you get a working display:
the GPU, Wayland and HDMI audio all work too.

| | |
|---|---|
| Kernel | Linux 7.3.7 (mainline stable) + 4 patches, no initramfs |
| Display | 1280×720 KMS device (`/dev/dri/card0`), zero-copy scanout, page flips on vsync, `/dev/fb0` and text console; scaled by the hardware to the TV's mode |
| GPU | Vivante GC1000 via `etnaviv` + Mesa: OpenGL ES 2.0 / OpenGL 2.0, 60 fps full screen |
| Wayland | Weston (or another KMS/GBM compositor) with GPU compositing |
| Audio | HDMI, ALSA card `SteamLinkHDMI`, 48 kHz stereo |
| Network | Ethernet; Wi-Fi (`mwifiex`) and Bluetooth (`btmrvl`) drivers |
| Input | USB keyboards/mice, Steam Controller (`hid-steam`), Xbox pads (`xpad`) |
| Not done | Changing the HDMI mode from Linux, hardware video decoding, booting without Valve's firmware first |

**Status:** this is a hobby project, shared as is and **not actively
maintained**. It has been tested on one Steam Link. Issues and pull
requests may not get answers, but you're welcome to fork it and carry on;
[`docs/hardware-notes.md`](docs/hardware-notes.md) has everything that was
learned about the hardware.

## How it works

The Steam Link's bootloader only accepts Valve-signed kernels, so the device
always starts Valve's firmware. But that firmware runs
`/steamlink/factory_test/run.sh` from any USB drive plugged in at boot, as
root. This project uses that:

1. `run.sh` starts `late-kexec.sh` in the background and lets the stock
   boot carry on. Valve's software brings up HDMI and the display hardware
   and shows the Steam UI.
2. Once the UI is up, `late-kexec.sh` freezes it, shuts down Wi-Fi and
   resets the chip, then loads `kexec_load.ko` into the stock 3.8 kernel and
   kexecs into the mainline kernel on the USB stick.
3. Arch boots with systemd. The `steamlink-drm` driver (patch 0003) takes
   over the display exactly where Valve's software left it and keeps it
   running; `snd_steamlink_hdmi` (patch 0004) does the same for HDMI audio.

What you see: the Steam logo, the Steam UI for about 10 seconds, a second
or two of "no signal", then Arch's boot messages and a login prompt. About
a minute from power-on. Nothing on the device is changed: **unplug the USB
stick and power-cycle to get the normal Steam Link back.**

## Building

You need a Linux PC, or Windows with WSL2 (`wsl --install -d Ubuntu`), and
a USB stick of 4 GB or more. On Debian/Ubuntu:

```sh
sudo apt install git build-essential gcc-arm-linux-gnueabihf bc bison flex \
     libssl-dev zstd xz-utils curl fakeroot libarchive-tools e2fsprogs fdisk
git clone <this repository> && cd steamlink-linux-revival
./build-kernel.sh     # clone + patch + build Linux (10-30 min, ~2 GB disk)
./build-image.sh      # -> steamlink-linux-revival.img (4 GB)
```

On WSL, clone into the Linux file system (`~`), not `/mnt/c`: it's much
faster and keeps file permissions intact.

* `build-kernel.sh` clones the stable kernel tag in
  [`kernel/VERSION`](kernel/VERSION) into `out/src/`, applies
  [`kernel/patches/`](kernel/patches/), builds with
  [`kernel/config`](kernel/config) and puts the results in `out/kernel/`.
  `./build-kernel.sh --menuconfig` changes the config (saved back to
  `kernel/config`); `./build-kernel.sh v7.3.8` tries a newer tag.
* `build-image.sh` builds the helper programs (`tools/build-tools.sh`:
  kexec-tools from source, `slprobe`, `steamlink-kmstest`), downloads Arch
  Linux ARM (armv7) into `out/downloads/` and builds the disk image as a
  normal user (no loop devices). `-s 15G` makes a bigger image, `-r FILE`
  uses a local Arch tarball. On native Linux,
  `sudo ./build-image.sh -d /dev/sdX` writes straight to a stick (whole
  disk; it asks first).

Flash the `.img` with Rufus, balenaEtcher, Raspberry Pi Imager or `dd`.
Afterwards you can grow the partition to fill a bigger stick (for example
with GParted, or `growpart` + `resize2fs` on another Linux machine).

## First boot

* Plug the stick into the Steam Link, connect HDMI and Ethernet (Wi-Fi
  needs configuring first), then power it on. Don't use the Steam UI while
  it's shown; it gets frozen a few seconds later.
* Log in on the TV with a USB keyboard, or over SSH: find the Steam Link's
  address in your router (the kernel asks for one by itself with
  `ip=dhcp`, so it shows up even if Arch fails to start), then
  `ssh alarm@<address>`, password `alarm`.
* Arch Linux ARM has no `sudo` out of the box: use `su -` (root password
  `root`). **Change both passwords.**
* As root, set up pacman and update:

  ```sh
  pacman-key --init && pacman-key --populate archlinuxarm
  pacman -Syu
  ```

  A full upgrade restarts sshd near the end, so run it on the TV console,
  or under `tmux`/`nohup` over SSH.
* Optional: `pacman -R linux-armv7`. Arch's own kernel isn't used, and
  rebuilding its initramfs makes every upgrade slower.
* Wi-Fi: `pacman -S iwd`; the interface is `mlan0`.

Rebooting from Arch goes back through Valve's firmware and the hand-over
again, so it takes about a minute too.

### Boot options

Files in `/boot/steamlink/` on the stick (the USB drive's only partition):

| File | Effect |
|---|---|
| `cmdline.txt` | Kernel command line for Arch |
| `stay_stock` | Don't hand over: keep running Valve's firmware |
| `stay_stock.once` | The same, for one boot only (deleted when used) |

Without a TV connected the Steam UI never comes up, and Arch starts after
about 3 minutes without a display.

While Valve's firmware is running (before the hand-over, or with
`stay_stock`), its SSH server is on: `root` / `steamlink123` (older
clients need `-o HostKeyAlgorithms=+ssh-rsa`, and `scp -O`).

## Display

* `/dev/dri/card0` has one 1280×720 XRGB8888 output with page flips on
  vsync and vblank events. Framebuffers are scanned out directly, with no
  copying. `/dev/fb0` and the text console sit on top of it.
* The hardware scales 1280×720 to the HDMI mode the Steam UI picked (for
  example 1080p60). The mode can't be changed from Linux; change it in the
  Steam UI's settings (with `stay_stock`) if you need to.
* The hardware always applies per-pixel alpha, so the X byte of XRGB8888
  pixels must be 0xff. GPU rendering does that; for buffers the CPU draws,
  the driver makes the updated area opaque itself.
* Test it as root: `steamlink-kmstest 10` shows colour bars and a moving
  white square for 10 seconds.

## GPU

The Vivante GC1000 is supported by mainline's `etnaviv` and Mesa, which
give OpenGL ES 2.0 and desktop OpenGL 2.0. `etnaviv` loads by itself and
provides `/dev/dri/renderD128`.

* `pacman -S mesa mesa-utils`, then `eglinfo -B -p surfaceless` should
  report `Vivante GC1000 rev 5015`.
* Programs using GBM/EGL on `/dev/dri/card0` (KMS programs, Wayland
  compositors) get GPU rendering with no setup: Mesa pairs the display
  device with the GPU by itself.
* [`tools/slgltest.c`](tools/slgltest.c) is a GBM/EGL test (a spinning
  triangle, with page flips and an fps counter). Build it on the Steam
  Link with `pacman -S gcc pkgconf` and the command at the top of the file.
  It runs at 60 fps.

## Wayland

Weston works with GPU compositing:

```sh
pacman -S weston seatd            # as root
systemctl enable --now seatd
usermod -aG seat alarm            # then log in again
weston                            # as alarm, on the TV console
```

`weston-terminal` and `weston-simple-egl` run in it. Other KMS/GBM
compositors (`cage` for a single full-screen program, `sway`) should work
the same way.

## HDMI audio

Valve's firmware sets up HDMI audio and keeps a DMA channel streaming
silence; after the hand-over `snd_steamlink_hdmi` keeps feeding that
channel from ALSA.

* `pacman -S alsa-utils`, then `speaker-test -c 2 -t sine`. The image adds
  `alarm` to the `audio`, `video` and `render` groups.
* The hardware format is fixed at 48 kHz stereo S32_LE.
  [`/etc/asound.conf`](rootfs-overlay/etc/asound.conf) makes the `default`
  device convert other formats, adds a software `Master` volume and mixes
  several programs (dmix).
* `amixer sset Master 80%` sets the volume. The control appears after the
  first playback.

## Troubleshooting

Every boot writes logs to `/boot/steamlink/` on the stick, which you can
read from any Linux machine (or from Arch itself):

* `boot.log`: what `run.sh` and `late-kexec.sh` did, including the kexec
  command line;
* `probe-stock.txt`, `probe-late.txt`: display state at boot and at the
  hand-over;
* `stock-info.txt`: the stock kernel's memory map, interrupts and display
  messages.

| Problem | What to check |
|---|---|
| Steam Link boots to the normal Steam UI and stays there | The stick isn't seen or `run.sh` didn't run: check `boot.log` exists. Use the stick's only partition, ext3 or ext4 |
| Black screen / "no signal" after the hand-over, but SSH works | `dmesg \| grep steamlink`; `systemctl status steamlink-display`; the `hdmi_ctrl` values in `boot.log` |
| Device reboots into the Steam UI about 4 s after the hand-over | Watchdog: the kernel must have `dw_wdt` and the device tree `wdt4` (both in this repository) |
| No network | Check the router for a DHCP lease, or the TV console |
| No sound | `aplay -l` should list `SteamLinkHDMI`; it only exists after the late hand-over with a TV connected |

Out of options: unplug the stick, power-cycle, and you have a normal Steam
Link again.

## Repository layout

```
build-kernel.sh               build the kernel into out/kernel/
build-image.sh                build the USB image (runs tools/build-tools.sh)
kernel/VERSION, config        kernel tag and full config
kernel/patches/               0001 device tree, 0002 etnaviv clocks,
                              0003 steamlink-drm, 0004 HDMI audio
usb/steamlink/factory_test/   run.sh (run by Valve's firmware), late-kexec.sh
rootfs-overlay/               files added to the Arch root file system
tools/build-tools.sh          kexec-tools, kexec_load.ko, slprobe, steamlink-kmstest
tools/slprobe.c               register read/write/dump tool (also runs on the stock firmware)
tools/slkmstest.c             KMS test client (installed as steamlink-kmstest)
tools/slgltest.c              GPU test client (GBM/EGL/GLES2, build on the device)
tools/slfeed.c                userspace display proof of concept for the stock firmware
docs/hardware-notes.md        how the hardware works, what was tried
docs/register-dumps/          stock register dumps and per-frame display command lists
```

Build output goes to `out/` (ignored by git).

## Open items

Things someone could pick up:

* **`kexec_load.ko` from source.** The module that adds kexec to Valve's
  3.8.13 kernel comes from earlier Steam Link Linux projects; its source has
  never been published. `tools/build-tools.sh` downloads it from a pinned
  commit of regmibijay/steamlink-archlinux and checks its SHA-256. A
  version built from source against the kernel in Valve's steamlink-sdk
  would be better.
* A vsync interrupt for `steamlink-drm` (it polls with a 1 ms timer).
* Upstreaming the device tree and `etnaviv` patches.
* Hardware video decoding (Marvell vMeta) is untouched.

## Credits

* [regmibijay/steamlink-archlinux](https://github.com/regmibijay/steamlink-archlinux)
  and the earlier
  [reddit guide](https://www.reddit.com/r/Steam_Link/comments/fgew5x/running_archlinux_on_steam_link_revisited/):
  the USB `run.sh` + kexec method and `kexec_load.ko`.
* Alexander Monakov: the mainline Berlin BG2CD / Steam Link device tree.
* Valve's [steamlink-sdk](https://github.com/ValveSoftware/steamlink-sdk),
  whose GPL kernel sources (`galois_pe`, Marvell's VPP code) documented much
  of the hardware.
* [Arch Linux ARM](https://archlinuxarm.org/), etnaviv and Mesa.

## License

GPL-2.0 (see [LICENSE](LICENSE)), the same as the Linux kernel the patches
apply to. Not affiliated with or endorsed by Valve.
