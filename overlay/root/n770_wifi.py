"""
Nokia 770 Wi-Fi Connection Manager backend.
Drives wpa_supplicant / wpa_cli + BusyBox udhcpc on wlan0, and manages
saved profiles in /etc/wpa_supplicant.conf.
"""

import os

WPA_CONF = "/etc/wpa_supplicant.conf"
FW_PATH = "/lib/firmware/3826.arm"
IFACE = "wlan0"


def _run_capture(cmd):
    """Run a shell command and return stdout text (MicroPython unix-safe)."""
    tmp = "/tmp/.n770_cmd_out"
    rc = os.system(cmd + " >" + tmp + " 2>&1")
    out = ""
    try:
        with open(tmp, "r") as f:
            out = f.read()
    except OSError:
        pass
    try:
        os.remove(tmp)
    except OSError:
        pass
    return rc, out


def has_firmware():
    try:
        os.stat(FW_PATH)
        return True
    except OSError:
        return False


def has_wlan_iface():
    try:
        os.stat("/sys/class/net/" + IFACE)
        return True
    except OSError:
        return False


def get_ipv4(iface=IFACE):
    rc, out = _run_capture("ip -4 addr show dev " + iface)
    if rc != 0:
        return "-"
    for line in out.splitlines():
        line = line.strip()
        if line.startswith("inet "):
            return line.split()[1].split("/")[0]
    return "-"


def get_saved_ssids():
    """Parse SSIDs from /etc/wpa_supplicant.conf."""
    saved = []
    try:
        with open(WPA_CONF, "r") as f:
            for line in f:
                s = line.strip()
                if s.startswith('ssid="') and s.endswith('"'):
                    ssid = s[6:-1]
                    if ssid and ssid not in saved:
                        saved.append(ssid)
    except OSError:
        pass
    return saved


def ensure_wpa_conf():
    content = ""
    try:
        with open(WPA_CONF, "r") as f:
            content = f.read()
    except OSError:
        content = ""
    if "ctrl_interface=" not in content:
        header = "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n\n"
        try:
            with open(WPA_CONF, "w") as f:
                f.write(header + content)
        except OSError:
            pass


WIFI_OFF_FLAG = "/tmp/n770_wifi_off"


def ensure_wpa_running():
    if not has_wlan_iface():
        return False, "wlan0 absent"
    try:
        os.remove(WIFI_OFF_FLAG)
    except OSError:
        pass
    ensure_wpa_conf()
    rc, _ = _run_capture("wpa_cli -i " + IFACE + " ping")
    if rc != 0:
        os.system(
            "(ip link set " + IFACE + " up 2>/dev/null; "
            "rm -f /var/run/wpa_supplicant/" + IFACE + "; "
            "wpa_supplicant -B -Dnl80211 -i " + IFACE + " -c " + WPA_CONF + ") >/dev/null 2>&1 &"
        )
    return True, "ok"


def is_enabled():
    """Return True if wlan0 exists and user has not disabled Wi-Fi."""
    if not has_wlan_iface():
        return False
    try:
        os.stat(WIFI_OFF_FLAG)
        return False
    except OSError:
        return True


def set_enabled(on):
    """Enable or disable Wi-Fi cleanly WITHOUT calling ip link down (which wedges p54spi firmware)."""
    if not has_wlan_iface():
        return False, "No wlan0 hardware"
    if not on:
        try:
            with open(WIFI_OFF_FLAG, "w") as f:
                f.write("1\n")
        except OSError:
            pass
        os.system(
            "(wpa_cli -i " + IFACE + " disconnect >/dev/null 2>&1 || true; "
            "wpa_cli -i " + IFACE + " terminate >/dev/null 2>&1 || true; "
            "killall wpa_supplicant udhcpc 2>/dev/null || true; "
            "rm -f /var/run/wpa_supplicant/" + IFACE + "; "
            "ip addr flush dev " + IFACE + " 2>/dev/null || true) >/dev/null 2>&1 &"
        )
        return True, "Wi-Fi disabled"
    try:
        os.remove(WIFI_OFF_FLAG)
    except OSError:
        pass
    os.system(
        "(rm -f /var/run/wpa_supplicant/" + IFACE + "; "
        "wpa_supplicant -B -Dnl80211 -i " + IFACE + " -c " + WPA_CONF + " >/dev/null 2>&1; "
        "sleep 1; wpa_cli -i " + IFACE + " reconnect >/dev/null 2>&1; "
        "for i in 1 2 3 4 5 6 7 8; do "
        "wpa_cli -i " + IFACE + " status 2>/dev/null | grep -q 'wpa_state=COMPLETED' && break; "
        "sleep 1; done; "
        "wpa_cli -i " + IFACE + " status 2>/dev/null | grep -q 'wpa_state=COMPLETED' && "
        "udhcpc -i " + IFACE + " -n -q -t 6 >/dev/null 2>&1) &"
    )
    return True, "Wi-Fi enabled"


