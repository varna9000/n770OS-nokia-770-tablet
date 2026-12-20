"""
Nokia 770 Classic Bluetooth (TI BRF6150 / BlueZ 5) helper module.
Bluetooth is OFF by default (no kernel modules, dbus-daemon, or bluetoothd at boot)
and starts cleanly on demand when the user turns Bluetooth ON or starts a scan.
"""

import os

_BT_UP_CMD = (
    "if [ ! -f /var/run/bluetoothd.pid ] || ! kill -0 \"$(cat /var/run/bluetoothd.pid)\" 2>/dev/null || [ -z \"$(ls /sys/class/bluetooth 2>/dev/null)\" ]; then "
    "  /etc/init.d/S39bluetooth-hw start-bt >/dev/null 2>&1; "
    "  DBUS_FORCE_START=1 /etc/init.d/S30dbus-daemon start >/dev/null 2>&1; "
    "  BT_FORCE_START=1 /etc/init.d/S40bluetoothd start >/dev/null 2>&1; "
    "fi; "
    "i=0; while [ $i -lt 25 ]; do "
    "  bluetoothctl show 2>/dev/null | grep -q 'Controller ' && break; "
    "  usleep 200000 2>/dev/null || sleep 1; i=$((i+1)); "
    "done; "
    "bluetoothctl power on >/tmp/bt_pwr.out 2>&1"
)

_BT_DOWN_CMD = (
    "bluetoothctl power off >/tmp/bt_pwr.out 2>&1 || true; "
    "/etc/init.d/S40bluetoothd stop >/dev/null 2>&1 || true; "
    "/etc/init.d/S30dbus-daemon stop >/dev/null 2>&1 || true"
)


def _run_cmd(cmd, out_path="/tmp/bt_cmd.out"):
    rc = os.system("(%s) >%s 2>&1" % (cmd, out_path))
    txt = ""
    try:
        with open(out_path, "r") as f:
            txt = f.read()
    except OSError:
        pass
    return rc, txt


def has_bluetoothctl():
    for p in ("/usr/bin/bluetoothctl", "/usr/sbin/bluetoothctl", "/bin/bluetoothctl"):
        try:
            os.stat(p)
            return True
        except OSError:
            pass
    return False


def has_hci():
    try:
        entries = os.listdir("/sys/class/bluetooth")
        return len(entries) > 0
    except OSError:
        return False


def is_daemon_running():
    """Fast zero-fork check whether bluetoothd is currently running."""
    try:
        with open("/var/run/bluetoothd.pid", "r") as f:
            pid = f.read().strip()
        if not pid:
            return False
        os.stat("/proc/" + pid)
        return True
    except OSError:
        return False


def has_bt_support():
    """Return True if BlueZ + BRF6150 driver support is installed on the system."""
    if not has_bluetoothctl():
        return False
    if has_hci():
        return True
    try:
        os.stat("/etc/init.d/S39bluetooth-hw")
        return True
    except OSError:
        return False


def get_status():
    """Return dict: {'available': bool, 'powered': bool, 'connected_name': str, 'summary': str}."""
    if not has_bluetoothctl():
        return {
            "available": False,
            "powered": False,
            "connected_name": "",
            "summary": "BT: no bluez",
        }
    if not has_bt_support():
        return {
            "available": False,
            "powered": False,
            "connected_name": "",
            "summary": "BT: no hci0",
        }
    # Fast zero-fork path when BT is off by default (bluetoothd not running)
    if not is_daemon_running() or not has_hci():
        return {
            "available": True,
            "powered": False,
            "connected_name": "",
            "summary": "Off",
        }
    _rc, out = _run_cmd("bluetoothctl show", "/tmp/bt_show.out")
    powered = "Powered: yes" in out
    conn_name = ""
    if powered:
        _rc2, devs = _run_cmd("bluetoothctl devices Connected", "/tmp/bt_conn.out")
        for line in devs.splitlines():
            line = line.strip()
            if line.startswith("Device "):
                parts = line.split(" ", 2)
                if len(parts) >= 3:
                    conn_name = parts[2].strip()
                    break
    if not powered:
        summary = "Off"
    elif conn_name:
        summary = conn_name[:14]
    else:
        summary = "On"
    return {
        "available": True,
        "powered": powered,
        "connected_name": conn_name,
        "summary": summary,
    }


