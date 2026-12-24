# MT7976-SDR

Turn an **AX6000 (MediaTek MT7986A + MT7976)** Wi-Fi router into a self-contained
spectrum analyser. The router's own radio is put into the chip's **ICAP** raw-IQ capture
mode; a tiny native daemon on the router does the FFT and serves a live spectrum +
scrolling-waterfall web page itself.

**Run it with nothing but a browser** — `http://<router-ip>:8074/`. No app on any other
machine, no Python, no LuCI. The firmware images here have the whole thing **baked in and
enabled**: flash (or RAM-boot) and it comes straight up.

![Live 2.4 GHz spectrum and waterfall, served on-device by spectrumd](docs/screenshot-2.4ghz.png)

## What it uses

The AX6000's integrated **MT7986A** 802.11ax MAC + **MT7976** dual-band front end — the
router's normal radio, not any external SDR. `phy2` = 2.4 GHz, `phy3` = 5 GHz, one band at
a time, ~40 MHz wide, in 205 µs ICAP snapshots. While it runs, the box serves no Wi-Fi.

## Get started

See **[INSTALL.md](INSTALL.md)** — which routers it works on, how to flash or RAM-boot, and
how to run. Short version: flash `firmware/…-squashfs-sysupgrade.bin`, open
`http://192.168.1.1:8074/`.

- `firmware/` — flashable OpenWrt images (service baked in), with `SHA256SUMS`.
- `ondevice/` — the same service standalone (binary, UI, driver, init script, and
  `src/spectrumd.c`), to add to a non-kit OpenWrt image.

## Heads-up

- **The firmware boots with passwordless root** (standard for a fresh self-build). Set a
  root password, or keep the unit on a trusted LAN.
- Spectrum mode **replaces normal Wi-Fi**. Use a spare unit;
  `/etc/init.d/spectrumd disable` + reboot restores a normal router.
- Works on MT7986A AX6000 units (JIDU6101/6201/6401/6601/6701/6J01). **Not** the secure-boot
  JIDU6801, **not** the IPQ9574 JIDU6J11.

## Credits

This project is **based on and inspired by [w1700k-sdr](https://github.com/h0m3us3r/w1700k-sdr)
by h0m3us3r** — the web UI, the WebSocket spectrum protocol, and the ICAP capture approach all
come from that work. MT7976-SDR ports it to the MediaTek **MT7986A / MT7976** radio in the
AX6000 and adds a single native on-device daemon (`spectrumd`) so no host application is
needed. All credit for the original design goes to h0m3us3r; please star the upstream repo.

## Licensing

Released under the **[MIT License](LICENSE)** (© 2026 h0m3us3r for the original w1700k-sdr,
© 2026 AKoo7 for this adaptation), which covers the project's own code, the web UI
(`ondevice/web/`), and the scripts and docs. Two bundled components keep their upstream
licenses, **not** MIT:

- `ondevice/mt7915e_shot.ko` — derived from the Linux **mt76** driver, **GPL-2.0**.
- `firmware/*.bin` — **OpenWrt** images, **GPL-2.0 and others**; `firmware/*.manifest` lists
  the packages and INSTALL.md §6 summarises the build.

## Disclaimer

Provided **as-is, for educational and security-research use, with no warranty** (see LICENSE).
Use it only on **hardware you own**. It puts the router's radio into a passive capture mode and
**replaces normal Wi-Fi** while running — do not use it on a device others depend on. You are
responsible for complying with the radio, spectrum-monitoring, and computer-misuse laws that
apply where you are. Flashing custom firmware can brick a device and voids warranties. This
project is **not affiliated with or endorsed by** MediaTek, OpenWrt, or h0m3us3r, or any
router vendor.