def get_status():
    """Return dict: iface_present, fw_present, enabled, state, ssid, ip, summary."""
    fw = has_firmware()
    present = has_wlan_iface()
    if not present:
        return {
            "iface_present": False,
            "fw_present": fw,
            "enabled": False,
            "state": "ABSENT",
            "ssid": "-",
            "ip": "-",
            "summary": "wlan0: absent",
        }
    if not is_enabled():
        return {
            "iface_present": True,
            "fw_present": fw,
            "enabled": False,
            "state": "OFF",
            "ssid": "-",
            "ip": "-",
            "summary": "Off",
        }

    rc, out = _run_capture("wpa_cli -i " + IFACE + " status")
    info = {}
    if rc == 0:
        for line in out.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                info[k.strip()] = v.strip()

    state = info.get("wpa_state", "") or "IDLE"
    ssid = info.get("ssid", "-")
    ip = info.get("ip_address", "") or "-"
    if state == "COMPLETED" and ssid != "-":
        summary = "wlan0: " + ssid
    else:
        summary = "wlan0: " + state.lower()

    return {
        "iface_present": True,
        "fw_present": fw,
        "enabled": True,
        "state": state,
        "ssid": ssid,
        "ip": ip,
        "summary": summary,
    }


def start_scan_async():
    """Trigger a 100% non-blocking background Wi-Fi scan on wlan0."""
    if not has_wlan_iface():
        return False
    try:
        os.remove(WIFI_OFF_FLAG)
    except OSError:
        pass
    ensure_wpa_conf()
    os.system(
        "(rm -f /tmp/n770_scan.done; "
        "if ! wpa_cli -i " + IFACE + " ping >/dev/null 2>&1; then "
        "  rm -f /var/run/wpa_supplicant/" + IFACE + "; "
        "  wpa_supplicant -B -Dnl80211 -i " + IFACE + " -c " + WPA_CONF + " >/dev/null 2>&1; "
        "  sleep 1; "
        "fi; "
        "wpa_cli -i " + IFACE + " scan >/dev/null 2>&1; "
        "sleep 2; "
        "wpa_cli -i " + IFACE + " scan_results >/tmp/n770_scan.out 2>/dev/null; "
        "echo 1 >/tmp/n770_scan.done) &"
    )
    return True


def scan_done():
    try:
        os.stat("/tmp/n770_scan.done")
        os.remove("/tmp/n770_scan.done")
        return True
    except OSError:
        return False


def read_scan_results():
    """Parse cached /tmp/n770_scan.out without blocking on wpa_cli."""
    saved = set(get_saved_ssids())
    if not has_wlan_iface() or not is_enabled():
        return []

    out = ""
    try:
        with open("/tmp/n770_scan.out", "r") as f:
            out = f.read()
    except OSError:
        out = ""
    nets = {}
    if out:
        for line in out.splitlines()[1:]:
            parts = line.split("\t")
            if len(parts) < 5:
                continue
            freq = int(parts[1]) if parts[1].isdigit() else 2412
            sig = int(parts[2]) if parts[2].lstrip("-").isdigit() else -90
            flags = parts[3]
            ssid = parts[4].strip()
            if not ssid:
                continue
            if "WPA2" in flags:
                sec = "WPA2-PSK"
            elif "WPA" in flags:
                sec = "WPA-PSK"
            elif "WEP" in flags:
                sec = "WEP"
            else:
                sec = "Open"
            if ssid not in nets or sig > nets[ssid]["signal"]:
                nets[ssid] = {
                    "ssid": ssid,
                    "signal": sig,
                    "freq": freq,
                    "security": sec,
                    "saved": ssid in saved,
                }
    # Merge saved SSIDs that weren't heard in this scan
    for s in saved:
        if s not in nets:
            nets[s] = {
                "ssid": s,
                "signal": -99,
                "freq": 2412,
                "security": "Saved",
                "saved": True,
            }
    return sorted(nets.values(), key=lambda x: x["signal"], reverse=True)


