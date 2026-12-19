#!/usr/bin/env bash
# Share macOS Wi-Fi/Ethernet internet with the Nokia 770 over USB Ethernet (192.168.2.0/24).
# Run with: sudo ./share_internet.sh

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "Please run with sudo: sudo $0" >&2
  exit 1
fi

USB_IF=$(networksetup -listallhardwareports | awk '/Ethernet Gadget/{getline; print $2; exit}')
WAN_IF=$(route -n get default | awk '/interface:/{print $2; exit}')

if [[ -z "${USB_IF}" ]]; then
  echo "Error: 'Ethernet Gadget' USB interface not found. Is the Nokia 770 booted and connected?" >&2
  exit 1
fi
if [[ -z "${WAN_IF}" ]]; then
  echo "Error: could not detect default macOS internet interface." >&2
  exit 1
fi

echo "Sharing internet: ${WAN_IF} -> ${USB_IF} (192.168.2.0/24)"

# Ensure Ethernet Gadget has static 192.168.2.1/24
networksetup -setmanual "Ethernet Gadget" 192.168.2.1 255.255.255.0
ifconfig "${USB_IF}" 192.168.2.1 netmask 255.255.255.0 up

# Enable IPv4 forwarding
sysctl -w net.inet.ip.forwarding=1

# Merge NAT rule in legal pf.conf order (translation before filtering) so Apple anchors remain intact
awk -v wan="${WAN_IF}" '
  { print }
  /^nat-anchor "com\.apple\/\*"/ {
    print "nat on " wan " from 192.168.2.0/24 to any -> (" wan ")"
  }
  /^anchor "com\.apple\/\*"/ {
    print "pass from 192.168.2.0/24 to any keep state"
  }
' /etc/pf.conf > /tmp/n770_pf_combined.conf

pfctl -f /tmp/n770_pf_combined.conf
pfctl -e 2>/dev/null || true

echo "Done! Nokia 770 (192.168.2.15) now has internet access via ${WAN_IF}."
echo "Test on Nokia 770: ping -c 2 1.1.1.1"
