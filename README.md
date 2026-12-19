# n770OS — Modern Linux 6.12 + LVGL 9 Firmware for the Nokia 770

A custom, lightweight modern Linux OS stack built from scratch for the **2005 Nokia 770 Internet Tablet (`SU-18`)** — running **Linux 6.12.122 LTS**, **Buildroot (musl)**, **LVGL 9 MicroPython**, **NetSurf 3.10**, **BlueZ 5.79**, and a native **Mastodon client**, all comfortably inside **64 MB of RAM** and a **< 2 MiB kernel image**.

---

## Target Hardware

| Component | Spec |
|---|---|
| Device | Nokia 770 Internet Tablet (`SU-18`, HW rev `1802`) |
| SoC / CPU | TI OMAP 1710 — ARM926EJ-S @ 252 MHz (`ARMv5TE`, soft-float EABI) |
| RAM | 64 MB |
| Display | 800×480 16-bit RGB565 LCD + ADS7846 resistive touchscreen |
| Wireless | Conexant CX3110X 802.11b/g Wi-Fi (`p54spi`) + TI BRF6150 Classic Bluetooth 1.2 (`hci_h4p_n770`) |
| Storage | Internal NAND (`kernel` 2 MiB slot via NOLO 0.9.14) + RS-MMC card (`ext4` rootfs) |
| USB | OMAP UDC gadget (`g_ether` CDC Ethernet for SSH at `192.168.2.15`) |

---

## Screenshots (Real 800×480 Hardware Captures)

| Home Launcher | Mastodon Client |
|---|---|
| ![Home Launcher](mockups/n770_real_home.png) | ![Mastodon Client](mockups/n770_real_mastodon.png) |

| NetSurf Browser & Menu | Terminal & iPhone US Keyboard |
|---|---|
| ![NetSurf Browser](mockups/n770_real_browser.png) | ![Terminal and Keyboard](mockups/n770_real_terminal_kbd.png) |

---

## Highlights & Features

- **Modern Linux 6.12.122 LTS Kernel (`dist/zImage`, `1.84 MB` < 2 MiB NAND limit):**
  - Custom OMAP1 McBSP SPI driver (`patches/spi-omap1-mcbsp.c`) + half-duplex ADS7846 touchscreen patch.
  - PIO RS-MMC fix (`patches/0001-mmc-omap-release-sg_miter-after-pio-xfer.patch`) for reliable RS-MMC rootfs I/O.
  - USB gadget PHY/OTG fixes (`omap_udc` + `g_ether` at `192.168.2.15`).
  - Retu/Tahvo battery monitor, charging status, LCD backlight, and sleep/wake driver (`patches/n770_charger.c`).
  - Ported TI BRF6150 Nokia H4+ Classic Bluetooth driver (`patches/hci_h4p_n770.c`) with BlueZ 5.79.
  - Standalone default boot via `CONFIG_CMDLINE_FORCE=y` (`root=/dev/mmcblk0p1 rootwait rw console=tty0 consoleblank=0 loglevel=4`) without touching NOLO, config, initfs, or stock Maemo.
- **`n770OS` LVGL 9 Desktop Shell (`overlay/root/`):**
  - Pre-compiled MicroPython `.mpy` modules (`-X heapsize=6M`) with JetBrains Mono Nerd Font icons.
  - Home launcher, top status bar (clock, Wi-Fi, Bluetooth, battery/charging), and context-aware hardware bezel buttons (`D-pad`, `Back`, `Menu`, `Home`, `Zoom +/-`, `Power` sleep/wake & long-press poweroff).
  - **Built-in Terminal** with slide-out quick menu and live `Zoom +/-` font sizing.
  - **Wi-Fi Manager** (`wpa_supplicant` + soft on/off toggle safe for CX3110X) & **Classic Bluetooth Manager** (scan, pair, connect, forget via BlueZ).
- **System-Wide iPhone US 4-Row On-Screen Keyboard:**
  - Matching dark flat 4-row iPhone US English layout (`abc` / `SHIFT` / `CAPS` / `123` / `#+=`) across both LVGL apps (`overlay/root/n770_hw.py`) and the NetSurf browser (`patches/netsurf/osk.c`).
