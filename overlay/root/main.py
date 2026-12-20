"""
n770OS — Nokia 770 (800x480 RGB565) LVGL 9 MicroPython Shell
- Persistent 38px Top Status Bar (Tux + n770OS, Clock, Wi-Fi, BT, Battery/Charging)
- 3x2 Home Launcher Grid with D-Pad Focus Ring + Touch
- JetBrainsMono Nerd Font GUI Terminal (Zoom +/- font sizes, UTF-8, 400-line scrollback)
- Non-blocking Wi-Fi Manager & Classic Bluetooth Manager (Scan, Connect, Forget)
- System & Power Dashboard
- Smooth Slide-In Right-Side Context-Aware Quick Menu Drawer (Menu key)
- Dynamic 30px Bottom Hardware-Key Hint Bar
"""

import gc
import os
import sys
import time
import lvgl as lv

import n770_hw as hw
import n770_wifi as wifi
import n770_bt as bt

# Flat high-contrast palette tuned for 16-bit RGB565
COL_BG = 0x0D1117
COL_BAR = 0x161E2B
COL_FOOT = 0x121924
COL_CARD = 0x1A2332
COL_CARD_PR = 0x243146
COL_SURF2 = 0x1E293B
COL_BORDER = 0x2B3A4E
COL_FOCUS = 0x3B82F6
COL_ACCENT = 0x2563EB
COL_ACCENT_HI = 0x60A5FA
COL_GREEN = 0x22C55E
COL_AMBER = 0xF59E0B
COL_RED = 0xEF4444
COL_TEXT = 0xF0F6FC
COL_MUTED = 0x8FA3B8

# Guaranteed JetBrainsMono Nerd Font glyphs compiled into micropython
ICO_TUX = "\uf17c"
ICO_TERM = "\uf120"
ICO_WEB = "\uf0ac"
ICO_WIFI = "\uf1eb"
ICO_BT = "\uf293"
ICO_CHIP = "\uf2db"
ICO_PWR = "\uf011"
ICO_SUN = "\uf185"
ICO_MOON = "\uf186"
ICO_FONT = "\uf031"
ICO_BOLT = "\uf0e7"
ICO_BAT_FULL = "\uf240"
ICO_BAT_MID = "\uf242"
ICO_BAT_LOW = "\uf244"
ICO_GEAR = "\uf013"
ICO_OK = "\uf00c"

BL_SYSFS = "/sys/bus/platform/devices/tahvo-n770-charger/backlight"


def _read_sysfs_str(path, default=""):
    try:
        with open(path, "r") as f:
            return f.read().strip()
    except OSError:
        return default


def read_kernel_version():
    try:
        with open("/proc/version", "r") as f:
            parts = f.read().split()
            if len(parts) >= 3:
                return "%s %s" % (parts[0], parts[2])
    except OSError:
        pass
    return "Linux 6.12"


def read_mem_info():
    info = {}
    try:
        with open("/proc/meminfo", "r") as f:
            for line in f:
                if ":" in line:
                    k, v = line.split(":", 1)
                    info[k.strip()] = int(v.strip().split()[0])
    except OSError:
        return 0, 0
    tot = info.get("MemTotal", 0) // 1024
    avail = info.get("MemAvailable", info.get("MemFree", 0)) // 1024
    return max(0, tot - avail), tot


def read_uptime():
    try:
        with open("/proc/uptime", "r") as f:
            secs = int(float(f.read().split()[0]))
        m, s = divmod(secs, 60)
        h, m = divmod(m, 60)
        return "%02d:%02d:%02d" % (h, m, s)
    except OSError:
        return "--:--:--"


def read_clock_hm():
    try:
        lt = time.localtime()
        if lt[0] >= 2025:
            return "%02d:%02d" % (lt[3], lt[4])
    except Exception:
        pass
    return read_uptime()[:5]


def has_netsurf():
    try:
        os.stat("/usr/bin/netsurf-fb")
        return True
    except OSError:
        return False


def read_battery_info():
    base = "/sys/class/power_supply/n770-battery"
    ac_base = "/sys/class/power_supply/n770-charger"
    status = _read_sysfs_str(base + "/status", "")
    if not status:
        return None
    try:
        pct = int(_read_sysfs_str(base + "/capacity", "0"))
    except ValueError:
        pct = 0
    try:
        mv = int(_read_sysfs_str(base + "/voltage_now", "0")) // 1000
    except ValueError:
        mv = 0
    try:
        temp_dc = int(_read_sysfs_str(base + "/temp", "250"))
    except ValueError:
        temp_dc = 250
    try:
        ac_on = int(_read_sysfs_str(ac_base + "/online", "0")) != 0
    except ValueError:
        ac_on = False
    try:
        ac_mv = int(_read_sysfs_str(ac_base + "/voltage_now", "0")) // 1000
    except ValueError:
        ac_mv = 0
    return {
        "status": status,
        "pct": pct,
        "mv": mv,
        "temp_c": temp_dc // 10,
        "ac_on": ac_on,
        "ac_mv": ac_mv,
    }


