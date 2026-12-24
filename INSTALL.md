# JIDU AX6000 Wi-Fi spectrum SDR — install kit

Turns a Jio **AX6000 (MediaTek MT7986A)** router into a self-contained Wi-Fi spectrum
analyser. The radio's own ICAP block captures raw IQ; a single native daemon on the
router (`spectrumd`) does the FFT and serves a live spectrum + waterfall page itself.

**You run it with nothing but a browser** pointed at `http://<router-ip>:8074/`. No app
on any other machine, no Python, no LuCI. The firmware images here have the whole thing
**baked in and enabled** — flash (or RAM-boot) and it comes straight up; there is no
install step.

The radios are an MT7986A + MT7976 (2.4 GHz + 5 GHz), one channel at a time, ~40 MHz wide,
in 205 µs snapshots — a probe, not a continuous receiver.

> **This replaces the router's normal function.** In spectrum mode the box serves no Wi-Fi
> and is not a working router. Use a spare unit. `/etc/init.d/spectrumd disable` + reboot
> returns it to a normal OpenWrt router.

---

## 1. Which routers this works on

| Model | SoC | Works? | Why |
|---|---|---|---|
| JIDU6101, 6201, 6401, 6601, 6701, 6J01 | MT7986A | **Yes** | AX6000 family, writable U-Boot — boots our OpenWrt from flash |
| **JIDU6801** | MT7986A | **No** | secure boot (fused ROTPK, signed FIP, dm-verity) — needs RAM-handoff, out of scope |
| **JIDU6J11** | IPQ9574 | **No** | different SoC; the driver and firmware here are MediaTek-only |

---

## 2. What's in this kit

```
firmware/   flashable OpenWrt images (MT7986A AX6000), with mt76-test + testmode built in
  openwrt-...-jidu6j01-squashfs-sysupgrade.bin   <- to FLASH (whole family), persistent
  openwrt-...-jidu6j01-initramfs-kernel.bin      <- to RAM-BOOT (no flash) — test first
  jidu6j01.manifest, SHA256SUMS
ondevice/   the same service, standalone — only needed to add it to a NON-kit OpenWrt (§4)
  spectrumd                     native capture + FFT + WebSocket + web server (static aarch64)
  spectrum-up.sh spectrumd.init procd service: enters spectrum mode, serves :8074 at boot
  install-ondevice.sh           one-shot installer, run on the router
  web/  mt7915e_shot.ko  px/     the UI, the patched capture driver, the arm payload
  src/  spectrumd.c shapes.h     source, to rebuild spectrumd
```

**The firmware images already contain this service**, installed at `/root/spectrum` and
enabled at boot (`/etc/init.d/spectrumd`). So for a unit you flash with this kit, you do
**not** run anything from `ondevice/` — that folder is only for putting the service onto some
*other* OpenWrt image you didn't build here (§4).

**Firmware and driver are a matched set.** `mt7915e_shot.ko` is built for kernel **6.18.64**
(`r0-6bd48701`) — exactly what the firmware image ships. Flash this image and the module
loads; flash a different OpenWrt and it won't (vermagic mismatch).

Verify the images before flashing: `cd firmware && shasum -a 256 -c SHA256SUMS`.

---

## 3. Get OpenWrt onto the router

Either RAM-boot it (nothing written — best for a first test) or flash it.

### A. RAM-boot the initramfs — test without touching flash (recommended first)

The `initramfs-kernel` image runs entirely from RAM; flash is never written, so a
**power-cycle returns the unit to exactly what it had before** (stock included). Over the
serial console (**115200 8N1**), interrupt autoboot, put the image on a TFTP server on your
workstation, then in U-Boot:
```
mtkload                       # the bootmenu "Load image" entry; it prompts for TFTP details
# or by hand:
setenv serverip <your-ip>; setenv ipaddr 192.168.1.1
tftpboot 0x46000000 openwrt-...-jidu6j01-initramfs-kernel.bin
bootm 0x46000000
```
It comes up as OpenWrt at **192.168.1.1**, the spectrum service already running — just open
**`http://192.168.1.1:8074/`**. Power-cycle to go back; nothing was written. The `jidu6j01`
image runs on any AX6000 unit in the table.

