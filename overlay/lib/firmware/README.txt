Proprietary Wireless Firmware Blobs (Required by Hardware)
==========================================================

The binary files in this directory are **proprietary, closed-source vendor firmware blobs**
originally distributed for the Nokia 770 hardware. They are included here solely so the
Nokia 770's onboard radios work out of the box, and are **not** covered by the open-source
license of the rest of this repository:

1. `3826.arm` (and `3826-2.19.arm`, `3826-22.8.arm`) — **Conexant CX3110X / Prism54 SPI Wi-Fi firmware**
   - Required by Linux's `p54spi` driver at `/lib/firmware/3826.arm` for 802.11b/g Wi-Fi.
   - Copyright Conexant / ST-Ericsson / Nokia.

2. `brf6150fw.bin` — **Texas Instruments BRF6150 Bluetooth 1.2 firmware**
   - Required by `hci_h4p_n770` at `/lib/firmware/brf6150fw.bin` for Classic Bluetooth.
   - Copyright Texas Instruments / Nokia.
