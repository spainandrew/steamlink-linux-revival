# Steam Link hardware notes

How the display, HDMI audio and GPU work on the Valve Steam Link (Marvell
Berlin BG2CD, "berlin2cd") after the hand-over from Valve's firmware, and
what was learned getting there. Written for whoever picks this up next.

## The hand-over

Mainline Linux has no driver for the Berlin video pipeline (VPP), and the
HDMI/clock/scaler setup is large and undocumented. Instead of reproducing
it, this project lets Valve's firmware set everything up, then kexecs into
mainline and keeps the display running.

1. The stock firmware runs `/steamlink/factory_test/run.sh` from a USB
   drive very early in boot (`/etc/init.d/startup/S01config`). `run.sh`
   starts `late-kexec.sh` in the background and returns, so the stock boot
   continues.
2. `late-kexec.sh` waits until the Steam UI is up (`PE_Single_CPU` and
   `shell` running, AG dHub 2D busy bit 9 set), then 8 s more, then:
   * reads the HDMI_ctrl registers (see "HDMI" below) and puts them on the
     new kernel's command line with `steamlink.handoff=late`;
   * `kexec -l` (nothing is changed if that fails);
   * freezes `shell` (the UI) and `PE_Single_CPU` with SIGSTOP;
   * stops Wi-Fi/Bluetooth and resets the chip (see "Wi-Fi/Bluetooth");
   * deals with the watchdog (see "Watchdog");
   * waits for BCM Q0 to drain, then `kexec -e`.

   If the UI doesn't come up within 180 s (no HDMI connected, say) it hands
   over anyway, without the display options.
3. In Arch, `steamlink-display.service` (only when the command line has
   `steamlink.handoff=late`) loads `steamlink_drm` and `snd_steamlink_hdmi`
   early in boot. The display driver rebuilds Valve's per-frame command
   lists and keeps the BCM fed, pointing the plane's DMA at whichever
   framebuffer is being shown. Its own lists, a blank frame and the black
   video-plane buffer go in a reserved, unmapped 6 MB region at 0x1FA00000
   (`valve,steamlink-ig-memory` in the device tree); framebuffers are
   contiguous GEM DMA buffers from CMA.

Stock kexec support: Valve's 3.8.13 kernel is built without kexec, so
`kexec_load.ko` adds it as a module. It comes from earlier Steam Link
Linux projects and its source hasn't been published (see the README).

Kernel patches (`kernel/patches/`):

| Patch | What |
|---|---|
| 0001 | Device tree: GPU node, `wdt4`, the reserved display memory |
| 0002 | `etnaviv`: ungate the GPU clocks the stock driver left off |
| 0003 | `steamlink-drm` (`drivers/gpu/drm/tiny/steamlink-drm.c`) |
| 0004 | `snd_steamlink_hdmi` (`sound/arm/steamlink-hdmi.c`) |

## Display (steamlink-drm)

### How the stock firmware drives the IG plane

Captured from DRAM on the running stock firmware (decoded lists in
[`register-dumps/stock-bcm-lists.txt`](register-dumps/stock-bcm-lists.txt)).
Valve's `galois_pe` kernel module only relays; the work is done by the
closed `PE_Single_CPU` process through `/dev/mem`-style shared memory.

* The **BCM** scheduler (AVIO, 0xF7B50000) has command queues. Queue *n* is
  pushed by writing the list's physical address to `n*8` and
  `0x10000000 | bytes` to `n*8 + 4`. A list is pairs of (value, register).
  Q0 is triggered by the CPCB0 vsync. Q13 (0x68) runs immediately.
  `0x144` = queue full status, `0x148` = queue empty status.
* Each frame, a 32-byte **chain** list sits in Q0. At vsync it pushes two
  lists into Q13:
  * **VPP list** (40 B): IG plane loader 0xF7F71000 size `0x050002d0`
    (1280x720), crop `0x02800000`, START, plus two VPP byte registers.
  * **DMA list** (80 B): VPP dHub2D ch0 (main video plane, 720x480 UYVY)
    and **AG dHub2D ch9** (graphics read DMA, 0xF7D10E20): START=0,
    MEM=buffer, DESC=`0x22d01400` (bit 29, 720 lines, stride 5120),
    HDR=`0x00010028` (40 MTUs of 128 B per line), START=1.