def scan_networks():
    """Synchronous helper (triggers scan and parses immediately)."""
    start_scan_async()
    return read_scan_results()


def save_network(ssid, password=""):
    """Append or replace a network block in /etc/wpa_supplicant.conf."""
    ensure_wpa_conf()
    forget_network(ssid)
    try:
        with open(WPA_CONF, "a") as f:
            f.write("\nnetwork={\n")
            f.write('    ssid="%s"\n' % ssid.replace('"', '\\"'))
            if password:
                f.write('    psk="%s"\n' % password.replace('"', '\\"'))
            else:
                f.write("    key_mgmt=NONE\n")
            f.write("}\n")
        return True, "Saved profile for " + ssid
    except OSError as e:
        return False, "Save error: %s" % e


def forget_network(ssid):
    """Remove matching SSID network={} block from /etc/wpa_supplicant.conf."""
    try:
        with open(WPA_CONF, "r") as f:
            lines = f.readlines()
    except OSError:
        return False

    out_lines = []
    block = []
    in_block = False
    target = 'ssid="%s"' % ssid.replace('"', '\\"')
    for line in lines:
        s = line.strip()
        if s.startswith("network={"):
            in_block = True
            block = [line]
        elif in_block:
            block.append(line)
            if s == "}":
                in_block = False
                if not any(target in b for b in block):
                    out_lines.extend(block)
                block = []
        else:
            out_lines.append(line)
    if block:
        out_lines.extend(block)

    try:
        with open(WPA_CONF, "w") as f:
            f.write("".join(out_lines))
        return True
    except OSError:
        return False


def connect_network(ssid, password=""):
    """Save credentials and connect asynchronously via wpa_cli + udhcpc (zero UI blocking)."""
    if password or ssid not in get_saved_ssids():
        ok, msg = save_network(ssid, password)
        if not ok:
            return False, msg

    if not has_wlan_iface():
        return False, "Profile saved (wlan0 not active)"

    try:
        os.remove(WIFI_OFF_FLAG)
    except OSError:
        pass
    ensure_wpa_conf()
    os.system(
        "(if ! wpa_cli -i " + IFACE + " ping >/dev/null 2>&1; then "
        "  ip link set " + IFACE + " up 2>/dev/null || true; "
        "  rm -f /var/run/wpa_supplicant/" + IFACE + "; "
        "  wpa_supplicant -B -Dnl80211 -i " + IFACE + " -c " + WPA_CONF + " >/dev/null 2>&1; "
        "  sleep 1; "
        "else "
        "  wpa_cli -i " + IFACE + " reconfigure >/dev/null 2>&1; "
        "fi; "
        "wpa_cli -i " + IFACE + " reconnect >/dev/null 2>&1; "
        "for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do "
        "wpa_cli -i " + IFACE + " status 2>/dev/null | grep -q 'wpa_state=COMPLETED' && break; "
        "sleep 1; done; "
        "killall udhcpc 2>/dev/null || true; "
        "udhcpc -i " + IFACE + " -n -q -t 8 && /usr/bin/n770-timesync) >/dev/null 2>&1 &"
    )
    return True, "Connecting to " + ssid + "..."


def disconnect_network():
    if not has_wlan_iface():
        return False, "wlan0 absent"
    os.system("wpa_cli -i " + IFACE + " disconnect >/dev/null 2>&1 &")
    return True, "Disconnected"