- **Native Mastodon Client (`overlay/root/n770_mastodon.py`, `n770_masto_api.py`, `tools/n770_imgfetch.c`):**
  - **Zero-typing 1-click browser OAuth2 sign-in** via a built-in local callback server (`http://<tablet-ip>:8770`).
  - Left navigation sidebar (`+ Toot`, `Home`, `Local`, `Public`, `# Tags` followed hashtags + chip bar, `Notifs`, and `Profile` wall with `Posts` / `With Media` / `Bookmarks`), threads, reply/boost/favorite, and right-edge instant page rail.
  - Lightweight C RGB565 image fetcher/downscaler (`n770-imgfetch`, 18 KB) with `libjpeg` DCT pre-scaling, keep-alive batching, and pre-baked rounded corners.
- **Redesigned NetSurf 3.10 Framebuffer Browser (`patches/netsurf/`):**
  - Flat `n770OS`-styled icon toolbar (`<`, `>`, `↻`, wide rounded URL bar, keyboard icon show/hide toggle, hamburger `☰` menu).
  - Browser menu with `Home Page`, `Set as Home Page`, `Bookmarks`, `Save Bookmark`, `History`, `Images: ON/OFF`, `JS: OFF/ON`, `Reset Zoom 100%`, and `Exit Browser`.
  - Context-aware hardware keys (`D-pad` scrolls page or navigates open menu, `Back` closes menu/keyboard or goes back, `Zoom +/-` scales page, `Home` returns to `n770OS`).
- **Patched `0xFFFF` for Nokia 770 NOLO 0.9.14 (`patches/0xFFFF-nokia770-nolo-0.9.14.patch`):**
  - Restores the legacy Nokia 770 NOLO 0.9.14 flash protocol (USB opcode `68` + 128-byte `"NOLO filler"` + ZLP) so `0xFFFF` v0.10 can both RAM-boot (`-l -b`) and flash the `kernel` NAND partition (`-f -r`).

---

## Quick Start: Flash & Boot in 3 Steps

Everything prebuilt is included in `dist/` (`dist/zImage`, `dist/rootfs.ext4.gz`, `dist/0xFFFF` for macOS arm64, and `dist/SHA256SUMS`).

> **Safety Warning:** Never flash `xloader`, `secondary` (NOLO), `config`, or `initfs`. Only ever touch the `kernel` partition (or use RAM-boot), and **always keep the Nokia AC barrel charger plugged in** while flashing NAND so the tablet cannot brown out mid-write.

### Step 1: Clone & Verify Images

```sh
git clone https://github.com/varna9000/n770OS-nokia-770-tablet.git
cd n770OS-nokia-770-tablet
gzip -dkf dist/rootfs.ext4.gz
shasum -a 256 -c dist/SHA256SUMS   # on Linux: sha256sum -c dist/SHA256SUMS
```

### Step 2: Flash the RS-MMC Card (`rootfs.ext4`)

Your RS-MMC card should have a standard MBR (`FDisk`) partition table with partition 1 (`p1`, at least 128 MB).

**On macOS** (auto-detects a 1.0 GB RS-MMC, or pass `/dev/diskX` explicitly — writes at `bs=1m` and SHA256-verifies directly from the card before ejecting):

```sh
sudo ./scripts/flash-sd.sh
# or specify disk explicitly (NEVER /dev/disk0):
sudo ./scripts/flash-sd.sh /dev/disk4
```