* Valve's UI does **not** use the main video plane; it sits underneath,
  black. The IG plane is shown on CPCB0 plane 3 (`CPCB0_PL_EN=0x15`,
  `OO_LAY12=0x31`, `OO_LAY34=0x05`).
* The IG plane is always 1280x720 ARGB8888; FRC2 (VPP byte registers
  0xA00–0xAFF) scales it to whatever HDMI mode the stock UI chose (1080p60
  on the test TV). Changing the HDMI mode from Linux is not supported.
* The graphics-path colour conversion (`CMU_ICSC_P_*`) must be populated;
  the bootloader leaves it zero, which makes every pixel black.

### What steamlink-drm does

* **Feeding the BCM.** A 1 ms hrtimer re-queues the chain list whenever Q0
  is empty.
* **Page flips.** The DMA list is double-buffered: a flip fills in the
  list the chain isn't using, then switches the chain's pointer to it with
  one word write, so the BCM never sees a half-updated list.
* **Vblank.** No interrupt is used: the VPP dHub line (SPI 0) belongs to
  the HDMI audio driver, and the CPCB vsync semaphore (0x13) hasn't been
  tried. Q0 only drains when the vsync runs the queued chain, so each drain
  the timer sees is one vblank. A flip's completion event goes out once
  the chain carrying the new address has run: the one already queued if
  the flip was written while Q0 was still waiting, otherwise the next one.
  Measured: 59.8 fps for a page-flipping GLES client.