### B. Flash it (persistent)

If the unit already runs an OpenWrt you can SSH into:
```sh
scp firmware/*-jidu6j01-squashfs-sysupgrade.bin root@<router-ip>:/tmp/
ssh root@<router-ip> 'sysupgrade -n /tmp/*-jidu6j01-squashfs-sysupgrade.bin'
```
`-n` skips the board-name check (these AX6000 boards are hardware-identical; the model will
read "JIDU6J01" regardless — that's only the DTS label). From a **stock** unit, reach U-Boot
over serial and use the recovery menu (`mtkupgrade fw`, or "Start Web failsafe" to upload
from a browser), or RAM-boot §A then run the `sysupgrade` above.

After flashing, the unit boots straight into the spectrum analyser — the service is baked
in and enabled. **Open `http://192.168.1.1:8074/`** and you are done. (SSH is `root@192.168.1.1`,
no root password on this build — **set one**, or keep it on your bench LAN.)

---

## 4. Run it

**If you flashed/RAM-booted a kit image, there is nothing to do** — it is already running.
Open **`http://<router-ip>:8074/`** from any browser on the LAN.

The service comes up **by itself on every boot** (loads the capture driver, enters spectrum
mode, serves the page) with no manual steps. It uses ~16 % of one core and ~2 MB RAM.

*Only* if you want this on some **other** OpenWrt image (not built by this kit — the matched
`mt7915e_shot.ko` must still fit its kernel), install it by hand from `ondevice/`:
```sh
tar -C ondevice -cf - . | ssh root@<router-ip> \
  'rm -rf /tmp/ondev && mkdir -p /tmp/ondev && tar -C /tmp/ondev -xf - && sh /tmp/ondev/install-ondevice.sh'
ssh root@<router-ip> '/etc/init.d/spectrumd start'
```

**What you can do in the page:** four views via *Show* — 2.4 GHz one channel / full band,
5 GHz one channel / full scan; FFT resolution 1024–8192, window, averaging, peak/average,
speed; flatten passband; zoom/pan; double-click to tune. The 5 GHz scan draws the gaps
between UNII bands as no-data.

To return the unit to a normal router: `/etc/init.d/spectrumd disable` then reboot.

---

## 5. Limits

- **Low duty cycle.** One channel shows ~1.5–3 % of the air; the full-band and 5 GHz scans
  far less. A channel that looks quiet may still be busy — the FFT panel shows the live
  coverage figure.
- **Snapshots, not a stream.** 205 µs per shot, so a whole beacon (~2.5 ms) never fits.
- **Tuning snaps to Wi-Fi channels**, not arbitrary frequencies.
- **Full-band colour steps every 20 MHz** are per-section gain differences, not signals.
- The sweep views' internal grid is capped at 8192 bins, so very deep zoom in a 5 GHz scan
  is coarser than a single-channel view.

---

## 6. Rebuilding (only if you change the code)

`spectrumd` is plain userspace — vermagic does not apply. Build it from `ondevice/src/` with
the OpenWrt aarch64 musl toolchain that built the firmware:
```sh
aarch64-openwrt-linux-musl-gcc -O2 -static -idirafter <sysroot>/include -L <sysroot>/lib \
  ondevice/src/spectrumd.c -o ondevice/spectrumd -lpthread -lm
```
`shapes.h` holds the baked passband-flatten curves. The UI under `ondevice/web/` is the
MIT-licensed w1700k-sdr page (its `LICENSE` is beside it), with small JIDU-specific edits.
To rebuild the **firmware** or the **driver**, use an OpenWrt tree with
`CONFIG_PACKAGE_CFG80211_TESTMODE=y` + `CONFIG_PACKAGE_mt76-test=y`, profile
`jiorouter_ax6000-jidu6j01`, plus the `mt76` ICAP + `icap_shot` patches — and rebuild both
together so the kernel version matches.