def read_backlight_pct():
    raw = _read_sysfs_str(BL_SYSFS, "")
    if not raw:
        return 80
    try:
        v = int(raw)
        return max(10, min(100, (v * 100 + 63) // 127))
    except ValueError:
        return 80


def write_backlight_pct(pct):
    pct = max(0, min(100, int(pct)))
    raw = (pct * 127) // 100
    if pct > 0 and raw < 8:
        raw = 8
    try:
        with open(BL_SYSFS, "w") as f:
            f.write("%d\n" % raw)
        return True
    except OSError:
        return False


class Nokia770OS:
    def __init__(self):
        # 1. Display (/dev/fb0 800x480 RGB565)
        self.disp = lv.linux_fbdev_create()
        lv.linux_fbdev_set_file(self.disp, "/dev/fb0")
        self.disp_timer = self.disp.get_refr_timer()

        # 2. Input: ADS7846 resistive touch + hardware buttons (omap-keypad + retu-pwrbutton)
        devs = hw.find_input_devices()
        self.touch_dev = devs["touch"]
        self.indev_timer = None
        try:
            self.indev = lv.evdev_create(lv.INDEV_TYPE.POINTER, self.touch_dev)
            lv.evdev_set_calibration(self.indev, 3720, 3675, 264, 295)
            # 18px scroll threshold (~2mm at 225 PPI) prevents resistive-touch wobble from canceling taps
            self.indev.set_scroll_limit(18)
            self.indev_timer = self.indev.get_read_timer()
            if self.indev_timer is not None:
                self.indev_timer.set_period(8)
            self.touch_status = self.touch_dev + " (calibrated)"
        except Exception as e:
            self.indev = None
            self.touch_status = "error: %s" % e

        self.hw_buttons = hw.HwButtons(devs["keypads"])
        self._lbl_cache = {}
        self._col_cache = {}
        self._mem_cache = (0, 64)

        # Fonts — scaled cleanly for Nokia 770's 225 PPI 800x480 screen (14 / 18 / 22 px + 56px icons)
        self.has_nf = hasattr(lv, "font_jbmono_nf_14")
        self.has_big_icons = hasattr(lv, "font_n770_icons_56")
        self.f_ui_sm = lv.font_jbmono_nf_14 if self.has_nf else lv.font_montserrat_14
        self.f_ui = lv.font_jbmono_nf_18 if self.has_nf else lv.font_montserrat_16
        self.f_ui_lg = lv.font_jbmono_nf_22 if self.has_nf else lv.font_montserrat_24
        self.f_icon = lv.font_n770_icons_56 if self.has_big_icons else (lv.font_jbmono_nf_22 if self.has_nf else lv.font_montserrat_24)
        self.f_icon_sm = lv.font_n770_icons_22 if hasattr(lv, "font_n770_icons_22") else (lv.font_jbmono_nf_18 if self.has_nf else lv.font_montserrat_16)

        # State
        self.active_view = "home"
        self.view_stack = []
        self.home_focus = 0
        self.settings_focus = 0
        self.settings_subs = {}
        self.settings_icons = {}
        self.tap_count = 0
        self.screen_off = False
        self.brightness_pct = read_backlight_pct()
        self._saved_bl_pct = self.brightness_pct
        self._bg_poll_ts = 0
        self.usb_ip_cache = "-"
        self.wifi_status_cache = {
            "iface_present": wifi.has_wlan_iface(),
            "fw_present": wifi.has_firmware(),
            "state": "IDLE",
            "ssid": "-",
            "ip": "-",
            "summary": "wlan0: idle" if wifi.has_wlan_iface() else "wlan0: absent",
        }

        # Quick Menu drawer state + animation
        self.qm_open = False
        self.qm_sel = 0
        self.qm_x = 800
        self.qm_anim_active = False
        self.qm_anim_start_ms = 0
        self.qm_anim_dur_ms = 180
        self.qm_anim_from = 800
        self.qm_anim_to = 508

        # Wi-Fi state
        self.networks = []
        self.wifi_sel = 0
        self.wifi_rows = []
        self.wifi_op = None
        self.wifi_op_start = 0
        self.wifi_op_ssid = ""
        self.wifi_spin_i = 0
        self.wifi_last_poll = 0
        self.pw_modal_open = False
        self.pw_ssid = ""
        self.pw_pass = ""
        self.pw_show = False
        self.pw_focus = "pass"
        self.pw_manual = False

        # Bluetooth state (off by default at boot for faster startup & more free RAM)
        self.bt_devs = []
        self.bt_sel = 0
        self.bt_rows = []
        self.bt_op = None
        self.bt_op_target = None

        # Lazy-loaded native apps
        self.mastodon = None
        self.youtube = None
        self.bt_op_start = 0
        self.bt_spin_i = 0
        self.bt_last_poll = 0
        bt_ok = bt.has_bt_support()
        self.bt_status_cache = {
            "available": bt_ok,
            "powered": False,
            "connected_name": "",
            "summary": "Off" if bt_ok else "BT: no bluez",
        }

        # Terminal state
        self.pty = None
        self.kb_visible = True
        self.ctrl_armed = False
        self.term_scroll = 0
        if self.has_nf:
            self.term_fonts = [
                ("11px NF", lv.font_jbmono_nf_11, 8, 17, 108),
                ("14px NF", lv.font_jbmono_nf_14, 6, 14, 88),
                ("18px NF", lv.font_jbmono_nf_18, 5, 11, 68),
                ("22px NF", lv.font_jbmono_nf_22, 4, 9, 54),
            ]
        else:
            self.term_fonts = [
                ("14px", lv.font_montserrat_14, 9, 20, 96),
                ("16px Mono", lv.font_unscii_16, 9, 19, 96),
                ("24px", lv.font_montserrat_24, 5, 12, 58),
            ]
        self.term_font_idx = 1

        # Build UI
        self.scr = lv.screen_active()
        self.scr.set_style_bg_color(lv.color_hex(COL_BG), 0)
        self.scr.set_style_bg_opa(lv.OPA.COVER, 0)
        self.scr.set_style_pad_all(0, 0)
        self.scr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self._init_styles()
        self._build_topbar()
        self._build_home_view()
        self._build_footer()
        self._update_footer_hints()
        # Paint Home Launcher IMMEDIATELY (~150ms!) before constructing secondary views
        self._read_bg_status()
        self._paint_topbar_and_home(read_mem_info(), read_battery_info())
        lv.refr_now(self.disp)

        self._build_settings_view()
        self._build_wifi_view()
        self._build_bt_view()
        self._build_system_view()
        self._build_terminal_view()
        self._build_quick_menu()
        self._build_pw_modal()

        resume_view = "home"
        try:
            with open("/tmp/n770_resume_view", "r") as f:
                rv = f.read().strip()
            os.remove("/tmp/n770_resume_view")
            if rv in ("youtube", "mastodon", "settings", "wifi", "bluetooth", "system", "terminal"):
                resume_view = rv
        except OSError:
            pass
        self.switch_view(resume_view)
        self.refresh_status()

    # -------------------- STYLES --------------------
    def _init_styles(self):
        self.st_card = hw.make_flat_style(COL_CARD, COL_BORDER, COL_TEXT, radius=8, pad=10, border_w=2)
        self.st_card_focus = hw.make_flat_style(COL_CARD, COL_FOCUS, COL_TEXT, radius=8, pad=10, border_w=2)
        self.st_card_pr = hw.make_flat_style(COL_CARD_PR, COL_ACCENT_HI, COL_TEXT, radius=8, pad=10, border_w=2)
        self.st_btn = hw.make_flat_style(COL_SURF2, COL_BORDER, COL_TEXT, radius=6, pad=6, border_w=1)
        self.st_btn_pr = hw.make_flat_style(COL_CARD_PR, COL_ACCENT_HI, COL_TEXT, radius=6, pad=6, border_w=1)
        self.st_btn_pri = hw.make_flat_style(COL_ACCENT, COL_ACCENT_HI, 0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_pri_pr = hw.make_flat_style(0x1D4ED8, 0x93C5FD, 0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_red = hw.make_flat_style(0x7F1D1D, COL_RED, 0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_row = hw.make_flat_style(COL_SURF2, COL_BORDER, COL_TEXT, radius=6, pad=8, border_w=1)
        self.st_row_sel = hw.make_flat_style(0x1E3A5F, COL_FOCUS, 0xFFFFFF, radius=6, pad=8, border_w=2)
        self.st_qm_row = hw.make_flat_style(COL_CARD, COL_BORDER, COL_TEXT, radius=7, pad=8, border_w=1)
        self.st_qm_sel = hw.make_flat_style(0x1B2E4B, COL_FOCUS, 0xFFFFFF, radius=7, pad=8, border_w=2)

    # -------------------- TOP STATUS BAR (42px) --------------------
    def _build_topbar(self):
        bar = lv.obj(self.scr)
        bar.set_size(800, 42)
        bar.set_pos(0, 0)
        bar.set_style_bg_color(lv.color_hex(COL_BAR), 0)
        bar.set_style_bg_opa(lv.OPA.COVER, 0)
        bar.set_style_border_width(1, 0)
        bar.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        bar.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        bar.set_style_radius(0, 0)
        bar.set_style_pad_all(0, 0)
        bar.remove_flag(lv.obj.FLAG.SCROLLABLE)

        # Left brand button (tapping returns Home)
        btn_home = lv.button(bar)
        btn_home.set_size(170, 36)
        btn_home.set_pos(6, 3)
        btn_home.set_style_bg_opa(lv.OPA.TRANSP, 0)
        btn_home.set_style_border_width(0, 0)
        btn_home.set_style_shadow_width(0, 0)
        btn_home.set_style_pad_all(0, 0)
        if self.has_big_icons:
            brand_ico = lv.label(btn_home)
            brand_ico.set_style_text_font(self.f_icon_sm, 0)
            brand_ico.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
            brand_ico.set_text(ICO_TUX)
            brand_ico.align(lv.ALIGN.LEFT_MID, 6, 0)
            self.lbl_brand = lv.label(btn_home)
            self.lbl_brand.set_style_text_font(self.f_ui, 0)
            self.lbl_brand.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            self.lbl_brand.set_text("n770OS")
            self.lbl_brand.align(lv.ALIGN.LEFT_MID, 34, 0)
        else:
            self.lbl_brand = lv.label(btn_home)
            self.lbl_brand.set_style_text_font(self.f_ui, 0)
            self.lbl_brand.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            self.lbl_brand.set_text((ICO_TUX + " n770OS") if self.has_nf else "n770OS")
            self.lbl_brand.align(lv.ALIGN.LEFT_MID, 6, 0)
        btn_home.add_event_cb(lambda _e: self.switch_view("home"), lv.EVENT.CLICKED, None)

        # Center clock
        self.lbl_clock = lv.label(bar)
        self.lbl_clock.set_style_text_font(self.f_ui_lg, 0)
        self.lbl_clock.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_clock.set_text("--:--")
        self.lbl_clock.align(lv.ALIGN.CENTER, -28, 0)

        # Right status cluster: Wi-Fi + BT + Battery (tapping opens Quick Menu)
        btn_qm = lv.button(bar)
        btn_qm.set_size(374, 36)
        btn_qm.set_pos(420, 3)
        btn_qm.set_style_bg_opa(lv.OPA.TRANSP, 0)
        btn_qm.set_style_border_width(0, 0)
        btn_qm.set_style_shadow_width(0, 0)
        btn_qm.set_style_pad_all(0, 0)
        btn_qm.add_event_cb(lambda _e: self.toggle_quick_menu(), lv.EVENT.CLICKED, None)

        self.lbl_top_bat = lv.label(btn_qm)
        self.lbl_top_bat.set_style_text_font(self.f_ui, 0)
        self.lbl_top_bat.set_style_text_color(lv.color_hex(COL_GREEN), 0)
        self.lbl_top_bat.set_text("--%")
        self.lbl_top_bat.align(lv.ALIGN.RIGHT_MID, -6, 0)

        self.lbl_top_bt = lv.label(btn_qm)
        self.lbl_top_bt.set_style_text_font(self.f_icon_sm if self.has_big_icons else self.f_ui_sm, 0)
        self.lbl_top_bt.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_top_bt.set_text(ICO_BT if self.has_big_icons else "BT")
        self.lbl_top_bt.align(lv.ALIGN.RIGHT_MID, -172, 0)

        self.lbl_top_wifi_ico = lv.label(btn_qm)
        self.lbl_top_wifi_ico.set_style_text_font(self.f_icon_sm if self.has_big_icons else self.f_ui_sm, 0)
        self.lbl_top_wifi_ico.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_top_wifi_ico.set_text(ICO_WIFI if (self.has_big_icons or self.has_nf) else "")
        self.lbl_top_wifi_ico.align(lv.ALIGN.RIGHT_MID, -206, 0)

        self.lbl_top_wifi = lv.label(btn_qm)
        self.lbl_top_wifi.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_top_wifi.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_top_wifi.set_text("")
        self.lbl_top_wifi.align(lv.ALIGN.RIGHT_MID, -238, 0)

    # -------------------- BOTTOM CONTEXT-AWARE KEY HINT BAR (34px) --------------------
    def _build_footer(self):
        foot = lv.obj(self.scr)
        foot.set_size(800, 34)
        foot.set_pos(0, 446)
        foot.set_style_bg_color(lv.color_hex(COL_FOOT), 0)
        foot.set_style_bg_opa(lv.OPA.COVER, 0)
        foot.set_style_border_width(1, 0)
        foot.set_style_border_side(lv.BORDER_SIDE.TOP, 0)
        foot.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        foot.set_style_radius(0, 0)
        foot.set_style_pad_all(0, 0)
        foot.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_footer = lv.label(foot)
        self.lbl_footer.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_footer.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_footer.align(lv.ALIGN.CENTER, 0, 0)

    def _update_footer_hints(self):
        if self.pw_modal_open:
            txt = "[Type] Password   [OK] Connect   [Back] Cancel"
        elif self.qm_open:
            txt = "[Up/Dn] Select  [Lt/Rt] Adjust  [OK] Toggle  [Back/Menu] Close"
        elif self.active_view == "home":
            txt = "[D-Pad] Move  [OK] Open  [Menu] Quick Menu  [Zoom] Bright  [Pwr] Sleep"
        elif self.active_view == "settings":
            txt = "[D-Pad] Move  [OK] Open  [Menu] Quick Menu  [Back] Home"
        elif self.active_view == "terminal":
            txt = "[Up/Dn] Page  [Zoom] Font  [Full] KB  [Menu] Menu  [Back] Back"
        elif self.active_view == "wifi":
            txt = "[Up/Dn] Select  [OK] Connect  [Menu] Menu  [Back] Back  [Home] Home"
        elif self.active_view == "bluetooth":
            txt = "[Up/Dn] Select  [OK] Connect  [Menu] Menu  [Back] Back  [Home] Home"
        elif self.active_view == "mastodon" and self.mastodon is not None:
            txt = self.mastodon.get_footer_hint()
        elif self.active_view == "youtube" and self.youtube is not None:
            txt = self.youtube.get_footer_hint()
        else:
            txt = "[Zoom] Bright  [OK] Refresh  [Menu] Menu  [Back] Back  [Home] Home"
        self.lbl_footer.set_text(txt)

    # -------------------- HOME LAUNCHER VIEW (3 + 2 GRID) --------------------
    def _build_home_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_home = v

        tiles_def = [
            ("youtube",  "YT", "YouTube", "Video · ALSA Audio", 0xEF4444),
            ("mastodon", "M", "Mastodon", "Fediverse · Photos", 0x6364FF),
            ("netsurf",  ICO_WEB if (self.has_big_icons or self.has_nf) else "NET", "NetSurf", "Web Browser", COL_TEXT),
            ("terminal", ICO_TERM if (self.has_big_icons or self.has_nf) else ">_", "Terminal", "ash · JetBrains NF", COL_TEXT),
            ("settings", ICO_GEAR if (self.has_big_icons or self.has_nf) else "SET", "Settings", "Wi-Fi · BT · System", COL_ACCENT_HI),
        ]
        self.home_tile_ids = [t[0] for t in tiles_def]
        self.home_tiles = []
        self.home_subs = {}
        self.home_icons = {}

        # Spacious centered 3 + 2 launcher grid in 800x404
        tw, th = 230, 166
        gx, gy = 20, 18
        x0_top = (800 - (3 * tw + 2 * gx)) // 2
        x0_bot = (800 - (2 * tw + 1 * gx)) // 2
        y0 = (404 - (2 * th + gy)) // 2

        for idx, (tid, ico, title, sub, icol) in enumerate(tiles_def):
            if idx < 3:
                col = idx
                row = 0
                tx = x0_top + col * (tw + gx)
            else:
                col = idx - 3
                row = 1
                tx = x0_bot + col * (tw + gx)
            card = lv.button(v)
            card.set_size(tw, th)
            card.set_pos(tx, y0 + row * (th + gy))
            card.add_style(self.st_card, 0)
            card.add_style(self.st_card_pr, lv.STATE.PRESSED)
            card.remove_flag(lv.obj.FLAG.SCROLLABLE)

            if tid == "youtube":
                badge = lv.obj(card)
                badge.set_size(68, 48)
                badge.set_style_bg_color(lv.color_hex(0xEF4444), 0)
                badge.set_style_bg_opa(lv.OPA.COVER, 0)
                badge.set_style_radius(13, 0)
                badge.set_style_border_color(lv.color_hex(0xF87171), 0)
                badge.set_style_border_width(2, 0)
                badge.set_style_pad_all(0, 0)
                badge.align(lv.ALIGN.TOP_MID, 0, 18)
                badge.remove_flag(lv.obj.FLAG.SCROLLABLE)
                badge.remove_flag(lv.obj.FLAG.CLICKABLE)

                # Crisp geometric white play triangle centered inside 64x44 inner area
                for step in range(5):
                    bar = lv.obj(badge)
                    bar.set_size(4, 22 - step * 4)
                    bar.set_pos(24 + step * 4, 11 + step * 2)
                    bar.set_style_bg_color(lv.color_hex(0xFFFFFF), 0)
                    bar.set_style_bg_opa(lv.OPA.COVER, 0)
                    bar.set_style_radius(1, 0)
                    bar.set_style_border_width(0, 0)
                    bar.set_style_pad_all(0, 0)
                    bar.remove_flag(lv.obj.FLAG.SCROLLABLE)
                    bar.remove_flag(lv.obj.FLAG.CLICKABLE)
                li = badge
            elif tid == "mastodon":
                badge = lv.obj(card)
                badge.set_size(60, 60)
                badge.set_style_bg_color(lv.color_hex(0x6364FF), 0)
                badge.set_style_bg_opa(lv.OPA.COVER, 0)
                badge.set_style_radius(15, 0)
                badge.set_style_border_color(lv.color_hex(0x818CF8), 0)
                badge.set_style_border_width(2, 0)
                badge.set_style_pad_all(0, 0)
                badge.align(lv.ALIGN.TOP_MID, 0, 12)
                badge.remove_flag(lv.obj.FLAG.SCROLLABLE)
                badge.remove_flag(lv.obj.FLAG.CLICKABLE)

                # Bold crisp geometric Mastodon 'm' emblem (38x32 inside 56x56 inner area)
                m_body = lv.obj(badge)
                m_body.set_size(38, 32)
                m_body.set_pos(9, 12)
                m_body.set_style_bg_color(lv.color_hex(0xFFFFFF), 0)
                m_body.set_style_bg_opa(lv.OPA.COVER, 0)
                m_body.set_style_radius(11, 0)
                m_body.set_style_border_width(0, 0)
                m_body.set_style_pad_all(0, 0)
                m_body.remove_flag(lv.obj.FLAG.SCROLLABLE)
                m_body.remove_flag(lv.obj.FLAG.CLICKABLE)

                for cx in (16, 33):
                    cut = lv.obj(badge)
                    cut.set_size(7, 24)
                    cut.set_pos(cx, 22)
                    cut.set_style_bg_color(lv.color_hex(0x6364FF), 0)
                    cut.set_style_bg_opa(lv.OPA.COVER, 0)
                    cut.set_style_radius(4, 0)
                    cut.set_style_border_width(0, 0)
                    cut.set_style_pad_all(0, 0)
                    cut.remove_flag(lv.obj.FLAG.SCROLLABLE)
                    cut.remove_flag(lv.obj.FLAG.CLICKABLE)
                li = badge
            else:
                li = lv.label(card)
                li.set_style_text_font(self.f_icon, 0)
                li.set_style_text_color(lv.color_hex(icol), 0)
                li.set_text(ico)
                li.align(lv.ALIGN.TOP_MID, 0, 10)

            lt = lv.label(card)
            lt.set_style_text_font(self.f_ui_lg, 0)
            lt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            lt.set_text(title)
            lt.align(lv.ALIGN.BOTTOM_MID, 0, -34)

            ls = lv.label(card)
            ls.set_style_text_font(self.f_ui_sm, 0)
            ls.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            ls.set_text(sub)
            ls.align(lv.ALIGN.BOTTOM_MID, 0, -6)

            card.add_event_cb(lambda _e, i=idx: self._on_home_tile_click(i), lv.EVENT.CLICKED, None)
            self.home_tiles.append(card)
            self.home_subs[tid] = ls
            self.home_icons[tid] = li

        self._update_home_focus()

    def _update_home_focus(self):
        for i, card in enumerate(self.home_tiles):
            if i == self.home_focus:
                card.set_style_border_color(lv.color_hex(COL_FOCUS), 0)
                card.set_style_border_width(2, 0)
                card.set_style_bg_color(lv.color_hex(0x1E2C42), 0)
            else:
                card.set_style_border_color(lv.color_hex(COL_BORDER), 0)
                card.set_style_border_width(2, 0)
                card.set_style_bg_color(lv.color_hex(COL_CARD), 0)

    def _on_home_tile_click(self, idx):
        self.home_focus = idx
        self._update_home_focus()
        self._launch_home_tile(idx)

    def _launch_home_tile(self, idx):
        tid = self.home_tile_ids[idx]
        if tid == "netsurf":
            self._launch_netsurf()
        else:
            self.switch_view(tid)

    # -------------------- SETTINGS VIEW (2x2 GRID: WI-FI, BT, SYSTEM, POWER) --------------------
    def _build_settings_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_settings = v

        hdr = lv.obj(v)
        hdr.set_size(754, 34)
        hdr.set_pos(23, 10)
        hdr.set_style_bg_opa(lv.OPA.TRANSP, 0)
        hdr.set_style_border_width(0, 0)
        hdr.set_style_pad_all(0, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        if self.has_big_icons:
            sico = lv.label(hdr)
            sico.set_style_text_font(self.f_icon_sm, 0)
            sico.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
            sico.set_text(ICO_GEAR)
            sico.align(lv.ALIGN.LEFT_MID, 0, 0)
            stitle = lv.label(hdr)
            stitle.set_style_text_font(self.f_ui_lg, 0)
            stitle.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            stitle.set_text("Settings")
            stitle.align(lv.ALIGN.LEFT_MID, 30, 0)
        else:
            stitle = lv.label(hdr)
            stitle.set_style_text_font(self.f_ui_lg, 0)
            stitle.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            stitle.set_text("Settings")
            stitle.align(lv.ALIGN.LEFT_MID, 0, 0)

        btn_back = lv.button(hdr)
        btn_back.set_size(96, 30)
        btn_back.align(lv.ALIGN.RIGHT_MID, 0, 0)
        btn_back.add_style(self.st_btn, 0)
        btn_back.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        bl = lv.label(btn_back)
        bl.set_style_text_font(self.f_ui_sm, 0)
        bl.set_text("< Home")
        bl.center()
        btn_back.add_event_cb(lambda _e: self.switch_view("home"), lv.EVENT.CLICKED, None)

        cards_def = [
            ("wifi",      ICO_WIFI if (self.has_big_icons or self.has_nf) else "WIFI", "Wi-Fi", "Scanning...", COL_TEXT),
            ("bluetooth", ICO_BT if self.has_big_icons else "BT", "Bluetooth", "Off", COL_MUTED),
            ("system",    ICO_CHIP if (self.has_big_icons or self.has_nf) else "SYS", "System", "RAM · Power · Info", COL_TEXT),
            ("power",     ICO_PWR if (self.has_big_icons or self.has_nf) else "PWR", "Power", "Sleep · Off · Reboot", COL_RED),
        ]
        self.settings_tile_ids = [c[0] for c in cards_def]
        self.settings_tiles = []
        self.settings_subs = {}
        self.settings_icons = {}

        tw, th = 368, 162
        gx, gy = 18, 16
        x0 = (800 - (2 * tw + gx)) // 2
        y0 = 52

        for idx, (cid, ico, title, sub, icol) in enumerate(cards_def):
            col = idx % 2
            row = idx // 2
            card = lv.button(v)
            card.set_size(tw, th)
            card.set_pos(x0 + col * (tw + gx), y0 + row * (th + gy))
            card.add_style(self.st_card, 0)
            card.add_style(self.st_card_pr, lv.STATE.PRESSED)
            card.remove_flag(lv.obj.FLAG.SCROLLABLE)

            li = lv.label(card)
            li.set_style_text_font(self.f_icon, 0)
            li.set_style_text_color(lv.color_hex(icol), 0)
            li.set_text(ico)
            li.align(lv.ALIGN.TOP_MID, 0, 8)

            lt = lv.label(card)
            lt.set_style_text_font(self.f_ui_lg, 0)
            lt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            lt.set_text(title)
            lt.align(lv.ALIGN.BOTTOM_MID, 0, -32)

            ls = lv.label(card)
            ls.set_style_text_font(self.f_ui_sm, 0)
            ls.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            ls.set_text(sub)
            ls.align(lv.ALIGN.BOTTOM_MID, 0, -4)

            card.add_event_cb(lambda _e, i=idx: self._on_settings_tile_click(i), lv.EVENT.CLICKED, None)
            self.settings_tiles.append(card)
            self.settings_subs[cid] = ls
            self.settings_icons[cid] = li

        self._update_settings_focus()

    def _update_settings_focus(self):
        for i, card in enumerate(self.settings_tiles):
            if i == self.settings_focus:
                card.set_style_border_color(lv.color_hex(COL_FOCUS), 0)
                card.set_style_border_width(2, 0)
                card.set_style_bg_color(lv.color_hex(0x1E2C42), 0)
            else:
                card.set_style_border_color(lv.color_hex(COL_BORDER), 0)
                card.set_style_border_width(2, 0)
                card.set_style_bg_color(lv.color_hex(COL_CARD), 0)

    def _on_settings_tile_click(self, idx):
        self.settings_focus = idx
        self._update_settings_focus()
        self._launch_settings_tile(idx)

    def _launch_settings_tile(self, idx):
        cid = self.settings_tile_ids[idx]
        if cid == "power":
            self.open_quick_menu(focus_idx=4)
        else:
            self.switch_view(cid)

    # -------------------- SYSTEM & POWER VIEW --------------------
    def _build_system_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_system = v

        card = lv.obj(v)
        card.set_size(768, 224)
        card.set_pos(16, 14)
        card.add_style(self.st_card, 0)
        card.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_kern = lv.label(card)
        self.lbl_kern.set_style_text_font(self.f_ui, 0)
        self.lbl_kern.set_text("Kernel: " + read_kernel_version() + " (OMAP1710 ARM926EJ-S)")
        self.lbl_kern.set_pos(4, 2)

        self.lbl_mem = lv.label(card)
        self.lbl_mem.set_style_text_font(self.f_ui, 0)
        self.lbl_mem.set_pos(4, 34)

        self.lbl_net = lv.label(card)
        self.lbl_net.set_style_text_font(self.f_ui, 0)
        self.lbl_net.set_pos(4, 66)

        self.lbl_touch = lv.label(card)
        self.lbl_touch.set_style_text_font(self.f_ui, 0)
        self.lbl_touch.set_text("Touch: " + self.touch_status)
        self.lbl_touch.set_pos(4, 98)

        self.lbl_bat = lv.label(card)
        self.lbl_bat.set_style_text_font(self.f_ui, 0)
        self.lbl_bat.set_text("Power: probing...")
        self.lbl_bat.set_pos(4, 130)

        self.lbl_up = lv.label(card)
        self.lbl_up.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_up.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_up.set_pos(4, 166)

        # Backlight control card
        bl_card = lv.obj(v)
        bl_card.set_size(768, 68)
        bl_card.set_pos(16, 250)
        bl_card.add_style(self.st_card, 0)
        bl_card.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_sys_bl = lv.label(bl_card)
        self.lbl_sys_bl.set_style_text_font(self.f_ui, 0)
        self.lbl_sys_bl.set_text("Backlight: %d%%" % self.brightness_pct)
        self.lbl_sys_bl.align(lv.ALIGN.LEFT_MID, 4, 0)

        b_dn = lv.button(bl_card)
        b_dn.set_size(82, 40)
        b_dn.set_pos(240, 4)
        b_dn.add_style(self.st_btn, 0)
        l_dn = lv.label(b_dn)
        l_dn.set_style_text_font(self.f_ui, 0)
        l_dn.set_text("-10%")
        l_dn.center()
        b_dn.add_event_cb(lambda _e: self.adjust_brightness(-10), lv.EVENT.CLICKED, None)

        b_up = lv.button(bl_card)
        b_up.set_size(82, 40)
        b_up.set_pos(332, 4)
        b_up.add_style(self.st_btn, 0)
        l_up = lv.label(b_up)
        l_up.set_style_text_font(self.f_ui, 0)
        l_up.set_text("+10%")
        l_up.center()
        b_up.add_event_cb(lambda _e: self.adjust_brightness(10), lv.EVENT.CLICKED, None)

        self.btn_tap = lv.button(bl_card)
        self.btn_tap.set_size(210, 40)
        self.btn_tap.set_pos(522, 4)
        self.btn_tap.add_style(self.st_btn_pri, 0)
        self.btn_tap_lbl = lv.label(self.btn_tap)
        self.btn_tap_lbl.set_style_text_font(self.f_ui, 0)
        self.btn_tap_lbl.set_text("Tap Test: 0")
        self.btn_tap_lbl.center()
        self.btn_tap.add_event_cb(self._on_tap_test, lv.EVENT.CLICKED, None)

        # Bottom action buttons
        btn_slp = lv.button(v)
        btn_slp.set_size(240, 62)
        btn_slp.set_pos(16, 334)
        btn_slp.add_style(self.st_btn, 0)
        btn_slp.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        lslp = lv.label(btn_slp)
        lslp.set_style_text_font(self.f_ui, 0)
        lslp.set_text("Screen Sleep")
        lslp.center()
        btn_slp.add_event_cb(lambda _e: self.set_screen_off(True), lv.EVENT.CLICKED, None)

        btn_rb = lv.button(v)
        btn_rb.set_size(240, 62)
        btn_rb.set_pos(280, 334)
        btn_rb.add_style(self.st_btn, 0)
        btn_rb.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        rbl = lv.label(btn_rb)
        rbl.set_style_text_font(self.f_ui, 0)
        rbl.set_text("Reboot")
        rbl.center()
        btn_rb.add_event_cb(lambda _e: os.system("sync && reboot &"), lv.EVENT.CLICKED, None)

        btn_po = lv.button(v)
        btn_po.set_size(240, 62)
        btn_po.set_pos(544, 334)
        btn_po.add_style(self.st_btn_red, 0)
        pol = lv.label(btn_po)
        pol.set_style_text_font(self.f_ui, 0)
        pol.set_text((ICO_PWR + " Power Off") if self.has_nf else "Power Off")
        pol.center()
        btn_po.add_event_cb(lambda _e: self._do_poweroff(), lv.EVENT.CLICKED, None)

    def _on_tap_test(self, _e):
        self.tap_count += 1
        self.btn_tap_lbl.set_text("Tap Test: %d" % self.tap_count)

    # -------------------- WI-FI MANAGER VIEW --------------------
    def _build_wifi_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_wifi = v

        hdr = lv.obj(v)
        hdr.set_size(468, 34)
        hdr.set_pos(12, 10)
        hdr.set_style_bg_opa(lv.OPA.TRANSP, 0)
        hdr.set_style_border_width(0, 0)
        hdr.set_style_pad_all(0, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_wifi_hdr = lv.label(hdr)
        self.lbl_wifi_hdr.set_style_text_font(self.f_ui, 0)
        self.lbl_wifi_hdr.set_text("Wi-Fi")
        self.lbl_wifi_hdr.align(lv.ALIGN.LEFT_MID, 0, 0)

        btn_wpwr = lv.button(hdr)
        btn_wpwr.set_size(112, 32)
        btn_wpwr.align(lv.ALIGN.RIGHT_MID, -104, 0)
        btn_wpwr.add_style(self.st_btn, 0)
        btn_wpwr.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        self.lbl_wifi_pwr = lv.label(btn_wpwr)
        self.lbl_wifi_pwr.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_wifi_pwr.set_text("Wi-Fi ON")
        self.lbl_wifi_pwr.center()
        btn_wpwr.add_event_cb(lambda _e: self._on_wifi_toggle_power(), lv.EVENT.CLICKED, None)

        btn_scan = lv.button(hdr)
        btn_scan.set_size(96, 32)
        btn_scan.align(lv.ALIGN.RIGHT_MID, 0, 0)
        btn_scan.add_style(self.st_btn_pri, 0)
        btn_scan.add_style(self.st_btn_pri_pr, lv.STATE.PRESSED)
        sl = lv.label(btn_scan)
        sl.set_style_text_font(self.f_ui_sm, 0)
        sl.set_text("Scan")
        sl.center()
        btn_scan.add_event_cb(lambda _e: self.start_wifi_scan(), lv.EVENT.CLICKED, None)

        self.wifi_list = lv.obj(v)
        self.wifi_list.set_size(468, 352)
        self.wifi_list.set_pos(12, 48)
        self.wifi_list.add_style(self.st_card, 0)
        self.wifi_list.set_style_pad_all(8, 0)
        self.wifi_list.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        self.wifi_list.set_style_pad_row(8, 0)

        right = lv.obj(v)
        right.set_size(296, 390)
        right.set_pos(492, 10)
        right.add_style(self.st_card, 0)
        right.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_det_ssid = lv.label(right)
        self.lbl_det_ssid.set_style_text_font(self.f_ui_lg, 0)
        self.lbl_det_ssid.set_text("No Network Selected")
        self.lbl_det_ssid.set_pos(0, 0)

        self.lbl_det_info = lv.label(right)
        self.lbl_det_info.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_det_info.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_det_info.set_width(268)
        self.lbl_det_info.set_pos(0, 32)

        self.lbl_wifi_msg = lv.label(right)
        self.lbl_wifi_msg.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_wifi_msg.set_width(268)
        self.lbl_wifi_msg.set_pos(0, 146)

        btn_conn = lv.button(right)
        btn_conn.set_size(268, 44)
        btn_conn.set_pos(0, 208)
        btn_conn.add_style(self.st_btn_pri, 0)
        btn_conn.add_style(self.st_btn_pri_pr, lv.STATE.PRESSED)
        cl = lv.label(btn_conn)
        cl.set_style_text_font(self.f_ui, 0)
        cl.set_text("Connect / Key")
        cl.center()
        btn_conn.add_event_cb(lambda _e: self._open_pw_modal(), lv.EVENT.CLICKED, None)

        btn_add = lv.button(right)
        btn_add.set_size(268, 40)
        btn_add.set_pos(0, 262)
        btn_add.add_style(self.st_btn, 0)
        btn_add.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        al = lv.label(btn_add)
        al.set_style_text_font(self.f_ui_sm, 0)
        al.set_text("Add / Edit SSID Manually")
        al.center()
        btn_add.add_event_cb(lambda _e: self._open_pw_modal(manual=True), lv.EVENT.CLICKED, None)

        btn_disc = lv.button(right)
        btn_disc.set_size(128, 40)
        btn_disc.set_pos(0, 314)
        btn_disc.add_style(self.st_btn_red, 0)
        dl = lv.label(btn_disc)
        dl.set_style_text_font(self.f_ui_sm, 0)
        dl.set_text("Disconnect")
        dl.center()
        btn_disc.add_event_cb(self._on_wifi_disconnect, lv.EVENT.CLICKED, None)

        btn_fgt = lv.button(right)
        btn_fgt.set_size(128, 40)
        btn_fgt.set_pos(140, 314)
        btn_fgt.add_style(self.st_btn, 0)
        btn_fgt.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        fl = lv.label(btn_fgt)
        fl.set_style_text_font(self.f_ui_sm, 0)
        fl.set_text("Forget")
        fl.center()
        btn_fgt.add_event_cb(self._on_wifi_forget, lv.EVENT.CLICKED, None)

    def _on_wifi_toggle_power(self):
        self.wifi_op = None
        en = wifi.is_enabled()
        new_on = not en
        ok, msg = wifi.set_enabled(new_on)
        self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_GREEN if (ok and new_on) else COL_AMBER), 0)
        self.lbl_wifi_msg.set_text(msg)
        if not new_on:
            self.wifi_status_cache = {
                "iface_present": wifi.has_wlan_iface(),
                "fw_present": wifi.has_firmware(),
                "enabled": False,
                "state": "OFF",
                "ssid": "-",
                "ip": "-",
                "summary": "Off",
            }
            self._populate_wifi_list([])
        else:
            self.wifi_status_cache["enabled"] = True
            self.wifi_status_cache["state"] = "IDLE"
            self.wifi_status_cache["summary"] = "wlan0: idle"
            self._populate_wifi_list(wifi.read_scan_results())
        self._paint_topbar_and_home(read_mem_info(), read_battery_info())
        if self.qm_open:
            self._refresh_qm_values()
        lv.refr_now(self.disp)
        self._trigger_bg_status(force=True)
        if ok and new_on:
            self.start_wifi_scan()

    def start_wifi_scan(self):
        if self.wifi_op is not None:
            return
        if not wifi.has_wlan_iface():
            self.refresh_wifi_list()
            return
        if not wifi.is_enabled():
            wifi.set_enabled(True)
        self.wifi_op = "scan"
        self.wifi_op_start = time.ticks_ms()
        self.wifi_last_poll = 0
        self.wifi_spin_i = 0
        self.lbl_wifi_pwr.set_text("Wi-Fi ON")
        self.lbl_wifi_hdr.set_text("Wi-Fi [|] Scan")
        self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_wifi_msg.set_text("[|] Scanning 2.4 GHz Wi-Fi...")
        lv.refr_now(self.disp)
        wifi.start_scan_async()

    def _populate_wifi_list(self, nets):
        self.wifi_list.clean()
        self.wifi_rows = []
        self.networks = nets
        wst = self.wifi_status_cache
        w_on = wifi.is_enabled()
        self.lbl_wifi_pwr.set_text("Wi-Fi ON" if w_on else "Wi-Fi OFF")

        if not wifi.has_wlan_iface():
            self.lbl_wifi_hdr.set_text("Wi-Fi (absent)")
            lbl = lv.label(self.wifi_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            lbl.set_width(430)
            lbl.set_text("No wlan0 interface detected.\nCheck /lib/firmware/3826.arm.")
            self.lbl_det_ssid.set_text("No Wi-Fi Hardware")
            self.lbl_det_info.set_text("USB Ethernet (usb0) active.")
            return

        if not w_on:
            self.lbl_wifi_hdr.set_text("Wi-Fi (Off)")
            lbl = lv.label(self.wifi_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lbl.set_width(430)
            lbl.set_text("Wi-Fi radio is OFF.\n\nTap Wi-Fi OFF or Scan\nto turn radio back on.")
            self.lbl_det_ssid.set_text("Wi-Fi Disabled")
            self.lbl_det_info.set_text("Radio: Powered Off\nSaves battery power.")
            return

        self.lbl_wifi_hdr.set_text("Wi-Fi")
        if not self.networks:
            lbl = lv.label(self.wifi_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lbl.set_text("No networks found.\nTap Scan to search.")
        else:
            for idx, net in enumerate(self.networks):
                row = lv.button(self.wifi_list)
                row.set_size(446, 46)
                row.add_style(self.st_row, 0)
                row.remove_flag(lv.obj.FLAG.SCROLLABLE)

                is_conn = wst["state"] == "COMPLETED" and wst["ssid"] == net["ssid"]
                tag = "* " if is_conn else ("+ " if net["saved"] else "  ")
                rl = lv.label(row)
                rl.set_style_text_font(self.f_ui, 0)
                rl.set_text(tag + net["ssid"][:22])
                rl.align(lv.ALIGN.LEFT_MID, 2, 0)

                rr = lv.label(row)
                rr.set_style_text_font(self.f_ui_sm, 0)
                rr.set_style_text_color(lv.color_hex(COL_GREEN if net["signal"] > -65 else COL_MUTED), 0)
                rr.set_text("%s  %ddBm" % (net["security"], net["signal"]))
                rr.align(lv.ALIGN.RIGHT_MID, -2, 0)

                row.add_event_cb(lambda _e, i=idx: self._select_network(i), lv.EVENT.CLICKED, None)
                self.wifi_rows.append(row)

            if self.wifi_sel >= len(self.networks):
                self.wifi_sel = 0
            self._select_network(self.wifi_sel)

        self._update_wifi_details(wst)

    def refresh_wifi_list(self):
        nets = wifi.read_scan_results() if wifi.has_wlan_iface() else []
        self._populate_wifi_list(nets)

    def _select_network(self, idx):
        if not self.networks:
            return
        idx = max(0, min(len(self.networks) - 1, idx))
        self.wifi_sel = idx
        for i, row in enumerate(self.wifi_rows):
            row.remove_style(self.st_row_sel, 0)
            row.remove_style(self.st_row, 0)
            row.add_style(self.st_row_sel if i == idx else self.st_row, 0)
        self.wifi_rows[idx].scroll_to_view(False)
        self._update_wifi_details(self.wifi_status_cache)

    def _update_wifi_details(self, wst):
        if self.networks and 0 <= self.wifi_sel < len(self.networks):
            net = self.networks[self.wifi_sel]
            self.lbl_det_ssid.set_text(net["ssid"][:22])
            self.lbl_det_info.set_text(
                "Security: %s\nSignal: %d dBm\nSaved: %s\nStatus: %s\nIP: %s"
                % (net["security"], net["signal"], "Yes" if net["saved"] else "No", wst["state"], wst["ip"])
            )
        else:
            self.lbl_det_ssid.set_text(wst["ssid"] or "Not Connected")
            self.lbl_det_info.set_text("Status: %s\nIP: %s" % (wst["state"], wst["ip"]))

    def _on_wifi_disconnect(self, _e):
        self.wifi_op = None
        wifi.disconnect_network()
        self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_wifi_msg.set_text("Disconnected.")
        self.refresh_wifi_list()
        self.refresh_status()

    def _on_wifi_forget(self, _e):
        if self.networks and 0 <= self.wifi_sel < len(self.networks):
            ssid = self.networks[self.wifi_sel]["ssid"]
            wifi.forget_network(ssid)
            self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            self.lbl_wifi_msg.set_text("Forgot '%s'." % ssid)
            self.refresh_wifi_list()
            self.refresh_status()

    def _poll_wifi_op(self, now):
        if self.wifi_op is None:
            return
        if time.ticks_diff(now, self.wifi_last_poll) < 250:
            return
        self.wifi_last_poll = now
        frames = ("|", "/", "-", "\\")
        sp = frames[self.wifi_spin_i % 4]
        self.wifi_spin_i += 1
        elapsed = time.ticks_diff(now, self.wifi_op_start)

        if self.wifi_op == "scan":
            self.lbl_wifi_hdr.set_text("Wi-Fi [%s] Scan" % sp)
            self.lbl_wifi_msg.set_text("[%s] Scanning 2.4 GHz... (%ds)" % (sp, elapsed // 1000))
            if wifi.scan_done() or elapsed >= 5000:
                self.wifi_op = None
                nets = wifi.read_scan_results()
                self._populate_wifi_list(nets)
                self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_GREEN if nets else COL_AMBER), 0)
                self.lbl_wifi_msg.set_text("Found %d network(s)." % len(nets))
        elif self.wifi_op == "connect":
            self._read_bg_status()
            self._trigger_bg_status(force=(elapsed % 1500 < 300))
            wst = self.wifi_status_cache
            st = wst["state"]
            step = {
                "SCANNING": "Searching for AP...",
                "AUTHENTICATING": "Authenticating...",
                "ASSOCIATING": "Associating...",
                "4WAY_HANDSHAKE": "WPA2 handshake...",
                "GROUP_HANDSHAKE": "Key exchange...",
                "COMPLETED": "Getting IP (DHCP)...",
            }.get(st, "Connecting (%s)..." % st)

            self.lbl_wifi_hdr.set_text("Wi-Fi [%s] %s" % (sp, st))
            self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            self.lbl_wifi_msg.set_text("[%s] %s\n%s (%ds)" % (sp, self.wifi_op_ssid, step, elapsed // 1000))

            if wst["state"] == "COMPLETED" and wst["ip"] != "-":
                self.wifi_op = None
                self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_GREEN), 0)
                self.lbl_wifi_msg.set_text("Connected!\nIP: %s" % wst["ip"])
                self.refresh_wifi_list()
                self.refresh_status()
            elif elapsed >= 20000:
                self.wifi_op = None
                self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_RED), 0)
                self.lbl_wifi_msg.set_text("Timed out (%s).\nCheck password." % st)
                self.refresh_wifi_list()
                self.refresh_status()

    # -------------------- BLUETOOTH MANAGER VIEW --------------------
    def _build_bt_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_bt = v

        hdr = lv.obj(v)
        hdr.set_size(468, 34)
        hdr.set_pos(12, 10)
        hdr.set_style_bg_opa(lv.OPA.TRANSP, 0)
        hdr.set_style_border_width(0, 0)
        hdr.set_style_pad_all(0, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_bt_hdr = lv.label(hdr)
        self.lbl_bt_hdr.set_style_text_font(self.f_ui, 0)
        self.lbl_bt_hdr.set_text("Bluetooth")
        self.lbl_bt_hdr.align(lv.ALIGN.LEFT_MID, 0, 0)

        btn_bt_pwr = lv.button(hdr)
        btn_bt_pwr.set_size(94, 32)
        btn_bt_pwr.align(lv.ALIGN.RIGHT_MID, -106, 0)
        btn_bt_pwr.add_style(self.st_btn, 0)
        self.lbl_bt_pwr = lv.label(btn_bt_pwr)
        self.lbl_bt_pwr.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_bt_pwr.set_text("Power")
        self.lbl_bt_pwr.center()
        btn_bt_pwr.add_event_cb(lambda _e: self._on_bt_toggle_power(), lv.EVENT.CLICKED, None)

        btn_bt_scan = lv.button(hdr)
        btn_bt_scan.set_size(98, 32)
        btn_bt_scan.align(lv.ALIGN.RIGHT_MID, 0, 0)
        btn_bt_scan.add_style(self.st_btn_pri, 0)
        ls = lv.label(btn_bt_scan)
        ls.set_style_text_font(self.f_ui_sm, 0)
        ls.set_text("Search")
        ls.center()
        btn_bt_scan.add_event_cb(lambda _e: self.start_bt_scan(), lv.EVENT.CLICKED, None)

        self.bt_list = lv.obj(v)
        self.bt_list.set_size(468, 352)
        self.bt_list.set_pos(12, 48)
        self.bt_list.add_style(self.st_card, 0)
        self.bt_list.set_style_pad_all(8, 0)
        self.bt_list.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        self.bt_list.set_style_pad_row(8, 0)

        right = lv.obj(v)
        right.set_size(296, 390)
        right.set_pos(492, 10)
        right.add_style(self.st_card, 0)
        right.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_bt_name = lv.label(right)
        self.lbl_bt_name.set_style_text_font(self.f_ui_lg, 0)
        self.lbl_bt_name.set_text("No Device Selected")
        self.lbl_bt_name.set_pos(0, 0)

        self.lbl_bt_info = lv.label(right)
        self.lbl_bt_info.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_bt_info.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_bt_info.set_width(268)
        self.lbl_bt_info.set_pos(0, 34)

        self.lbl_bt_msg = lv.label(right)
        self.lbl_bt_msg.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_bt_msg.set_width(268)
        self.lbl_bt_msg.set_pos(0, 152)

        btn_c = lv.button(right)
        btn_c.set_size(268, 46)
        btn_c.set_pos(0, 224)
        btn_c.add_style(self.st_btn_pri, 0)
        lc = lv.label(btn_c)
        lc.set_style_text_font(self.f_ui, 0)
        lc.set_text("Pair & Connect")
        lc.center()
        btn_c.add_event_cb(lambda _e: self._on_bt_connect(), lv.EVENT.CLICKED, None)

        btn_d = lv.button(right)
        btn_d.set_size(128, 42)
        btn_d.set_pos(0, 286)
        btn_d.add_style(self.st_btn_red, 0)
        ld = lv.label(btn_d)
        ld.set_style_text_font(self.f_ui_sm, 0)
        ld.set_text("Disconnect")
        ld.center()
        btn_d.add_event_cb(lambda _e: self._on_bt_disconnect(), lv.EVENT.CLICKED, None)

        btn_f = lv.button(right)
        btn_f.set_size(128, 42)
        btn_f.set_pos(140, 286)
        btn_f.add_style(self.st_btn, 0)
        lf = lv.label(btn_f)
        lf.set_style_text_font(self.f_ui_sm, 0)
        lf.set_text("Forget")
        lf.center()
        btn_f.add_event_cb(lambda _e: self._on_bt_forget(), lv.EVENT.CLICKED, None)

    def refresh_bt_list(self):
        self.bt_list.clean()
        self.bt_rows = []
        bst = bt.get_status()
        self.bt_status_cache = bst
        self.lbl_bt_pwr.set_text("BT ON" if bst["powered"] else "BT OFF")

        if not bst["available"]:
            self.lbl_bt_hdr.set_text("BT (%s)" % bst["summary"].replace("BT: ", ""))
            lbl = lv.label(self.bt_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            lbl.set_width(436)
            lbl.set_text(
                "TI BRF6150 (Classic BT 1.2)\n\n"
                "BlueZ stack is not installed\n"
                "in this rootfs image."
            )
            self.lbl_bt_name.set_text("TI BRF6150")
            self.lbl_bt_info.set_text("Type: Classic BT 1.2\nStatus: " + bst["summary"])
            return

        if not bst["powered"]:
            self.bt_devs = []
            self.lbl_bt_hdr.set_text("Bluetooth (Off)")
            lbl = lv.label(self.bt_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lbl.set_width(436)
            lbl.set_text(
                "Bluetooth is OFF by default\n"
                "(saves RAM & battery).\n\n"
                "Tap BT OFF or Search\n"
                "to turn Bluetooth on."
            )
            self.lbl_bt_name.set_text("Bluetooth Off")
            self.lbl_bt_info.set_text("TI BRF6150 Classic BT 1.2\nPower: OFF\nStack: Stopped")
            return

        self.lbl_bt_hdr.set_text("BT (%s)" % bst["summary"][:10])
        self.bt_devs = bt.list_devices()
        if not self.bt_devs:
            lbl = lv.label(self.bt_list)
            lbl.set_style_text_font(self.f_ui, 0)
            lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lbl.set_text("No devices yet.\nTap Search to scan.")
            self.lbl_bt_name.set_text("No Devices")
            self.lbl_bt_info.set_text("Power: ON\nTap Search to discover\nnearby Classic BT devices.")
        else:
            for idx, d in enumerate(self.bt_devs):
                row = lv.button(self.bt_list)
                row.set_size(446, 46)
                row.add_style(self.st_row, 0)
                row.remove_flag(lv.obj.FLAG.SCROLLABLE)

                tag = "* " if d["connected"] else ("+ " if d["paired"] else "  ")
                rl = lv.label(row)
                rl.set_style_text_font(self.f_ui, 0)
                rl.set_text(tag + d["name"][:22])
                rl.align(lv.ALIGN.LEFT_MID, 2, 0)

                rr = lv.label(row)
                rr.set_style_text_font(self.f_ui_sm, 0)
                rr.set_style_text_color(lv.color_hex(COL_GREEN if d["connected"] else COL_MUTED), 0)
                rr.set_text("Conn" if d["connected"] else ("Paired" if d["paired"] else d["mac"][-8:]))
                rr.align(lv.ALIGN.RIGHT_MID, -2, 0)

                row.add_event_cb(lambda _e, i=idx: self._select_bt_dev(i), lv.EVENT.CLICKED, None)
                self.bt_rows.append(row)

            if self.bt_sel >= len(self.bt_devs):
                self.bt_sel = 0
            self._select_bt_dev(self.bt_sel)

    def _select_bt_dev(self, idx):
        if not self.bt_devs:
            return
        idx = max(0, min(len(self.bt_devs) - 1, idx))
        self.bt_sel = idx
        for i, row in enumerate(self.bt_rows):
            row.remove_style(self.st_row_sel, 0)
            row.remove_style(self.st_row, 0)
            row.add_style(self.st_row_sel if i == idx else self.st_row, 0)
        self.bt_rows[idx].scroll_to_view(False)
        d = self.bt_devs[idx]
        self.lbl_bt_name.set_text(d["name"][:20])
        self.lbl_bt_info.set_text(
            "MAC: %s\nPaired: %s\nConnected: %s"
            % (d["mac"], "Yes" if d["paired"] else "No", "Yes" if d["connected"] else "No")
        )

    def _on_bt_toggle_power(self):
        if self.bt_op is not None:
            return
        new_on = not self.bt_status_cache.get("powered", False)
        if not bt.set_power_async(new_on):
            self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            self.lbl_bt_msg.set_text("BlueZ not installed.")
            return
        self.bt_op = "power"
        self.bt_op_target = new_on
        self.bt_op_start = time.ticks_ms()
        self.bt_last_poll = 0
        self.bt_spin_i = 0
        self.lbl_bt_pwr.set_text("BT ..." if new_on else "BT OFF")
        self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_bt_msg.set_text("[|] %s Bluetooth..." % ("Starting" if new_on else "Stopping"))
        if self.qm_open:
            self.qm_bt_sub.set_text("Starting..." if new_on else "Stopping...")

    def start_bt_scan(self):
        if self.bt_op is not None:
            return
        if not bt.start_scan_async(6):
            self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            self.lbl_bt_msg.set_text("BT driver / BlueZ not loaded.")
            return
        self.bt_op = "scan"
        self.bt_op_start = time.ticks_ms()
        self.bt_last_poll = 0
        self.bt_spin_i = 0
        self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_bt_msg.set_text("[|] Starting BT & searching...")

    def _on_bt_connect(self):
        if not self.bt_devs or self.bt_sel >= len(self.bt_devs):
            return
        d = self.bt_devs[self.bt_sel]
        if bt.connect_device_async(d["mac"]):
            self.bt_op = "connect"
            self.bt_op_start = time.ticks_ms()
            self.bt_last_poll = 0
            self.bt_spin_i = 0
            self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            self.lbl_bt_msg.set_text("[|] Pairing & connecting\n%s..." % d["name"][:18])

    def _on_bt_disconnect(self):
        if not self.bt_devs or self.bt_sel >= len(self.bt_devs):
            return
        ok, msg = bt.disconnect_device(self.bt_devs[self.bt_sel]["mac"])
        self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_GREEN if ok else COL_RED), 0)
        self.lbl_bt_msg.set_text(msg)
        self.refresh_bt_list()
        self.refresh_status()

    def _on_bt_forget(self):
        if not self.bt_devs or self.bt_sel >= len(self.bt_devs):
            return
        ok, msg = bt.forget_device(self.bt_devs[self.bt_sel]["mac"])
        self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_AMBER if ok else COL_RED), 0)
        self.lbl_bt_msg.set_text(msg)
        self.refresh_bt_list()
        self.refresh_status()

    def _poll_bt_op(self, now):
        if self.bt_op is None:
            return
        if time.ticks_diff(now, self.bt_last_poll) < 250:
            return
        self.bt_last_poll = now
        sp = ("|", "/", "-", "\\")[self.bt_spin_i % 4]
        self.bt_spin_i += 1
        elapsed = time.ticks_diff(now, self.bt_op_start)
        if self.bt_op == "power":
            verb = "Starting" if self.bt_op_target else "Stopping"
            self.lbl_bt_msg.set_text("[%s] %s BT... (%ds)" % (sp, verb, elapsed // 1000))
            done, ok = bt.power_done()
            if done or elapsed >= 12000:
                want_on = self.bt_op_target
                self.bt_op = None
                self.bt_op_target = None
                self.refresh_bt_list()
                self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_GREEN if (done and ok) else COL_AMBER), 0)
                self.lbl_bt_msg.set_text("Bluetooth enabled." if (want_on and self.bt_status_cache["powered"]) else ("Bluetooth disabled." if not want_on else "BT enable timed out."))
                self._paint_topbar_and_home(self._mem_cache, read_battery_info())
                if self.qm_open:
                    self._refresh_qm_values()
                self._trigger_bg_status(force=True)
        elif self.bt_op == "scan":
            self.lbl_bt_msg.set_text("[%s] Searching BT... (%ds)" % (sp, elapsed // 1000))
            if bt.scan_done() or elapsed >= 14000:
                self.bt_op = None
                self.refresh_bt_list()
                self._paint_topbar_and_home(self._mem_cache, read_battery_info())
                self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_GREEN), 0)
                self.lbl_bt_msg.set_text("Found %d device(s)." % len(self.bt_devs))
                self._trigger_bg_status(force=True)
        elif self.bt_op == "connect":
            self.lbl_bt_msg.set_text("[%s] Connecting... (%ds)" % (sp, elapsed // 1000))
            done = False
            try:
                os.stat("/tmp/bt_act.done")
                os.remove("/tmp/bt_act.done")
                done = True
            except OSError:
                pass
            if done or elapsed >= 15000:
                self.bt_op = None
                self.refresh_bt_list()
                self.refresh_status()
                self.lbl_bt_msg.set_style_text_color(lv.color_hex(COL_GREEN), 0)
                self.lbl_bt_msg.set_text("Connect attempt complete.")

    # -------------------- TERMINAL VIEW (JetBrainsMono Nerd Font) --------------------
    def _build_terminal_view(self):
        v = lv.obj(self.scr)
        v.set_size(800, 404)
        v.set_pos(0, 42)
        v.set_style_bg_color(lv.color_hex(0x0A0E14), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.view_term = v

        tbar = lv.obj(v)
        tbar.set_size(800, 32)
        tbar.set_pos(0, 0)
        tbar.set_style_bg_color(lv.color_hex(0x131B26), 0)
        tbar.set_style_bg_opa(lv.OPA.COVER, 0)
        tbar.set_style_border_width(0, 0)
        tbar.set_style_pad_all(0, 0)
        tbar.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.tlbl = lv.label(tbar)
        self.tlbl.set_style_text_font(self.f_ui_sm, 0)
        self.tlbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.tlbl.set_text("/bin/sh [14px NF]")
        self.tlbl.align(lv.ALIGN.LEFT_MID, 10, 0)

        btn_cc = lv.button(tbar)
        btn_cc.set_size(84, 26)
        btn_cc.set_pos(524, 3)
        btn_cc.add_style(self.st_btn_red, 0)
        l_cc = lv.label(btn_cc)
        l_cc.set_style_text_font(self.f_ui_sm, 0)
        l_cc.set_text("Ctrl-C")
        l_cc.center()
        btn_cc.add_event_cb(lambda _e: self._term_send("\x03"), lv.EVENT.CLICKED, None)

        btn_clr = lv.button(tbar)
        btn_clr.set_size(74, 26)
        btn_clr.set_pos(616, 3)
        btn_clr.add_style(self.st_btn, 0)
        l_clr = lv.label(btn_clr)
        l_clr.set_style_text_font(self.f_ui_sm, 0)
        l_clr.set_text("Clear")
        l_clr.center()
        btn_clr.add_event_cb(lambda _e: self._term_clear(), lv.EVENT.CLICKED, None)

        self.btn_kb = lv.button(tbar)
        self.btn_kb.set_size(94, 26)
        self.btn_kb.set_pos(698, 3)
        self.btn_kb.add_style(self.st_btn_pri, 0)
        self.lbl_kb = lv.label(self.btn_kb)
        self.lbl_kb.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_kb.set_text("KB Hide")
        self.lbl_kb.center()
        self.btn_kb.add_event_cb(lambda _e: self.toggle_term_kb(), lv.EVENT.CLICKED, None)

        self.term_box = lv.obj(v)
        self.term_box.set_pos(0, 32)
        self.term_box.set_size(800, 154)
        self.term_box.set_style_bg_color(lv.color_hex(0x0A0E14), 0)
        self.term_box.set_style_bg_opa(lv.OPA.COVER, 0)
        self.term_box.set_style_border_width(0, 0)
        self.term_box.set_style_pad_all(6, 0)
        self.term_box.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.term_lbl = lv.label(self.term_box)
        self.term_lbl.set_style_text_font(self.term_fonts[self.term_font_idx][1], 0)
        self.term_lbl.set_style_text_color(lv.color_hex(0xD7E3F4), 0)
        self.term_lbl.set_style_text_line_space(0, 0)
        self.term_lbl.set_pos(0, 0)
        self.term_lbl.set_text("Starting BusyBox ash...")

        self.qbar = lv.buttonmatrix(v)
        self.qbar.set_size(800, 32)
        self.qbar.set_pos(0, 186)
        self.qbar.set_map(["Tab", "Esc", "Ctrl", "Up", "Dn", "Lt", "Rt", "|", "/", "-", "~", ""])
        st_qbg = hw.make_flat_style(0x161E2B, COL_BORDER, radius=0, pad=2, border_w=1)
        st_qbg.set_pad_column(4)
        st_qbtn = hw.make_flat_style(0x232D3D, 0x3C4D66, 0xE2E8F0, radius=4, pad=2, border_w=1)
        st_qbtn.set_text_font(self.f_ui_sm)
        self.qbar.add_style(st_qbg, 0)
        self.qbar.add_style(st_qbtn, lv.PART.ITEMS)
        self.qbar.add_style(self.st_btn_pri, lv.PART.ITEMS | lv.STATE.PRESSED)
        self.qbar.add_event_cb(self._on_quick_key, lv.EVENT.VALUE_CHANGED, None)

        self.term_kb = hw.OnScreenKeyboard(v, 800, 186, self._on_term_key, enter_label="ENTER")
        self.term_kb.bm.set_pos(0, 218)

    def _term_metrics(self):
        name, font, rows_kb, rows_full, cols = self.term_fonts[self.term_font_idx]
        return name, font, (rows_kb if self.kb_visible else rows_full), cols

    def _set_term_font_idx(self, idx):
        idx = max(0, min(len(self.term_fonts) - 1, idx))
        if idx == self.term_font_idx:
            return
        self.term_font_idx = idx
        _name, font, rows, cols = self._term_metrics()
        self.term_lbl.set_style_text_font(font, 0)
        if self.pty:
            total = len(self.pty.lines) + 1
            self.term_scroll = min(self.term_scroll, max(0, total - rows))
            self.pty.resize(rows, cols)
            self.pty.dirty = True
        self._refresh_qm_values()

    def toggle_term_kb(self):
        self.kb_visible = not self.kb_visible
        _name, _font, rows, cols = self._term_metrics()
        if self.kb_visible:
            self.term_kb.bm.remove_flag(lv.obj.FLAG.HIDDEN)
            self.qbar.set_pos(0, 186)
            self.term_box.set_size(800, 154)
            self.lbl_kb.set_text("KB Hide")
        else:
            self.term_kb.bm.add_flag(lv.obj.FLAG.HIDDEN)
            self.qbar.set_pos(0, 372)
            self.term_box.set_size(800, 340)
            self.lbl_kb.set_text("KB Show")
        if self.pty:
            self.pty.resize(rows, cols)
            self.pty.dirty = True

    def _term_send(self, s):
        self.term_scroll = 0
        if self.pty:
            self.pty.write(s)

    def _term_clear(self):
        self.term_scroll = 0
        if self.pty:
            self.pty.clear()
            self.pty.write("\x0c")

    def _on_term_key(self, ch):
        if ch == "\x08":
            self._term_send("\x7f")
        elif ch == "\x15":
            self._term_send("\x15")
        elif self.ctrl_armed and len(ch) == 1:
            self.ctrl_armed = False
            c = ch.lower()
            if "a" <= c <= "z":
                self._term_send(chr(ord(c) - ord("a") + 1))
            else:
                self._term_send(ch)
        else:
            self._term_send(ch)

    def _on_quick_key(self, _e):
        idx = self.qbar.get_selected_button()
        txt = self.qbar.get_button_text(idx)
        mapping = {
            "Tab": "\t", "Esc": "\x1b", "Up": "\x1b[A", "Dn": "\x1b[B",
            "Lt": "\x1b[D", "Rt": "\x1b[C", "|": "|", "/": "/", "-": "-", "~": "~",
        }
        if txt == "Ctrl":
            self.ctrl_armed = not self.ctrl_armed
        elif txt in mapping:
            self._term_send(mapping[txt])

    # -------------------- SLIDE-IN QUICK MENU DRAWER (Menu Key) --------------------
    def _build_quick_menu(self):
        p = lv.obj(self.scr)
        p.set_size(292, 480)
        p.set_pos(800, 0)  # full height top-to-bottom, starts off-screen right
        p.set_style_bg_color(lv.color_hex(COL_BAR), 0)
        p.set_style_bg_opa(lv.OPA.COVER, 0)
        p.set_style_border_width(2, 0)
        p.set_style_border_side(lv.BORDER_SIDE.LEFT, 0)
        p.set_style_border_color(lv.color_hex(COL_FOCUS), 0)
        p.set_style_radius(0, 0)
        p.set_style_pad_all(12, 0)
        p.remove_flag(lv.obj.FLAG.SCROLLABLE)
        p.add_flag(lv.obj.FLAG.HIDDEN)
        self.qm_panel = p

        title = lv.label(p)
        title.set_style_text_font(lv.font_jbmono_nf_22 if self.has_nf else self.f_ui_lg, 0)
        title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        title.set_text("Quick Menu")
        title.set_pos(4, 2)

        self.qm_rows = []
        y = 42

        # Row 0: Brightness bar
        r0 = lv.button(p)
        r0.set_size(264, 74)
        r0.set_pos(2, y)
        r0.add_style(self.st_qm_row, 0)
        r0.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i0 = lv.label(r0)
            i0.set_style_text_font(self.f_icon_sm, 0)
            i0.set_style_text_color(lv.color_hex(COL_AMBER), 0)
            i0.set_text(ICO_SUN)
            i0.set_pos(0, 0)
        l0 = lv.label(r0)
        l0.set_style_text_font(self.f_ui, 0)
        l0.set_text("Brightness")
        l0.set_pos(30 if self.has_big_icons else 2, 0)
        self.qm_bl_val = lv.label(r0)
        self.qm_bl_val.set_style_text_font(self.f_ui, 0)
        self.qm_bl_val.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
        self.qm_bl_val.align(lv.ALIGN.TOP_RIGHT, -2, 0)
        self.qm_bl_track = lv.obj(r0)
        self.qm_bl_track.set_size(242, 12)
        self.qm_bl_track.set_pos(2, 38)
        self.qm_bl_track.set_style_bg_color(lv.color_hex(0x0D1117), 0)
        self.qm_bl_track.set_style_bg_opa(lv.OPA.COVER, 0)
        self.qm_bl_track.set_style_border_width(0, 0)
        self.qm_bl_track.set_style_radius(6, 0)
        self.qm_bl_track.set_style_pad_all(0, 0)
        self.qm_bl_fill = lv.obj(self.qm_bl_track)
        self.qm_bl_fill.set_size(194, 12)
        self.qm_bl_fill.set_pos(0, 0)
        self.qm_bl_fill.set_style_bg_color(lv.color_hex(COL_FOCUS), 0)
        self.qm_bl_fill.set_style_bg_opa(lv.OPA.COVER, 0)
        self.qm_bl_fill.set_style_border_width(0, 0)
        self.qm_bl_fill.set_style_radius(6, 0)
        r0.add_event_cb(lambda _e: self._qm_activate(0), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r0)
        y += 82

        # Row 1: Wi-Fi
        r1 = lv.button(p)
        r1.set_size(264, 64)
        r1.set_pos(2, y)
        r1.add_style(self.st_qm_row, 0)
        r1.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i1 = lv.label(r1)
            i1.set_style_text_font(self.f_icon_sm, 0)
            i1.set_style_text_color(lv.color_hex(COL_GREEN), 0)
            i1.set_text(ICO_WIFI)
            i1.align(lv.ALIGN.LEFT_MID, 0, 0)
        l1 = lv.label(r1)
        l1.set_style_text_font(self.f_ui, 0)
        l1.set_text("Wi-Fi")
        l1.set_pos(34 if self.has_big_icons else 2, 0)
        self.qm_wifi_sub = lv.label(r1)
        self.qm_wifi_sub.set_style_text_font(self.f_ui_sm, 0)
        self.qm_wifi_sub.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.qm_wifi_sub.set_pos(34 if self.has_big_icons else 2, 24)
        self.qm_wifi_pill = lv.label(r1)
        self.qm_wifi_pill.set_style_text_font(self.f_ui_sm, 0)
        self.qm_wifi_pill.align(lv.ALIGN.RIGHT_MID, -4, 0)
        r1.add_event_cb(lambda _e: self._qm_activate(1), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r1)
        y += 72

        # Row 2: Bluetooth
        r2 = lv.button(p)
        r2.set_size(264, 64)
        r2.set_pos(2, y)
        r2.add_style(self.st_qm_row, 0)
        r2.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i2 = lv.label(r2)
            i2.set_style_text_font(self.f_icon_sm, 0)
            i2.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
            i2.set_text(ICO_BT)
            i2.align(lv.ALIGN.LEFT_MID, 4, 0)
        l2 = lv.label(r2)
        l2.set_style_text_font(self.f_ui, 0)
        l2.set_text("Bluetooth")
        l2.set_pos(34 if self.has_big_icons else 2, 0)
        self.qm_bt_sub = lv.label(r2)
        self.qm_bt_sub.set_style_text_font(self.f_ui_sm, 0)
        self.qm_bt_sub.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.qm_bt_sub.set_pos(34 if self.has_big_icons else 2, 24)
        self.qm_bt_pill = lv.label(r2)
        self.qm_bt_pill.set_style_text_font(self.f_ui_sm, 0)
        self.qm_bt_pill.align(lv.ALIGN.RIGHT_MID, -4, 0)
        r2.add_event_cb(lambda _e: self._qm_activate(2), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r2)
        y += 72

        # Row 3: Terminal Font Size
        r3 = lv.button(p)
        r3.set_size(264, 56)
        r3.set_pos(2, y)
        r3.add_style(self.st_qm_row, 0)
        r3.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i3 = lv.label(r3)
            i3.set_style_text_font(self.f_icon_sm, 0)
            i3.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            i3.set_text(ICO_FONT)
            i3.align(lv.ALIGN.LEFT_MID, 2, 0)
        l3 = lv.label(r3)
        l3.set_style_text_font(self.f_ui, 0)
        l3.set_text("Font")
        l3.align(lv.ALIGN.LEFT_MID, 34 if self.has_big_icons else 2, 0)
        self.qm_font_val = lv.label(r3)
        self.qm_font_val.set_style_text_font(self.f_ui_sm, 0)
        self.qm_font_val.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
        self.qm_font_val.align(lv.ALIGN.RIGHT_MID, -2, 0)
        r3.add_event_cb(lambda _e: self._qm_activate(3), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r3)
        y += 64

        # Row 4: Screen Sleep
        r4 = lv.button(p)
        r4.set_size(264, 56)
        r4.set_pos(2, y)
        r4.add_style(self.st_qm_row, 0)
        r4.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i4 = lv.label(r4)
            i4.set_style_text_font(self.f_icon_sm, 0)
            i4.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            i4.set_text(ICO_MOON)
            i4.align(lv.ALIGN.LEFT_MID, 2, 0)
        l4 = lv.label(r4)
        l4.set_style_text_font(self.f_ui, 0)
        l4.set_text("Sleep")
        l4.align(lv.ALIGN.LEFT_MID, 34 if self.has_big_icons else 2, 0)
        l4r = lv.label(r4)
        l4r.set_style_text_font(self.f_ui_sm, 0)
        l4r.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        l4r.set_text("Screen Off")
        l4r.align(lv.ALIGN.RIGHT_MID, -2, 0)
        r4.add_event_cb(lambda _e: self._qm_activate(4), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r4)
        y += 64

        # Row 5: Power Off
        r5 = lv.button(p)
        r5.set_size(264, 58)
        r5.set_pos(2, y)
        r5.add_style(self.st_qm_row, 0)
        r5.remove_flag(lv.obj.FLAG.SCROLLABLE)
        if self.has_big_icons:
            i5 = lv.label(r5)
            i5.set_style_text_font(self.f_icon_sm, 0)
            i5.set_style_text_color(lv.color_hex(COL_RED), 0)
            i5.set_text(ICO_PWR)
            i5.align(lv.ALIGN.LEFT_MID, 2, 0)
        l5 = lv.label(r5)
        l5.set_style_text_font(self.f_ui, 0)
        l5.set_style_text_color(lv.color_hex(COL_RED), 0)
        l5.set_text("Power Off")
        l5.align(lv.ALIGN.LEFT_MID, 34 if self.has_big_icons else 2, 0)
        r5.add_event_cb(lambda _e: self._qm_activate(5), lv.EVENT.CLICKED, None)
        self.qm_rows.append(r5)

    def _refresh_qm_values(self):
        self.qm_bl_val.set_text("%d%%" % self.brightness_pct)
        self.qm_bl_fill.set_size(max(10, (242 * self.brightness_pct) // 100), 12)
        wst = self.wifi_status_cache
        w_on = wst["state"] not in ("OFF", "ABSENT")
        w_conn = wst["state"] == "COMPLETED" and wst["ssid"] != "-"
        self.qm_wifi_sub.set_text(wst["ssid"][:14] if w_conn else ("Radio Off" if not w_on else "Disconnected"))
        self.qm_wifi_pill.set_text("ON" if w_on else "OFF")
        self.qm_wifi_pill.set_style_text_color(lv.color_hex(COL_GREEN if w_conn else (COL_ACCENT_HI if w_on else COL_MUTED)), 0)
        bst = self.bt_status_cache
        if self.bt_op == "power":
            self.qm_bt_sub.set_text("Starting..." if self.bt_op_target else "Stopping...")
            self.qm_bt_pill.set_text("...")
            self.qm_bt_pill.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        else:
            self.qm_bt_sub.set_text(bst["summary"][:14])
            self.qm_bt_pill.set_text("ON" if bst["powered"] else "OFF")
            self.qm_bt_pill.set_style_text_color(lv.color_hex(COL_ACCENT_HI if bst["powered"] else COL_MUTED), 0)
        fname, _f, _r, _c = self._term_metrics()
        self.qm_font_val.set_text("< %s >" % fname)
        for i, row in enumerate(self.qm_rows):
            row.remove_style(self.st_qm_sel, 0)
            row.remove_style(self.st_qm_row, 0)
            row.add_style(self.st_qm_sel if i == self.qm_sel else self.st_qm_row, 0)

    def open_quick_menu(self, focus_idx=0):
        self.qm_sel = max(0, min(len(self.qm_rows) - 1, focus_idx))
        self.qm_open = True
        self._refresh_qm_values()
        self.qm_panel.remove_flag(lv.obj.FLAG.HIDDEN)
        self.qm_panel.move_to_index(-1)
        self.qm_anim_from = self.qm_x
        self.qm_anim_to = 508
        self.qm_anim_start_ms = time.ticks_ms()
        self.qm_anim_active = True
        self._update_footer_hints()

    def close_quick_menu(self):
        if not self.qm_open:
            return
        self.qm_open = False
        self.qm_anim_from = self.qm_x
        self.qm_anim_to = 800
        self.qm_anim_start_ms = time.ticks_ms()
        self.qm_anim_active = True
        self._update_footer_hints()

    def toggle_quick_menu(self):
        if self.qm_open:
            self.close_quick_menu()
        else:
            self.open_quick_menu(focus_idx=3 if self.active_view == "terminal" else 0)

    def _tick_qm_anim(self, now):
        if not self.qm_anim_active:
            return
        dt = time.ticks_diff(now, self.qm_anim_start_ms)
        if dt >= self.qm_anim_dur_ms:
            self.qm_x = self.qm_anim_to
            self.qm_panel.set_x(self.qm_x)
            self.qm_anim_active = False
            if not self.qm_open:
                self.qm_panel.add_flag(lv.obj.FLAG.HIDDEN)
        else:
            t = dt / float(self.qm_anim_dur_ms)
            inv = 1.0 - t
            ease = 1.0 - (inv * inv * inv)
            self.qm_x = int(self.qm_anim_from + (self.qm_anim_to - self.qm_anim_from) * ease)
            self.qm_panel.set_x(self.qm_x)

    def adjust_brightness(self, delta):
        self.brightness_pct = max(10, min(100, self.brightness_pct + delta))
        self._saved_bl_pct = self.brightness_pct
        write_backlight_pct(self.brightness_pct)
        self.lbl_sys_bl.set_text("Backlight: %d%%" % self.brightness_pct)
        self._refresh_qm_values()

    def _qm_activate(self, idx):
        self.qm_sel = idx
        if idx == 0:
            self.adjust_brightness(20 if self.brightness_pct < 100 else -80)
        elif idx == 1:
            self.close_quick_menu()
            self.switch_view("wifi")
        elif idx == 2:
            self.close_quick_menu()
            self.switch_view("bluetooth")
        elif idx == 3:
            self._set_term_font_idx((self.term_font_idx + 1) % len(self.term_fonts))
        elif idx == 4:
            self.close_quick_menu()
            self.set_screen_off(True)
        elif idx == 5:
            self.close_quick_menu()
            self._do_poweroff()

    # -------------------- WI-FI PASSWORD MODAL --------------------
    def _build_pw_modal(self):
        m = lv.obj(self.scr)
        m.set_size(800, 438)
        m.set_pos(0, 42)
        m.set_style_bg_color(lv.color_hex(0x0B0F15), 0)
        m.set_style_bg_opa(lv.OPA.COVER, 0)
        m.set_style_border_width(0, 0)
        m.set_style_pad_all(0, 0)
        m.remove_flag(lv.obj.FLAG.SCROLLABLE)
        m.add_flag(lv.obj.FLAG.HIDDEN)
        self.pw_modal = m

        self.lbl_pw_title = lv.label(m)
        self.lbl_pw_title.set_style_text_font(self.f_ui, 0)
        self.lbl_pw_title.set_pos(16, 10)

        self.btn_ssid_box = lv.button(m)
        self.btn_ssid_box.set_size(340, 42)
        self.btn_ssid_box.set_pos(16, 40)
        self.btn_ssid_box.add_style(self.st_row, 0)
        self.lbl_ssid_val = lv.label(self.btn_ssid_box)
        self.lbl_ssid_val.set_style_text_font(self.f_ui, 0)
        self.lbl_ssid_val.align(lv.ALIGN.LEFT_MID, 4, 0)
        self.btn_ssid_box.add_event_cb(lambda _e: self._set_pw_focus("ssid"), lv.EVENT.CLICKED, None)

        self.btn_pass_box = lv.button(m)
        self.btn_pass_box.set_size(412, 42)
        self.btn_pass_box.set_pos(372, 40)
        self.btn_pass_box.add_style(self.st_row_sel, 0)
        self.lbl_pass_val = lv.label(self.btn_pass_box)
        self.lbl_pass_val.set_style_text_font(self.f_ui, 0)
        self.lbl_pass_val.align(lv.ALIGN.LEFT_MID, 4, 0)
        self.btn_pass_box.add_event_cb(lambda _e: self._set_pw_focus("pass"), lv.EVENT.CLICKED, None)

        btn_show = lv.button(m)
        btn_show.set_size(110, 38)
        btn_show.set_pos(16, 92)
        btn_show.add_style(self.st_btn, 0)
        self.lbl_pw_show = lv.label(btn_show)
        self.lbl_pw_show.set_style_text_font(self.f_ui_sm, 0)
        self.lbl_pw_show.set_text("Show")
        self.lbl_pw_show.center()
        btn_show.add_event_cb(self._toggle_pw_show, lv.EVENT.CLICKED, None)

        btn_cancel = lv.button(m)
        btn_cancel.set_size(120, 38)
        btn_cancel.set_pos(138, 92)
        btn_cancel.add_style(self.st_btn_red, 0)
        cl = lv.label(btn_cancel)
        cl.set_style_text_font(self.f_ui_sm, 0)
        cl.set_text("Cancel")
        cl.center()
        btn_cancel.add_event_cb(lambda _e: self._close_pw_modal(), lv.EVENT.CLICKED, None)

        btn_go = lv.button(m)
        btn_go.set_size(220, 38)
        btn_go.set_pos(564, 92)
        btn_go.add_style(self.st_btn_pri, 0)
        gl = lv.label(btn_go)
        gl.set_style_text_font(self.f_ui, 0)
        gl.set_text("Connect & Save")
        gl.center()
        btn_go.add_event_cb(lambda _e: self._submit_pw_modal(), lv.EVENT.CLICKED, None)

        self.pw_kb = hw.OnScreenKeyboard(m, 800, 294, self._on_pw_key, enter_label="CONNECT")
        self.pw_kb.bm.set_pos(0, 140)

    def _open_pw_modal(self, manual=False):
        self.pw_manual = manual
        if manual or not self.networks:
            self.pw_ssid = ""
            self.pw_focus = "ssid"
            self.lbl_pw_title.set_text("Add Wi-Fi Network")
        else:
            self.pw_ssid = self.networks[self.wifi_sel]["ssid"]
            self.pw_focus = "pass"
            self.lbl_pw_title.set_text("Connect to: " + self.pw_ssid)
        self.pw_pass = ""
        self.pw_show = False
        self.lbl_pw_show.set_text("Show")
        self._set_pw_focus(self.pw_focus)
        self._refresh_pw_fields()
        self.pw_modal.remove_flag(lv.obj.FLAG.HIDDEN)
        self.pw_modal.move_to_index(-1)
        self.pw_modal_open = True
        self._update_footer_hints()

    def _close_pw_modal(self):
        self.pw_modal.add_flag(lv.obj.FLAG.HIDDEN)
        self.pw_modal_open = False
        self._update_footer_hints()

    def _set_pw_focus(self, which):
        self.pw_focus = which
        self.btn_ssid_box.remove_style(self.st_row_sel, 0)
        self.btn_ssid_box.remove_style(self.st_row, 0)
        self.btn_pass_box.remove_style(self.st_row_sel, 0)
        self.btn_pass_box.remove_style(self.st_row, 0)
        self.btn_ssid_box.add_style(self.st_row_sel if which == "ssid" else self.st_row, 0)
        self.btn_pass_box.add_style(self.st_row_sel if which == "pass" else self.st_row, 0)

    def _toggle_pw_show(self, _e):
        self.pw_show = not self.pw_show
        self.lbl_pw_show.set_text("Hide" if self.pw_show else "Show")
        self._refresh_pw_fields("pass")

    def _refresh_pw_fields(self, which=None):
        if which is None or which == "ssid":
            self.lbl_ssid_val.set_text(self.pw_ssid if self.pw_ssid else "SSID (tap to type)")
        if which is None or which == "pass":
            if self.pw_pass:
                self.lbl_pass_val.set_text(self.pw_pass if self.pw_show else ("*" * len(self.pw_pass)))
            else:
                self.lbl_pass_val.set_text("Passphrase (blank = Open)")

    def _on_pw_key(self, ch):
        if ch == "\r":
            if self.pw_focus == "ssid" and self.pw_ssid:
                self._set_pw_focus("pass")
            else:
                self._submit_pw_modal()
            return
        if self.pw_focus == "ssid":
            if ch == "\x08":
                if not self.pw_ssid:
                    return
                self.pw_ssid = self.pw_ssid[:-1]
            elif ch == "\x15":
                if not self.pw_ssid:
                    return
                self.pw_ssid = ""
            elif len(self.pw_ssid) < 32:
                self.pw_ssid += ch
            else:
                return
            self._refresh_pw_fields("ssid")
        else:
            if ch == "\x08":
                if not self.pw_pass:
                    return
                self.pw_pass = self.pw_pass[:-1]
            elif ch == "\x15":
                if not self.pw_pass:
                    return
                self.pw_pass = ""
            elif len(self.pw_pass) < 63:
                self.pw_pass += ch
            else:
                return
            self._refresh_pw_fields("pass")
        if self.disp_timer is not None:
            self.disp_timer.ready()

    def _submit_pw_modal(self):
        ssid = self.pw_ssid.strip()
        psk = self.pw_pass
        if not ssid:
            self.lbl_pw_title.set_text("Please enter an SSID first!")
            return
        self._close_pw_modal()
        self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_wifi_msg.set_text("[|] Connecting to %s..." % ssid)
        lv.refr_now(self.disp)
        ok, msg = wifi.connect_network(ssid, psk)
        if not ok:
            self.lbl_wifi_msg.set_style_text_color(lv.color_hex(COL_RED), 0)
            self.lbl_wifi_msg.set_text(msg)
            self.refresh_wifi_list()
            return
        self.wifi_op = "connect"
        self.wifi_op_ssid = ssid
        self.wifi_op_start = time.ticks_ms()
        self.wifi_last_poll = 0
        self.wifi_spin_i = 0

    # -------------------- VIEW SWITCHING & BACK STACK --------------------
    def switch_view(self, name, push_history=True):
        prev = self.active_view
        if prev == "mastodon" and name != "mastodon" and self.mastodon is not None:
            self.mastodon.on_hide()
        if prev == "youtube" and name != "youtube" and self.youtube is not None:
            self.youtube.on_hide()
        if name == "mastodon" and self.mastodon is None:
            import n770_mastodon
            self.mastodon = n770_mastodon.MastodonApp(self)
        if name == "youtube" and self.youtube is None:
            import n770_youtube
            self.youtube = n770_youtube.YouTubeApp(self)
        if name == "home":
            self.view_stack = []
        elif push_history and prev and prev != name:
            if not self.view_stack or self.view_stack[-1] != prev:
                self.view_stack.append(prev)
                if len(self.view_stack) > 8:
                    self.view_stack = self.view_stack[-8:]
        self.active_view = name
        views = {
            "home": self.view_home,
            "settings": self.view_settings,
            "wifi": self.view_wifi,
            "bluetooth": self.view_bt,
            "system": self.view_system,
            "terminal": self.view_term,
        }
        if self.mastodon is not None:
            views["mastodon"] = self.mastodon.root
        if self.youtube is not None:
            views["youtube"] = self.youtube.root
        for k, obj in views.items():
            if k == name:
                obj.remove_flag(lv.obj.FLAG.HIDDEN)
            else:
                obj.add_flag(lv.obj.FLAG.HIDDEN)
        self._update_footer_hints()
        # Paint the new view immediately BEFORE any slow I/O so touch feels instant!
        lv.refr_now(self.disp)

        if name == "terminal" and self.pty is None:
            _fn, _f, rows, cols = self._term_metrics()
            self.pty = hw.PtyShell(rows=rows, cols=cols)
        elif name == "mastodon" and self.mastodon is not None:
            self.mastodon.on_show()
        elif name == "youtube" and self.youtube is not None:
            self.youtube.on_show()
        elif name == "wifi":
            self.refresh_wifi_list()
            if not self.networks and wifi.has_wlan_iface() and wifi.is_enabled():
                self.start_wifi_scan()
        elif name == "bluetooth":
            self.refresh_bt_list()
        elif name == "settings":
            self.refresh_status()
        elif name == "system":
            self._trigger_bg_status(force=True)
            self.refresh_status()

    def go_back(self):
        if self.view_stack:
            target = self.view_stack.pop()
            self.switch_view(target, push_history=False)
        elif self.active_view != "home":
            self.switch_view("home", push_history=False)

    # -------------------- NETSURF LAUNCHER --------------------
    def _launch_netsurf(self, url=None):
        if has_netsurf():
            splash = lv.obj(self.scr)
            splash.set_size(800, 480)
            splash.set_pos(0, 0)
            splash.set_style_bg_color(lv.color_hex(COL_BG), 0)
            splash.set_style_bg_opa(lv.OPA.COVER, 0)
            splash.set_style_border_width(0, 0)
            splash.remove_flag(lv.obj.FLAG.SCROLLABLE)

            card = lv.obj(splash)
            card.set_size(400, 220)
            card.center()
            card.add_style(self.st_card, 0)
            card.set_style_border_color(lv.color_hex(COL_FOCUS), 0)
            card.remove_flag(lv.obj.FLAG.SCROLLABLE)

            ico = lv.label(card)
            ico.set_style_text_font(self.f_icon, 0)
            ico.set_style_text_color(lv.color_hex(COL_ACCENT_HI), 0)
            ico.set_text(ICO_WEB if (self.has_big_icons or self.has_nf) else "NET")
            ico.align(lv.ALIGN.TOP_MID, 0, 12)

            slbl = lv.label(card)
            slbl.set_style_text_font(self.f_ui_lg, 0)
            slbl.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            slbl.set_text("Loading NetSurf...")
            slbl.align(lv.ALIGN.CENTER, 0, 22)

            try:
                sp = lv.spinner(card)
                sp.set_size(42, 42)
                sp.set_anim_params(800, 220)
                sp.align(lv.ALIGN.BOTTOM_MID, 0, -10)
            except Exception:
                sub = lv.label(card)
                sub.set_style_text_font(self.f_ui_sm, 0)
                sub.set_style_text_color(lv.color_hex(COL_MUTED), 0)
                sub.set_text("Initializing browser engine...")
                sub.align(lv.ALIGN.BOTTOM_MID, 0, -14)

            # Show splash and animate spinner briefly before handing /dev/fb0 to NetSurf
            for _ in range(8):
                lv.timer_handler()
                lv.refr_now(self.disp)
                time.sleep_ms(30)

            self.hw_buttons.close()
            if url:
                safe_url = url.replace("'", "'\\''")
                os.system("(/usr/bin/n770-netsurf '%s') >/var/log/netsurf.log 2>&1 &" % safe_url)
            else:
                os.system("(/usr/bin/n770-netsurf) >/var/log/netsurf.log 2>&1 &")
            sys.exit(0)
        else:
            self.switch_view("system")

    # -------------------- SCREEN SLEEP & POWER OFF --------------------
    def set_screen_off(self, off):
        self.screen_off = off
        if off:
            cur = read_backlight_pct()
            if cur > 0:
                self._saved_bl_pct = cur
            write_backlight_pct(0)
            try:
                with open("/sys/class/graphics/fb0/blank", "w") as f:
                    f.write("4\n")
            except OSError:
                pass
        else:
            try:
                with open("/sys/class/graphics/fb0/blank", "w") as f:
                    f.write("0\n")
            except OSError:
                pass
            write_backlight_pct(self._saved_bl_pct if self._saved_bl_pct > 0 else 80)
            self.scr.invalidate()

    def _do_poweroff(self):
        self.set_screen_off(False)
        splash = lv.obj(self.scr)
        splash.set_size(800, 480)
        splash.set_pos(0, 0)
        splash.set_style_bg_color(lv.color_hex(COL_BG), 0)
        splash.set_style_bg_opa(lv.OPA.COVER, 0)
        splash.set_style_border_width(0, 0)
        lbl = lv.label(splash)
        lbl.set_style_text_font(self.f_ui_lg, 0)
        lbl.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        lbl.set_text("Powering off Nokia 770...")
        lbl.center()
        lv.refr_now(self.disp)
        os.system("sync && poweroff &")

    # -------------------- CONTEXT-AWARE HARDWARE BUTTON DISPATCH --------------------
    def handle_hw_key(self, key):
        if key == "POWER_LONG":
            self._do_poweroff()
            return
        if key == "POWER":
            self.set_screen_off(not self.screen_off)
            return
        if self.screen_off:
            self.set_screen_off(False)
            return

        if self.pw_modal_open:
            if key == "ESC":
                self._close_pw_modal()
            elif key == "ENTER":
                self._submit_pw_modal()
            return

        if key == "HOME":
            self.close_quick_menu()
            self.switch_view("home")
            return
        if key == "MENU":
            self.toggle_quick_menu()
            return

        # Context 1: Quick Menu drawer is open
        if self.qm_open:
            if key == "UP":
                self.qm_sel = (self.qm_sel - 1) % len(self.qm_rows)
                self._refresh_qm_values()
            elif key == "DOWN":
                self.qm_sel = (self.qm_sel + 1) % len(self.qm_rows)
                self._refresh_qm_values()
            elif key in ("LEFT", "ZOOM_OUT"):
                if self.qm_sel == 0:
                    self.adjust_brightness(-10)
                elif self.qm_sel == 1:
                    self._on_wifi_toggle_power()
                elif self.qm_sel == 2:
                    self._on_bt_toggle_power()
                    self._refresh_qm_values()
                elif self.qm_sel == 3:
                    self._set_term_font_idx(self.term_font_idx - 1)
                else:
                    self.close_quick_menu()
            elif key in ("RIGHT", "ZOOM_IN"):
                if self.qm_sel == 0:
                    self.adjust_brightness(10)
                elif self.qm_sel == 1:
                    self._on_wifi_toggle_power()
                elif self.qm_sel == 2:
                    self._on_bt_toggle_power()
                    self._refresh_qm_values()
                elif self.qm_sel == 3:
                    self._set_term_font_idx(self.term_font_idx + 1)
            elif key == "ENTER":
                self._qm_activate(self.qm_sel)
            elif key == "ESC":
                self.close_quick_menu()
            return

        if key == "FULLSCREEN":
            if self.active_view == "terminal":
                self.toggle_term_kb()
            elif self.active_view == "mastodon" and self.mastodon is not None:
                self.mastodon._toggle_images()
            elif self.active_view == "youtube" and self.youtube is not None:
                self.youtube.handle_key(key)
            else:
                self.switch_view("terminal")
            return

        # Context 2: Home Launcher 3 + 2 grid
        if self.active_view == "home":
            n = len(self.home_tile_ids)
            if key == "LEFT":
                self.home_focus = (self.home_focus - 1) % n
                self._update_home_focus()
            elif key == "RIGHT":
                self.home_focus = (self.home_focus + 1) % n
                self._update_home_focus()
            elif key in ("UP", "DOWN"):
                self.home_focus = (3, 3, 4, 0, 2)[self.home_focus]
                self._update_home_focus()
            elif key == "ENTER":
                self._launch_home_tile(self.home_focus)
            elif key == "ZOOM_IN":
                self.adjust_brightness(10)
            elif key == "ZOOM_OUT":
                self.adjust_brightness(-10)
            return

        # Context 2a: Settings 2 x 2 grid
        if self.active_view == "settings":
            if key in ("LEFT", "RIGHT"):
                self.settings_focus ^= 1
                self._update_settings_focus()
            elif key in ("UP", "DOWN"):
                self.settings_focus ^= 2
                self._update_settings_focus()
            elif key == "ENTER":
                self._launch_settings_tile(self.settings_focus)
            elif key == "ESC":
                self.go_back()
            elif key == "ZOOM_IN":
                self.adjust_brightness(10)
            elif key == "ZOOM_OUT":
                self.adjust_brightness(-10)
            return

        # Context 2b: Mastodon Client
        if self.active_view == "mastodon" and self.mastodon is not None:
            if self.mastodon.handle_key(key):
                return

        # Context 2c: Standalone YouTube Client
        if self.active_view == "youtube" and self.youtube is not None:
            if self.youtube.handle_key(key):
                return

        # Context 3: Terminal
        if self.active_view == "terminal":
            _fn, _f, rows, _c = self._term_metrics()
            page_step = max(3, rows - 1)
            if key == "UP":
                total = (len(self.pty.lines) + 1) if self.pty else 0
                self.term_scroll = min(max(0, total - rows), self.term_scroll + page_step)
                if self.pty:
                    self.pty.dirty = True
            elif key == "DOWN":
                self.term_scroll = max(0, self.term_scroll - page_step)
                if self.pty:
                    self.pty.dirty = True
            elif key == "LEFT":
                self._term_send("\x1b[D")
            elif key == "RIGHT":
                self._term_send("\x1b[C")
            elif key == "ENTER":
                self._term_send("\r")
            elif key == "ESC":
                self.go_back()
            elif key == "ZOOM_IN":
                self._set_term_font_idx(self.term_font_idx + 1)
            elif key == "ZOOM_OUT":
                self._set_term_font_idx(self.term_font_idx - 1)
            return

        # Context 4: Wi-Fi
        if self.active_view == "wifi":
            if key == "UP":
                self._select_network(self.wifi_sel - 1)
            elif key == "DOWN":
                self._select_network(self.wifi_sel + 1)
            elif key == "ENTER":
                self._open_pw_modal()
            elif key == "ESC":
                self.go_back()
            return

        # Context 5: Bluetooth
        if self.active_view == "bluetooth":
            if key == "UP":
                self._select_bt_dev(self.bt_sel - 1)
            elif key == "DOWN":
                self._select_bt_dev(self.bt_sel + 1)
            elif key == "ENTER":
                self._on_bt_connect()
            elif key == "ESC":
                self.go_back()
            return

        # Context 6: System
        if self.active_view == "system":
            if key == "ZOOM_IN":
                self.adjust_brightness(10)
            elif key == "ZOOM_OUT":
                self.adjust_brightness(-10)
            elif key == "ENTER":
                self._trigger_bg_status(force=True)
                self.refresh_status()
            elif key == "ESC":
                self.go_back()

    # -------------------- NON-BLOCKING STATUS POLLER & MAIN LOOP --------------------
    def _set_lbl(self, lbl, txt):
        """Only call lbl.set_text() when text actually changed (avoids redundant LVGL redraws)."""
        k = id(lbl)
        if self._lbl_cache.get(k) != txt:
            self._lbl_cache[k] = txt
            lbl.set_text(txt)

    def _set_col(self, obj, col_hex):
        """Only call set_style_text_color() when color actually changed."""
        k = id(obj)
        if self._col_cache.get(k) != col_hex:
            self._col_cache[k] = col_hex
            obj.set_style_text_color(lv.color_hex(col_hex), 0)

    def _is_typing(self):
        if self.pw_modal_open:
            return True
        if self.active_view == "mastodon" and self.mastodon is not None:
            if self.mastodon.compose_open or self.mastodon.login_kb_open:
                return True
        if self.active_view == "youtube" and self.youtube is not None:
            if self.youtube.kb_open:
                return True
        return False

    def _trigger_bg_status(self, force=False):
        now = time.ticks_ms()
        if not force and time.ticks_diff(now, self._bg_poll_ts) < 10000:
            return
        self._bg_poll_ts = now
        # Minimal-fork POSIX sh status probe: ZERO bluetoothctl calls when BT is off,
        # and pure sh parameter parsing instead of awk/sed/cut/head subshell storms!
        os.system(
            "( "
            "USB_IP=-; "
            "for tok in $(ip -4 -o addr show dev usb0 2>/dev/null); do "
            "  case \"$tok\" in */*) USB_IP=${tok%%/*}; break;; esac; "
            "done; "
            "W_PRES=0; W_ST=ABSENT; W_SSID=-; W_IP=-; "
            "if [ -d /sys/class/net/wlan0 ]; then "
            "  W_PRES=1; "
            "  if [ -f /tmp/n770_wifi_off ]; then "
            "    W_ST=OFF; "
            "  else "
            "    W_ST=IDLE; "
            "    set -f; OLD_IFS=$IFS; IFS='\n'; "
            "    for line in $(wpa_cli -i wlan0 status 2>/dev/null); do "
            "      case \"$line\" in "
            "        wpa_state=*) W_ST=${line#wpa_state=} ;; "
            "        ssid=*) W_SSID=${line#ssid=} ;; "
            "        ip_address=*) W_IP=${line#ip_address=} ;; "
            "      esac; "
            "    done; IFS=$OLD_IFS; set +f; "
            "    if [ \"$W_IP\" = \"-\" ]; then "
            "      for tok in $(ip -4 -o addr show dev wlan0 2>/dev/null); do "
            "        case \"$tok\" in */*) W_IP=${tok%%/*}; break;; esac; "
            "      done; "
            "    fi; "
            "  fi; "
            "fi; "
            "BT_AVAIL=0; BT_PWR=0; BT_CONN=; "
            "if [ -x /usr/bin/bluetoothctl ]; then "
            "  BT_AVAIL=1; "
            "  if [ -f /var/run/bluetoothd.pid ] && kill -0 \"$(cat /var/run/bluetoothd.pid)\" 2>/dev/null; then "
            "    if bluetoothctl show 2>/dev/null | grep -q 'Powered: yes'; then "
            "      BT_PWR=1; "
            "      BT_CONN=$(bluetoothctl devices Connected 2>/dev/null | sed -n 's/^Device [^ ]* //p' | head -n1); "
            "    fi; "
            "  fi; "
            "fi; "
            "printf 'usb_ip=%s\\nw_pres=%s\\nw_st=%s\\nw_ssid=%s\\nw_ip=%s\\nbt_avail=%s\\nbt_pwr=%s\\nbt_conn=%s\\n' "
            "\"$USB_IP\" \"$W_PRES\" \"$W_ST\" \"$W_SSID\" \"$W_IP\" \"$BT_AVAIL\" \"$BT_PWR\" \"$BT_CONN\" "
            ">/tmp/n770_stat.tmp && mv /tmp/n770_stat.tmp /tmp/n770_stat.txt "
            ") >/dev/null 2>&1 &"
        )

    def _read_bg_status(self):
        kv = {}
        try:
            with open("/tmp/n770_stat.txt", "r") as f:
                for line in f:
                    if "=" in line:
                        k, v = line.split("=", 1)
                        kv[k.strip()] = v.strip()
        except OSError:
            return
        self.usb_ip_cache = kv.get("usb_ip", "-") or "-"
        w_pres = kv.get("w_pres", "0") == "1"
        w_st = kv.get("w_st", "ABSENT" if not w_pres else "IDLE")
        w_ssid = kv.get("w_ssid", "-") or "-"
        w_ip = kv.get("w_ip", "-") or "-"
        if not w_pres:
            w_sum = "wlan0: absent"
        elif w_st == "OFF":
            w_sum = "Off"
        elif w_st == "COMPLETED" and w_ssid != "-":
            w_sum = "wlan0: " + w_ssid
        else:
            w_sum = "wlan0: " + w_st.lower()
        self.wifi_status_cache = {
            "iface_present": w_pres,
            "fw_present": wifi.has_firmware(),
            "state": w_st,
            "ssid": w_ssid,
            "ip": w_ip,
            "summary": w_sum,
        }
        bt_avail = kv.get("bt_avail", "0") == "1"
        bt_pwr = kv.get("bt_pwr", "0") == "1"
        bt_conn = kv.get("bt_conn", "")
        if not bt_avail:
            bt_sum = "BT: no bluez"
        elif not bt_pwr:
            bt_sum = "Off"
        elif bt_conn:
            bt_sum = bt_conn[:14]
        else:
            bt_sum = "On"
        self.bt_status_cache = {
            "available": bt_avail,
            "powered": bt_pwr,
            "connected_name": bt_conn,
            "summary": bt_sum,
        }

    def _paint_topbar_and_home(self, mem_pair, bat):
        used, tot = mem_pair
        wst = self.wifi_status_cache
        bst = self.bt_status_cache
        self._set_lbl(self.lbl_clock, read_clock_hm())

        # Top bar & Settings Wi-Fi
        w_on = wst["state"] not in ("OFF", "ABSENT")
        w_conn = wst["state"] == "COMPLETED" and wst["ssid"] != "-"
        if w_conn:
            self._set_col(self.lbl_top_wifi_ico, COL_GREEN)
            self._set_lbl(self.lbl_top_wifi, wst["ssid"][:12])
            self._set_col(self.lbl_top_wifi, COL_GREEN)
            if "wifi" in self.settings_subs:
                self._set_lbl(self.settings_subs["wifi"], wst["ssid"][:22])
                self._set_col(self.settings_icons["wifi"], COL_GREEN)
        elif not w_on:
            self._set_col(self.lbl_top_wifi_ico, 0x475569)
            self._set_lbl(self.lbl_top_wifi, "")
            self._set_col(self.lbl_top_wifi, COL_MUTED)
            if "wifi" in self.settings_subs:
                self._set_lbl(self.settings_subs["wifi"], "Off")
                self._set_col(self.settings_icons["wifi"], COL_MUTED)
        else:
            self._set_col(self.lbl_top_wifi_ico, COL_MUTED)
            self._set_lbl(self.lbl_top_wifi, "")
            self._set_col(self.lbl_top_wifi, COL_MUTED)
            if "wifi" in self.settings_subs:
                self._set_lbl(self.settings_subs["wifi"], wst["summary"][:22])
                self._set_col(self.settings_icons["wifi"], COL_TEXT)

        # Top bar & Settings BT
        bt_txt = ICO_BT if self.has_big_icons else "BT"
        self._set_lbl(self.lbl_top_bt, bt_txt)
        if "bluetooth" in self.settings_subs:
            self._set_lbl(self.settings_subs["bluetooth"], bst["summary"][:22])
        if bst["powered"]:
            self._set_col(self.lbl_top_bt, COL_ACCENT_HI)
            if "bluetooth" in self.settings_icons:
                self._set_col(self.settings_icons["bluetooth"], COL_ACCENT_HI)
        else:
            self._set_col(self.lbl_top_bt, 0x475569)
            if "bluetooth" in self.settings_icons:
                self._set_col(self.settings_icons["bluetooth"], COL_MUTED)

        # Top bar Battery & Settings System
        if bat is not None:
            is_chg = bat["status"] in ("Charging", "Full")
            bico = ICO_BOLT if bat["status"] == "Charging" else (ICO_BAT_FULL if bat["pct"] >= 70 else (ICO_BAT_MID if bat["pct"] >= 25 else ICO_BAT_LOW))
            self._set_lbl(self.lbl_top_bat, "%s %d%% %.2fV" % (bico if self.has_nf else ("CHG" if is_chg else "BAT"), bat["pct"], bat["mv"] / 1000.0))
            bcol = COL_GREEN if is_chg else (COL_RED if bat["pct"] <= 15 else (COL_AMBER if bat["pct"] <= 30 else COL_TEXT))
            self._set_col(self.lbl_top_bat, bcol)
            if "system" in self.settings_subs:
                self._set_lbl(self.settings_subs["system"], "%d/%dM · %d°C" % (used, tot, bat["temp_c"]))
        else:
            self._set_lbl(self.lbl_top_bat, "%d/%dM" % (used, tot))
            self._set_col(self.lbl_top_bat, COL_MUTED)
            if "system" in self.settings_subs:
                self._set_lbl(self.settings_subs["system"], "%d/%dM RAM" % (used, tot))

    def refresh_status(self):
        if gc.mem_free() < 512 * 1024:
            gc.collect()
        self._read_bg_status()
        self._trigger_bg_status()
        if self.active_view in ("home", "settings", "system"):
            self._mem_cache = read_mem_info()
        mem_pair = self._mem_cache
        used, tot = mem_pair
        wst = self.wifi_status_cache
        usb_ip = self.usb_ip_cache
        bat = read_battery_info()

        self._paint_topbar_and_home(mem_pair, bat)

        if self.active_view == "system":
            if bat is not None:
                is_chg = bat["status"] in ("Charging", "Full")
                bcol = COL_GREEN if is_chg else (COL_RED if bat["pct"] <= 15 else (COL_AMBER if bat["pct"] <= 30 else COL_TEXT))
                ac_txt = (" | AC %.2fV" % (bat["ac_mv"] / 1000.0)) if bat["ac_on"] else " | AC unplugged"
                self._set_lbl(self.lbl_bat, "Power: %d%% (%.2fV) %s%s" % (bat["pct"], bat["mv"] / 1000.0, bat["status"], ac_txt))
                self._set_col(self.lbl_bat, bcol)
            else:
                self._set_lbl(self.lbl_bat, "Power: charger driver not loaded")

            self._set_lbl(self.lbl_mem, "RAM: %d / %d MB used (MPy GC: %d KB free)" % (used, tot, gc.mem_free() // 1024))
            self._set_lbl(self.lbl_net, "Net: usb0=%s  |  %s (IP: %s)" % (usb_ip, wst["summary"], wst["ip"]))
            self._set_lbl(self.lbl_up, "Uptime: " + read_uptime() + "  |  NetSurf: " + ("Ready" if has_netsurf() else "Missing"))

    def run(self):
        last_stat = time.ticks_ms()
        while True:
            now = time.ticks_ms()
            typing = self._is_typing()
            need_refr = False

            # 1. Smooth slide animation for Quick Menu
            if self.qm_anim_active:
                self._tick_qm_anim(now)
                need_refr = True

            # 2. Context-aware hardware buttons
            hw_keys = self.hw_buttons.poll()
            if hw_keys:
                for k in hw_keys:
                    self.handle_hw_key(k)
                need_refr = True

            # 3. PTY terminal output
            if self.pty is not None:
                self.pty.poll()
                if self.pty.dirty and self.active_view == "terminal":
                    fname, _f, rows, _c = self._term_metrics()
                    self.term_lbl.set_text(self.pty.get_visible_text(rows, self.term_scroll))
                    if self.term_scroll > 0:
                        self._set_lbl(self.tlbl, "/bin/sh [%s] | PAGE -%d / %d (Dn=Live)" % (fname, self.term_scroll, len(self.pty.lines)))
                    else:
                        self._set_lbl(self.tlbl, "/bin/sh [%s] | Up/Dn=Page | Zoom=Font" % fname)
                    self.pty.dirty = False
                    need_refr = True

            # 4. Async Wi-Fi, BT, Mastodon & YouTube pollers (paused while typing on keyboard)
            if not typing:
                self._poll_wifi_op(now)
                self._poll_bt_op(now)
                if self.mastodon is not None and self.active_view == "mastodon":
                    self.mastodon.tick(now)
                if self.youtube is not None and self.active_view == "youtube":
                    self.youtube.tick(now)

                # 5. Periodic status refresh (every 5s, skipped while typing!)
                if time.ticks_diff(now, last_stat) >= 5000:
                    self.refresh_status()
                    last_stat = now
            elif self.mastodon is not None and self.active_view == "mastodon":
                self.mastodon.poll_login_server()

            if need_refr and self.disp_timer is not None:
                self.disp_timer.ready()

            wait_ms = lv.timer_handler()
            # Use sleep_ms (clock_nanosleep) — NEVER blocking poll(timeout>0), which hits
            # ~900ms OMAP1 32KHz timer slack stalls on Linux 6.12!
            if self.screen_off:
                time.sleep_ms(50)
            elif typing or self.qm_anim_active:
                time.sleep_ms(4)
            else:
                if wait_ms > 8:
                    wait_ms = 8
                elif wait_ms < 4:
                    wait_ms = 4
                time.sleep_ms(wait_ms)


def main():
    Nokia770OS().run()


if __name__ == "__main__":
    main()