* **Alpha.** The IG plane always blends per-pixel alpha over the (black)
  video plane. Tried and ruled out on the hardware: the IG loader format
  register `0xF7F71008` (stock value `0x18`; bits 4:3 select the byte
  order, bits 2:0 the source format: 0 ARGB32, 1 packed 24-bit, 2
  ARGB4444; none ignores alpha), `CPCB0_OO_CTRL` 0x1500 (bit 0 = fixed
  colour output), `CPCB0_EE0_CTRL` 0x1490 (edge enhancement),
  `CPCB0_PL_EN`, `OO_LAY12`, the OSD control at VPP+0x10010, and
  VPP+0x10098/0x100A0. So the driver only offers XRGB8888, and for
  CPU-drawn buffers (dumb buffers never exported to the GPU) writes 0xff
  into the X bytes of the damaged area before showing it. Framebuffers
  have a dirty hook, so fbcon (through fbdev-dma's shadow buffer) and
  DIRTYFB clients report their damage. GPU buffers are left alone: the GPU
  writes opaque alpha itself.
* **Pitch.** The dHub reads 128-byte units, so a framebuffer's pitch and
  start address must be multiples of 128 (dumb buffers are allocated that
  way; 1280×4 = 5120 is).

### HDMI

The stock kernel's `galois_pe` has a reboot notifier (`pe_power_off_hdmi`)
that clears the HDMI TX amplitude fields in HDMI_ctrl (0xF7F700C0/C4) on
kexec, and the TV shows "no signal". `late-kexec.sh` passes the live values
(`steamlink_drm.hdmi_ctrl=0x5b6fcc00,0x06666249` on the test unit) and the
driver writes them back. Expect a second or two of "no signal" during the
hand-over.

## Watchdog

The stock `watchdog -t 2 -T 4` daemon runs the DesignWare watchdog at
0xF7E82000, which can't be stopped once started. Before kexec the script
kills the daemon with SIGKILL (so it can't close the device), sets the
longest timeout (TORR 0xFF, about 20 s) and restarts the counter. The
device tree enables `wdt4` so mainline's `dw_wdt` keeps it fed. Without
this the device reboots into the stock firmware about 4 s after kexec.

## Wi-Fi/Bluetooth

The stock drivers leave the SD8897 running its firmware. Mainline `mwifiex`
then skips the firmware download, times out (`cmd 0xa9`), and has oopsed;
`btmrvl` floods the log. `late-kexec.sh` does what the stock `S10wifi`
script does to recover the chip: kill the daemons and their respawning
wrapper scripts, unload `bt8xxx`/`sd8897`/`8897mlan`, and run the stock
`/bin/wifi_reset` (pulses the chip's reset GPIO through the stock
`/dev/gpio` driver for about 2.5 s; it also resets the Steam Controller
receiver on the internal USB hub). Mainline then loads the firmware fresh.

## HDMI audio (snd_steamlink_hdmi)

Found by reading Valve's GPL `pe_driver.c` (galois_pe) and the SDK's
`SLAudio.h`, then confirmed on the hardware.

* The stock firmware sets up the HDMI transmitter's audio (48 kHz, 2 ch) and
  never stops the DMA: the galois_pe kernel driver feeds **VPP dHub
  channel 7** (`HDMI_R` on BG2CD) one buffer at a time from the VPP dHub
  interrupt (GIC SPI 0, about 125 interrupts/s), sending a zero buffer when
  userspace has nothing queued. The HDMI side survives the kexec, so Linux
  only has to keep that channel fed.
* Samples: S32_LE, interleaved stereo, the 16-bit sample in the top half
  (Valve's mixer output). The stock firmware queues 3072 bytes (384 frames,
  8 ms) per command.
* VPP dHub at 0xF7F40000: HBO SRAM at +0, dHub registers at +0x10000.
  Channel 7's command queue is HBO queue 14, 4 × 8-byte entries at SRAM
  0x8400. An entry is (DMA address, header) with header =
  `BIT(28)` (interrupt) | `BIT(16)` (size in MTUs) | bytes/128.
  Push with HBO FiFoCtl (`0xF7F50400`) PUSH register +0x380 =
  `queue | count << 8`. The producer view at `+queue*4` gives the count
  (bits 15:0) and the write pointer (bits 31:16).
* Completion pushes dHub semaphore 7. SemaHub at 0xF7F50000: per-semaphore
  block at +0x100 + id × 0x14 (CFG +0 holds the depth, INTR[cpu] at
  +4 + cpu × 4, "full" = bit 1), POP +0x384 (`id | delta << 8`), FULL status
  +0x38C (write `1 << id` to clear). The config registers read back as 0.
* Valve's firmware leaves the vsync semaphores (e.g. 0x13, CPCB0) enabled.
  Nothing handles them after the hand-over, so the driver masks every other
  source on CPU 0 before it requests the IRQ.
* The driver keeps two buffers queued: ALSA periods while a stream runs,
  the zero buffer otherwise. The pointer advances when a period's
  completion interrupt arrives. It exposes `irqs` and `underruns` counters
  in `/sys/module/snd_steamlink_hdmi/parameters/`.
* `/etc/asound.conf` makes the default ALSA device convert to the one
  format the hardware takes and adds a software "Master" volume and dmix.

## GPU (etnaviv)

* Vivante GC1000, revision 0x5015 (date 20110222), registers at 0xF7BC0000
  (size 0x800; reading past it hangs the bus), interrupt GIC SPI 5. Clocks
  are the chip controller's GFX3D core/sys/extra (CLKID_GFX3D_*).
* Valve's `galcore` gates the core through `HI_CLOCK_CONTROL` (0x00070007:
  3D/2D clocks disabled) when idle. Reading identification registers in
  that state hangs the bus, so patch 0002 makes `etnaviv` reload the clock
  control register before identifying the GPU if it finds the clocks
  gated.
* With the device tree node from patch 0001, `etnaviv` loads automatically
  and Mesa's `etnaviv` driver gives GLES 2.0 / GL 2.0. Mesa pairs the
  display device (`card0`) with the render node on its own (kmsro): scanout
  buffers are allocated on `steamlink-drm` and shared with the GPU, so
  full-screen GL runs at 60 fps with no copies.

## Dead ends (so nobody repeats them)

Before the late hand-over, the project kexec'd **early** (from `S01config`,
before the Steam UI) and drove the display with a port of Marvell's GPL
`fastlogo` THINVPP/dHub code from Valve's steamlink-sdk kernel. HDMI, AVPLL
and CPCB timing were inherited from the bootloader's 480p logo output.