**On Linux** (replace `/dev/sdX1` or `/dev/mmcblk0p1` with your card's partition 1):

```sh
sudo umount /dev/sdX1 || true
sudo dd if=dist/rootfs.ext4 of=/dev/sdX1 bs=1M status=progress conv=fsync
sudo cmp -n "$(stat -c %s dist/rootfs.ext4)" dist/rootfs.ext4 /dev/sdX1 && echo "VERIFIED OK"
```

Insert the RS-MMC card into your Nokia 770.

### Step 3A: Safe RAM-Boot Test (Zero NAND Writes)

Before flashing NAND, always test with RAM-boot first:

**On macOS (Apple Silicon):**

```sh
brew install libusb-compat   # needed once for dist/0xFFFF
./ramboot.sh
```

**On Linux** (build patched `0xFFFF` first — see *Building `0xFFFF` on Linux* below):

```sh
sudo ./0xFFFF -m kernel:dist/zImage -l -b
```

Enter **NOLO Update mode** on the Nokia 770:
1. Power the Nokia 770 completely off (with the AC barrel charger plugged in, unplug AC for 2 seconds if it stays in charging standby).
2. **Hold the Home bezel button** while plugging in USB (and AC power / tapping Power).
3. Keep holding Home ~3 seconds until `0xFFFF` detects `Nokia 770 (Update mode)`, loads `dist/zImage`, and boots straight into `n770OS`.

### Step 3B: Optional — Standalone Default Boot (Flash `kernel` NAND Slot Only)

Once Step 3A boots cleanly and Wi-Fi/Bluetooth/Browser work, you can flash **only** the 2 MiB `kernel` NAND partition so the Nokia 770 boots straight into `n770OS` on power-on without a computer or USB:

```sh
./dist/0xFFFF -m SU-18:1802:6.12.122:kernel:dist/zImage -f -r
```

*(On Linux, run `sudo ./0xFFFF -m SU-18:1802:6.12.122:kernel:dist/zImage -f -r`.)*

Keep the **AC barrel charger plugged in**, enter NOLO Update mode (hold **Home** + connect USB/AC), and wait for:

```text
Flashing image...
Done
Rebooting device...
```

NOLO, `config`, `initfs`, and stock Maemo `rootfs` remain untouched — you can always reflash a stock Nokia 770 kernel later if you want Maemo back.

---

## Building `0xFFFF` (Linux or Intel Mac)

`dist/0xFFFF` is prebuilt for macOS arm64. On Linux or Intel Mac, build `0xFFFF` with our Nokia 770 NOLO 0.9.14 patch:

```sh
git clone https://github.com/pali/0xFFFF.git /tmp/0xFFFF
cd /tmp/0xFFFF
git apply /path/to/n770OS-nokia-770-tablet/patches/0xFFFF-nokia770-nolo-0.9.14.patch
# Linux (Debian/Ubuntu): sudo apt install libusb-dev
make -C src 0xFFFF
```

---

## USB Networking & SSH

When booted into `n770OS` with USB connected (`g_ether` gadget IP `192.168.2.15`):

```sh
# macOS (check interface name with `networksetup -listallhardwareports` — usually en14)
sudo ifconfig en14 192.168.2.1 255.255.255.0 up
ssh root@192.168.2.15   # default password: nokia770
```

> **PIO RS-MMC tip:** Avoid `scp`-ing multi-megabyte files directly onto `/` on the live Nokia 770 — sustained multi-MB PIO writes can wedge the OMAP1 MMC controller. Test binaries in `/tmp/` (`tmpfs` in RAM) and write permanent rootfs updates with `scripts/flash-sd.sh`.

---

## Proprietary Firmware Blobs Notice

> **Important:** The following vendor firmware blobs in `overlay/lib/firmware/` (and inside `dist/rootfs.ext4.gz`) are **proprietary, closed-source binary firmware** required by the Nokia 770's onboard radios. They are included so Wi-Fi and Bluetooth work out of the box, and remain the property of their respective copyright holders (not covered by the open-source license of this repository):
>
> - `overlay/lib/firmware/3826.arm` (plus `3826-2.19.arm`, `3826-22.8.arm`) — Conexant CX3110X / Prism54 SPI Wi-Fi firmware (`p54spi`)
> - `overlay/lib/firmware/brf6150fw.bin` — Texas Instruments BRF6150 Bluetooth 1.2 firmware (`hci_h4p_n770`)
>
> See [overlay/lib/firmware/README.txt](overlay/lib/firmware/README.txt) for details.

---

## Repository Structure

```text
.
├── Dockerfile                              # Ubuntu 24.04 (linux/arm64) cross-compilation container
├── dist/
│   ├── zImage                              # Prebuilt Linux 6.12.122 LTS kernel (1.84 MB < 2 MiB)
│   ├── rootfs.ext4.gz                      # Prebuilt 128 MB ext4 rootfs compressed with gzip (18 MB)
│   ├── 0xFFFF                              # Prebuilt macOS arm64 flasher with NOLO 0.9.14 patch
│   └── SHA256SUMS                          # Checksums for zImage, rootfs.ext4.gz, and rootfs.ext4
├── configs/
│   ├── n770_linux_6.12.config              # Full Linux 6.12.122 kernel .config
│   ├── n770_kernel.fragment                # Kernel config fragment
│   └── n770_buildroot_defconfig            # Buildroot musl + LVGL + NetSurf + BlueZ defconfig
├── patches/
│   ├── 0001..0005-*.patch                  # Linux 6.12 kernel patches (OMAP MMC, USB UDC/OTG, ADS7846)
│   ├── spi-omap1-mcbsp.c                   # OMAP1 McBSP SPI controller driver
│   ├── n770_charger.c                      # Retu/Tahvo battery, charger & backlight driver
│   ├── hci_h4p_n770.{c,h}                  # TI BRF6150 Nokia H4+ Bluetooth driver
│   ├── 0xFFFF-nokia770-nolo-0.9.14.patch   # Nokia 770 NOLO 0.9.14 flash fix for 0xFFFF v0.10
│   └── netsurf/                            # NetSurf 3.10 fbtk UI, OSK, toolbar, menu & hw-key sources
├── overlay/
│   ├── root/                               # n770OS MicroPython UI (launcher, Mastodon, Wi-Fi, BT, OSK)
│   ├── usr/bin/                            # Launcher scripts (n770-netsurf, n770-timesync) & n770-imgfetch
│   ├── etc/                                # Init scripts (S39bluetooth-hw, S99app), tslib, network, BT
│   └── lib/firmware/                       # Proprietary Wi-Fi & BT firmware blobs (see notice above)
├── tools/
│   └── n770_imgfetch.c                     # Lightweight C RGB565 image fetcher/downscaler for Mastodon
├── scripts/
│   └── flash-sd.sh                         # macOS RS-MMC flasher with auto-gunzip + SHA256 verify
├── ramboot.sh                              # Safe non-destructive USB RAM-boot helper via NOLO + 0xFFFF
├── share_internet.sh                       # Optional macOS USB Ethernet internet sharing helper
└── mockups/                                # UI design mockups & HTML previews
```

---

## Building From Source

All ARMv5TE cross-compilation runs inside the Docker builder ([Dockerfile](Dockerfile)):

```sh
docker build -t n770-builder .
docker run -d --name n770-builder -v n770_build:/workspace n770-builder
```

- **Kernel (`zImage`):** Linux 6.12.122 LTS with `patches/0001..0005-*.patch`, `spi-omap1-mcbsp.c`, `n770_charger.c`, `hci_h4p_n770.{c,h}`, and `configs/n770_linux_6.12.config` (must stay strictly `< 2,097,152` bytes).
- **Rootfs (`rootfs.ext4`):** Buildroot (`configs/n770_buildroot_defconfig`) with `overlay/` and pre-compiled MicroPython `.mpy` modules (`mpy-cross`; remove `/root/n770_*.py` in target so `.mpy` bytecode is loaded).
- **NetSurf 3.10:** Copy `patches/netsurf/{gui.c,gui.h,fbtk.h}` and `patches/netsurf/{event.c,fbtk.c,osk.c,text.c,widget.h}` into NetSurf's `frontends/framebuffer/` and build `TARGET=framebuffer`.
- **Image Fetcher:** Cross-compile `tools/n770_imgfetch.c` against Buildroot sysroot `libcurl`, `libjpeg`, and `libpng16`.

---

## Credits & Upstream Projects

- [Linux Kernel](https://www.kernel.org/) (6.12 LTS OMAP1 support)
- [Buildroot](https://buildroot.org/) & [musl libc](https://musl.libc.org/)
- [LVGL 9](https://lvgl.io/) & [lv_micropython](https://github.com/lvgl/lv_micropython)
- [NetSurf Browser](https://www.netsurf-browser.org/)
- [BlueZ](http://www.bluez.org/)
- [0xFFFF](https://github.com/pali/0xFFFF) (pancake & Pali Rohár)
- [JetBrains Mono Nerd Font](https://www.nerdfonts.com/)
