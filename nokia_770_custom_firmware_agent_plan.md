# Agent Execution Plan: Nokia 770 Custom Firmware (macOS arm64 Host)

**Goal:** Cross-compile a modern **Linux 6.x + BusyBox + LVGL (MicroPython)** stack for the Nokia 770 Internet Tablet on a **macOS arm64** host, and safely test-boot it into RAM over USB without modifying the internal NAND flash.

Because macOS uses a case-insensitive filesystem (APFS) and lacks GNU build tools, all cross-compilation is isolated inside a **Linux container** using a case-sensitive Docker volume, while USB RAM-booting runs on the macOS host.

---

## Target Hardware Constraints (Do Not Violate)

* **SoC / Architecture:** TI OMAP 1710 (`ARM926EJ-S`, `ARMv5TE`, **soft-float** `-mfloat-abi=soft`, EABI).
* **Memory:** 64 MB DDR RAM (keep kernel + userland lean; cap MicroPython GC heap to `2–8 MB` to avoid long garbage collection pauses).
* **Bootloader Limit:** Nokia's NOLO bootloader expects a compressed `zImage` **strictly under 2 MB (2,097,152 bytes)**. **Never** flash or modify the NOLO NAND partition.
* **Display & Input:** 800×480 LCD via `/dev/fb0` (**16-bit RGB565**), resistive touchscreen via `ads7846` (`/dev/input/eventX`). No 3D GPU (all rendering is software-based).
* **Networking:** USB Ethernet (`g_ether`) for reliable development/SSH; 2.4 GHz 802.11b/g Wi-Fi via mainline `p54spi` (requires `3826.arm` firmware blob in `/lib/firmware/`).

---

## Phase 1: Containerized Build Environment (macOS arm64)

1. **Create a Linux build container** (`ubuntu:24.04` or `debian:bookworm`, native `linux/arm64` via Docker Desktop, OrbStack, or Colima).
2. **Use a case-sensitive Docker named volume** (e.g., `-v n770_build:/workspace`) for all source trees and build outputs. **Do not** build inside a macOS APFS bind mount (Linux kernel and Buildroot builds will fail on case-insensitive filesystems).
3. **Install host build dependencies** inside the container:
   ```bash
   apt-get update && apt-get install -y \
     build-essential gcc-arm-linux-gnueabi g++-arm-linux-gnueabi \
     bc bison flex libssl-dev cpio unzip rsync git wget python3 \
     libncurses-dev lzma xz-utils file
   ```
* **Verification Gate:** `arm-linux-gnueabi-gcc --version` succeeds inside `/workspace`, and creating `test` and `TEST` in `/workspace` results in two distinct files.

---

## Phase 2: Mainline Linux 6.x Kernel (`zImage`)

### Mainline Linux 6.x Reference: Nokia 770 (OMAP 1710)

> **Note for Agents:** Do not search for legacy `n770_defconfig` files—they were merged into `omap1_defconfig` in modern kernels.

| Subsystem | Kernel Source File | Required Kconfig Symbol(s) | Notes |
| :--- | :--- | :--- | :--- |
| **Board File** | `arch/arm/mach-omap1/board-nokia770.c` | `CONFIG_MACH_NOKIA770=y` | Master hardware map (GPIOs, SPI, CBUS, LCD, NAND partitions). Uses `MACH_TYPE_NOKIA770`. |
| **Base Defconfig** | `arch/arm/configs/omap1_defconfig` | `CONFIG_ARCH_OMAP1=y`, `CONFIG_ARCH_OMAP16XX=y` | Start here, then disable all other OMAP1 boards to stay under 2 MB. |
| **LCD (800×480)** | `drivers/video/fbdev/omap/lcd_mipid.c` | `CONFIG_FB_OMAP=y`, `CONFIG_FB_OMAP_LCD_MIPID=y` | Drives the 16-bit RGB565 panel exposed as `/dev/fb0`. |
| **Touchscreen** | `drivers/input/touchscreen/ads7846.c` | `CONFIG_TOUCHSCREEN_ADS7846=y` | Resistive touch over SPI; exposes `/dev/input/eventX`. |
| **Power / ASICs** | `drivers/mfd/retu-mfd.c` & `drivers/i2c/busses/i2c-cbus-gpio.c` | `CONFIG_MFD_RETU=y`, `CONFIG_I2C_CBUS_GPIO=y` | Controls Nokia's Retu/Tahvo power management chips over CBUS. |
| **RS-MMC Slot** | `drivers/mmc/host/omap.c` | `CONFIG_MMC_OMAP=y` | Required to mount the Buildroot `rootfs.ext4` partition on `/dev/mmcblk0p1`. |
| **USB Networking** | `drivers/usb/gadget/udc/omap_udc.c` | `CONFIG_USB_OMAP=y`, `CONFIG_USB_ETH=y` | Enables `usb0` Ethernet gadget (`g_ether`) for SSH over USB. |
| **Wi-Fi (CX3110x)** | `drivers/net/wireless/intersil/p54/p54spi.c` | `CONFIG_P54_COMMON=y`, `CONFIG_P54_SPI=y` | Requires firmware blob `/lib/firmware/3826.arm` in rootfs. |

### Build Steps