def set_power_async(on):
    """Non-blocking Bluetooth on/off toggle (loads/stops modules + dbus + bluetoothd)."""
    if not has_bt_support():
        return False
    try:
        os.remove("/tmp/bt_pwr.done")
    except OSError:
        pass
    cmd = _BT_UP_CMD if on else _BT_DOWN_CMD
    os.system("(%s; echo $? >/tmp/bt_pwr.done) >/dev/null 2>&1 &" % cmd)
    return True


def power_done():
    try:
        with open("/tmp/bt_pwr.done", "r") as f:
            rc_s = f.read().strip()
        os.remove("/tmp/bt_pwr.done")
        return True, (rc_s == "0")
    except OSError:
        return False, False


def set_power(on):
    if not has_bt_support():
        return False, "BRF6150 driver / BlueZ not installed"
    cmd = _BT_UP_CMD if on else _BT_DOWN_CMD
    rc, out = _run_cmd(cmd, "/tmp/bt_pwr.out")
    if rc == 0:
        return True, "Bluetooth " + ("enabled" if on else "disabled")
    return False, out.strip()[:60] or "Power toggle failed"


def start_scan_async(secs=8):
    if not has_bt_support():
        return False
    try:
        os.remove("/tmp/bt_scan.done")
    except OSError:
        pass
    os.system(
        "(%s; "
        "bluetoothctl --timeout %d scan bredr >/tmp/bt_scan.out 2>&1; "
        "bluetoothctl devices >/tmp/bt_devs.out 2>&1; "
        "echo DONE >/tmp/bt_scan.done) >/dev/null 2>&1 &" % (_BT_UP_CMD, secs)
    )
    return True


def scan_done():
    try:
        os.stat("/tmp/bt_scan.done")
        os.remove("/tmp/bt_scan.done")
        return True
    except OSError:
        return False


def list_devices():
    """Return list of dicts: {'mac', 'name', 'paired', 'connected'}."""
    if not is_daemon_running() or not has_hci() or not has_bluetoothctl():
        return []
    _rc, all_out = _run_cmd("bluetoothctl devices", "/tmp/bt_devs.out")
    _rc2, paired_out = _run_cmd("bluetoothctl devices Paired", "/tmp/bt_paired.out")
    _rc3, conn_out = _run_cmd("bluetoothctl devices Connected", "/tmp/bt_conn.out")

    paired_set = set()
    for ln in paired_out.splitlines():
        if ln.startswith("Device "):
            parts = ln.split(" ", 2)
            if len(parts) >= 2:
                paired_set.add(parts[1].strip())

    conn_set = set()
    for ln in conn_out.splitlines():
        if ln.startswith("Device "):
            parts = ln.split(" ", 2)
            if len(parts) >= 2:
                conn_set.add(parts[1].strip())

    devs = []
    seen = set()
    for ln in all_out.splitlines():
        ln = ln.strip()
        if not ln.startswith("Device "):
            continue
        parts = ln.split(" ", 2)
        if len(parts) < 2:
            continue
        mac = parts[1].strip()
        if mac in seen:
            continue
        seen.add(mac)
        name = parts[2].strip() if len(parts) >= 3 else mac
        devs.append({
            "mac": mac,
            "name": name,
            "paired": mac in paired_set,
            "connected": mac in conn_set,
        })
    devs.sort(key=lambda d: (0 if d["connected"] else (1 if d["paired"] else 2), d["name"].lower()))
    return devs


def connect_device_async(mac):
    if not is_daemon_running() or not has_hci() or not has_bluetoothctl():
        return False
    try:
        os.remove("/tmp/bt_act.done")
    except OSError:
        pass
    os.system(
        "(bluetoothctl --agent NoInputNoOutput pair %s >/tmp/bt_act.out 2>&1; "
        "bluetoothctl trust %s >>/tmp/bt_act.out 2>&1; "
        "bluetoothctl connect %s >>/tmp/bt_act.out 2>&1; "
        "echo $? >/tmp/bt_act.done) >/dev/null 2>&1 &" % (mac, mac, mac)
    )
    return True


def disconnect_device(mac):
    if not is_daemon_running() or not has_hci() or not has_bluetoothctl():
        return False, "Bluetooth is off"
    rc, out = _run_cmd("bluetoothctl disconnect %s" % mac, "/tmp/bt_act.out")
    return rc == 0, ("Disconnected" if rc == 0 else out.strip()[:60])


def forget_device(mac):
    if not is_daemon_running() or not has_hci() or not has_bluetoothctl():
        return False, "Bluetooth is off"
    rc, out = _run_cmd("bluetoothctl remove %s" % mac, "/tmp/bt_act.out")
    return rc == 0, ("Removed " + mac if rc == 0 else out.strip()[:60])