* **Main video plane:** static images worked, but changing content
  flickered. The bootloader configures the video path for an interlaced
  source (`VP_DEINT_MODE=0x61`, `VP_FB_CTRL=0x3f`, VP test timing 263/240
  fields, input demux `VRES = height/2 - 1`), and each vsync read the
  buffer from a different offset. Progressive demux, disabling the
  deinterlacer clients, full setup every frame, half-frame DMA and copying
  the stock values for those registers did not fix it.
* **IG plane from scratch:** configuring the loader, FRC2, plane 3, the CMU
  and replaying ~600 stock register values gave a running GFX DMA but a
  black picture (`CPCB_FIFO_UF` at 0xF7F7012C read 5). What was missing
  turned out to be the exact AG dHub DMA parameters in the stock lists
  above; with the stock firmware's setup kept alive, none of it is needed.
* Bugs in the vendor code worth knowing about if you reuse it: it drops
  the one-time setup when BCM Q0 isn't empty at start-up and never
  retries; `THINVPP_CFGQ_Destroy` has a stray `for(...);` that writes one
  entry past the queue; `MV_THINVPP_Stop` waits forever for the ISR; the
  RGB565→YUV table uses `s16` and overflows (white becomes black).
* Kernel config: Arch's armv7h userspace needs `CONFIG_NEON` (systemd dies
  with SIGILL otherwise), and pacman's sandbox needs Landlock.

## Tools

`tools/slprobe.c` (static ARM binary, at `/boot/steamlink/slprobe`; also
runs on the stock firmware):

```
slprobe                  # timing generator mode (480p/720p/1080p)
slprobe --regs           # plane window / front-end summary
slprobe --fld            # sample field status bits
slprobe --vp             # VP misc + FE blocks
slprobe --rb IDX [N]     # VPP byte registers (Marvell maddr.h index)
slprobe --wb IDX VAL     # write one VPP byte register
slprobe --r32 PHYS       # any 32-bit register
slprobe --w32 PHYS VAL
slprobe --dump PHYS LEN  # dump a range (unreadable words as --------)
slprobe --kr VADDR LEN [PGD]   # read kernel virtual memory (walks page tables
slprobe --kv2p VADDR [PGD]     #   via /dev/mem; stock PGD 0x01004000)
```

`tools/slkmstest.c` (installed as `/usr/local/bin/steamlink-kmstest`):
minimal KMS client using raw ioctls. Sets the mode on `/dev/dri/card0`,
draws colour bars with the X byte 0, and moves a white square for N seconds.
Opaque bars and a moving square mean DRM, the alpha fix-up and the IG
plane all work.

`tools/slgltest.c`: page-flipping GLES 2 test through GBM/EGL; prints the
frame rate. Build it on the Steam Link (`pacman -S gcc mesa`; see the
comment at the top).

`tools/slfeed.c`: the userspace proof of concept that came before
steamlink-drm. Runs on the stock firmware (with `PE_Single_CPU` stopped)
and drives the IG plane by feeding BCM Q0 with a copy of the stock chain
list. Test card and page-flip modes.

Stock firmware: SSH as `root`/`steamlink123` (needs `-O` for scp and
`-o HostKeyAlgorithms=+ssh-rsa`).

## Register dumps in `register-dumps/`

Taken on the stock firmware with the Steam UI at 1080p60.

| File | Contents |
|---|---|
| `stock-vpp.txt` | VPP, 0xF7F60000 + 128 KB |
| `stock-dhub.txt` | VPP dHub, 0xF7F40000 + 64 KB |
| `stock-ag.txt` | AG dHub, 0xF7D00000 + 128 KB |
| `stock-chip.txt` | Chip control, 0xF7EA0000 + 1 KB |
| `stock-mode.txt` | `slprobe` timing summary |
| `stock-bcm-lists.txt` | Per-frame BCM command lists (chain, VPP, DMA) and the BCM register block |