1. **Clone mainline Linux 6.x** (e.g., 6.12 LTS) into `/workspace/linux`.
2. **Verify board file exists:** Confirm `arch/arm/mach-omap1/board-nokia770.c` is present in the checked-out tree.
3. **Generate base config:**
   ```bash
   make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- omap1_defconfig
   ```
4. **Apply Nokia 770 config adjustments** (via `scripts/config` or a `.config` fragment):
   * **Enable:** All required Kconfig symbols from the reference table above, plus `CONFIG_KERNEL_XZ=y` (for smaller size) and `CONFIG_EXT4_FS=y`.
   * **Disable:** All other OMAP1 boards, `CONFIG_DEBUG_INFO`, `CONFIG_IPV6`, unused filesystems, sound/DSP drivers, and unneeded network protocols.
5. **Compile:**
   ```bash
   make -j$(nproc) ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- zImage
   ```
* **Verification Gate:**
  * `grep CONFIG_MACH_NOKIA770 .config` returns `CONFIG_MACH_NOKIA770=y`.
  * `arch/arm/boot/zImage` exists and `stat -c%s arch/arm/boot/zImage` is **strictly less than 2,097,152 bytes (2 MB)**.

---

## Phase 3: Buildroot RootFS (BusyBox + Networking)

1. **Clone Buildroot LTS** into `/workspace/buildroot`.
2. **Configure target:**
   * **Architecture:** `ARM (little endian)`, variant `arm926t`, `EABI`, `soft-float`.
   * **C Library:** `musl` (preferred for small footprint and clean linking).
   * **Init system:** `BusyBox`.
   * **Packages:** `busybox`, `dropbear` (SSH), `wpa_supplicant`, `wireless_tools`, `evtest`, `tslib` (optional for touch calibration).
   * **Rootfs output:** `ext4` image (for RS-MMC card) + `tar` archive.
3. **Add rootfs overlay** (`/workspace/overlay`):
   * `/etc/network/interfaces`: configure `usb0` with a static IP (e.g., `192.168.2.15/24`) for instant SSH over USB.
   * `/etc/init.d/S99app`: startup script to launch the MicroPython LVGL UI.
   * `/lib/firmware/3826.arm`: place extracted CX3110x Wi-Fi firmware blob here (if available; otherwise leave a README note for manual drop-in).
4. **Build:**
   ```bash
   make -j$(nproc)
   ```
* **Verification Gate:** `output/images/rootfs.ext4` and `output/host/bin/arm-buildroot-linux-musleabi-gcc` are generated without errors.

---

## Phase 4: Cross-Compile `lv_micropython` (LVGL + MicroPython)

1. **Clone `lv_micropython`** (with submodules) into `/workspace/lv_micropython`.
2. **Configure LVGL (`lv_conf.h`)** for the Nokia 770:
   * Set `LV_COLOR_DEPTH 16` (matches native RGB565 display; avoids software color conversion).
   * Enable Linux framebuffer driver (`LV_USE_LINUX_FBDEV 1`, `/dev/fb0`) and `evdev` touch input (`LV_USE_EVDEV 1`).
   * Keep styling flat (disable drop shadows, heavy gradients, and complex alpha blending) for snappy software rendering on the 252 MHz CPU.
3. **Cross-compile `ports/unix`** using the Buildroot toolchain (`output/host/bin/arm-buildroot-linux-musleabi-gcc`) and sysroot so the binary ABI and `musl` libraries match the rootfs.
4. **Install binary & test script:**
   * Copy compiled `micropython` binary to `/workspace/overlay/usr/bin/micropython`.
   * Add a minimal `main.py` (flat-themed 800×480 status screen with a clickable button) to `/workspace/overlay/root/main.py`.
   * Invoke it from `/workspace/overlay/etc/init.d/S99app` with a capped heap:
     ```sh
     /usr/bin/micropython -X heapsize=4M /root/main.py &
     ```
   * Re-run Buildroot `make` to package the updated overlay into `rootfs.ext4`.
* **Verification Gate:** `file /workspace/overlay/usr/bin/micropython` reports `ELF 32-bit LSB executable, ARM, EABI5`.

---

## Phase 5: Host Tooling & Safe RAM-Boot (macOS arm64)

1. **Export artifacts** from the Docker volume to a macOS host folder (`./dist/`): `zImage` and `rootfs.ext4`.
2. **Build `0xFFFF` on macOS arm64:**
   * Install dependencies via Homebrew: `brew install libusb pkg-config`.
   * Clone and compile `0xFFFF` natively on macOS. *(Fallback: if macOS USB quirks block `0xFFFF`, pass the USB device into a lightweight Linux VM via UTM).*
3. **Prepare RS-MMC card:** Write `rootfs.ext4` to partition 1 (`/dev/mmcblk0p1`) of the RS-MMC card.
4. **Safe RAM-Boot Test (Non-Destructive):**
   * Boot the Nokia 770 into NOLO USB mode.
   * Use `0xFFFF` to load `zImage` directly into RAM with kernel cmdline:
     ```text
     root=/dev/mmcblk0p1 rootwait rw console=tty0
     ```
* **Verification Gate:** Tablet boots into the 800×480 LVGL MicroPython test screen without modifying NAND flash, and responds to `ssh root@192.168.2.15` over USB.