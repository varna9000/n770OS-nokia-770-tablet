"""
Nokia 770 low-level hardware helpers:
- Non-blocking hardware keypad & power button reader (/dev/input/event*)
- Interactive PTY shell wrapper (/dev/ptmx + BusyBox setsid -c /bin/sh -i)
- Reusable flat LVGL 9 on-screen keyboard widget (abc / ABC / 123#)
"""

import ffi
import os
import struct
import time
import lvgl as lv

# Verified ARM926T musl constants
O_RDONLY = 0
O_RDWR = 2
O_NOCTTY = 0x100
O_NONBLOCK = 0x800
O_CLOEXEC = 0x80000
TIOCSWINSZ = 0x5414
EVIOCGRAB = 0x40044590  # _IOW('E', 0x90, int)
KDSETMODE = 0x4B3A
KD_TEXT = 0x00
KD_GRAPHICS = 0x01

# Linux input event constants (sizeof(struct input_event) == 16 on ARM32 musl)
EV_KEY = 1
KEY_ESC = 1
KEY_ENTER = 28
KEY_F4 = 62       # Menu
KEY_F5 = 63       # Home
KEY_F6 = 64       # Fullscreen (top)
KEY_F7 = 65       # Zoom + (top)
KEY_F8 = 66       # Zoom - (top)
KEY_UP = 103
KEY_LEFT = 105
KEY_RIGHT = 106
KEY_DOWN = 108
KEY_POWER = 116

KEY_NAMES = {
    KEY_UP: "UP",
    KEY_DOWN: "DOWN",
    KEY_LEFT: "LEFT",
    KEY_RIGHT: "RIGHT",
    KEY_ENTER: "ENTER",
    KEY_ESC: "ESC",
    KEY_F4: "MENU",
    KEY_F5: "HOME",
    KEY_F6: "FULLSCREEN",
    KEY_F7: "ZOOM_IN",
    KEY_F8: "ZOOM_OUT",
    KEY_POWER: "POWER",
}

_libc = ffi.open("libc.so")
_c_open = _libc.func("i", "open", "si")
_c_read = _libc.func("i", "read", "ipi")
_c_write = _libc.func("i", "write", "ipi")
_c_close = _libc.func("i", "close", "i")
_c_posix_openpt = _libc.func("i", "posix_openpt", "i")
_c_grantpt = _libc.func("i", "grantpt", "i")
_c_unlockpt = _libc.func("i", "unlockpt", "i")
_c_ptsname = _libc.func("s", "ptsname", "i")
_c_ioctl = _libc.func("i", "ioctl", "iIp")
_c_ioctl_i = _libc.func("i", "ioctl", "iIi")


def find_input_devices():
    """Return dict of {'touch': path, 'keypads': [paths]} by scanning /sys/class/input."""
    base = "/sys/class/input"
    touch = None
    keypads = []
    try:
        entries = sorted(os.listdir(base))
    except OSError:
        return {"touch": "/dev/input/event1", "keypads": ["/dev/input/event0"]}

    for name in entries:
        if not name.startswith("event"):
            continue
        dev_path = "/dev/input/" + name
        try:
            with open(base + "/" + name + "/device/name", "r") as f:
                dev_name = f.read().strip().lower()
        except OSError:
            dev_name = ""

        if "ads7846" in dev_name or "touch" in dev_name:
            touch = dev_path
        elif "keypad" in dev_name or "pwrbutton" in dev_name or "keyboard" in dev_name:
            keypads.append(dev_path)

    return {
        "touch": touch or "/dev/input/event0",
        "keypads": keypads,
    }


class HwButtons:
    """Non-blocking exclusive reader for Nokia 770 hardware D-pad and bezel buttons."""

    def __init__(self, paths):
        self.fds = []
        self._buf = bytearray(16 * 16)
        self._pwr_down_ms = None
        self._pwr_long_fired = False
        for p in paths:
            fd = _c_open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
            if fd >= 0:
                # Exclusively grab keypad so tty0/getty does not echo ^[[A onto /dev/fb0
                _c_ioctl_i(fd, EVIOCGRAB, 1)
                self.fds.append(fd)

    def poll(self):
        """Return list of key name strings pressed/repeated since last poll."""
        events = []
        now = time.ticks_ms()
        for fd in self.fds:
            while True:
                n = _c_read(fd, self._buf, len(self._buf))
                if n <= 0:
                    break
                count = n // 16
                for i in range(count):
                    off = i * 16
                    _sec, _usec, ev_type, code, val = struct.unpack_from("<IIHHi", self._buf, off)
                    if ev_type != EV_KEY:
                        continue
                    if code == KEY_POWER:
                        if val == 1:
                            self._pwr_down_ms = now
                            self._pwr_long_fired = False
                        elif val == 0:
                            if self._pwr_down_ms is not None and not self._pwr_long_fired:
                                events.append("POWER")
                            self._pwr_down_ms = None
                            self._pwr_long_fired = False
                        continue
                    if val in (1, 2):
                        name = KEY_NAMES.get(code)
                        if name:
                            # Allow repeat only on arrows & zoom keys
                            if val == 1 or name in ("UP", "DOWN", "LEFT", "RIGHT", "ZOOM_IN", "ZOOM_OUT"):
                                events.append(name)
        if self._pwr_down_ms is not None and not self._pwr_long_fired:
            if time.ticks_diff(now, self._pwr_down_ms) >= 2500:
                self._pwr_long_fired = True
                events.append("POWER_LONG")
        return events

    def close(self):
        for fd in self.fds:
            _c_ioctl_i(fd, EVIOCGRAB, 0)
            _c_close(fd)
        self.fds = []


class PtyShell:
    """Interactive BusyBox /bin/sh session over a Linux PTY."""

    def __init__(self, rows=13, cols=94):
        self.master_fd = -1
        self.slave_name = None
        self.rows = rows
        self.cols = cols
        self._buf = bytearray(2048)
        self._esc_state = 0  # 0=normal, 1=got ESC, 2=CSI, 3=OSC
        self._utf8_buf = bytearray()
        self._utf8_need = 0
        self.lines = ["\uf17c Nokia 770 ash (JetBrainsMono Nerd Font) \u2500 Zoom +/- = Font"]
        self.cur_line = ""
        self.cur_col = 0
        self.dirty = True
        self.start()

    def start(self):
        fd = _c_posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK)
        if fd < 0:
            self.lines.append("[PTY error: posix_openpt failed]")
            return
        _c_grantpt(fd)
        _c_unlockpt(fd)
        sname = _c_ptsname(fd)
        if not sname:
            _c_close(fd)
            self.lines.append("[PTY error: ptsname failed]")
            return
        self.master_fd = fd
        self.slave_name = sname
        self.resize(self.rows, self.cols)
        # Launch interactive BusyBox ash with controlling terminal cleanly via setsid -c
        cmd = (
            "TERM=vt100 LANG=C.UTF-8 HOME=/root "
            "PS1='\uf17c root@n770:\\w# ' "
            "setsid -c /bin/sh -i <%s >%s 2>&1 &"
        ) % (sname, sname)
        os.system(cmd)

    def resize(self, rows, cols):
        self.rows = rows
        self.cols = cols
        if self.master_fd >= 0:
            ws = struct.pack("HHHH", rows, cols, 0, 0)
            _c_ioctl(self.master_fd, TIOCSWINSZ, ws)

    def write(self, data):
        if self.master_fd < 0:
            return
        if isinstance(data, str):
            b = data.encode("utf-8")
        else:
            b = data
        if b:
            _c_write(self.master_fd, b, len(b))

    def clear(self):
        self.lines = []
        self.cur_line = ""
        self.cur_col = 0
        self.dirty = True

    def poll(self):
        """Read pending bytes from PTY master without blocking. Returns True if display changed."""
        if self.master_fd < 0:
            return False
        changed = False
        for _ in range(8):
            n = _c_read(self.master_fd, self._buf, len(self._buf))
            if n <= 0:
                break
            changed = True
            self._feed(self._buf[:n])
        if changed:
            self.dirty = True
        return changed

    def _feed(self, data):
        for b in data:
            if self._esc_state == 1:
                if b == 91:  # '[' CSI
                    self._esc_state = 2
                    self._csi = ""
                elif b == 93:  # ']' OSC
                    self._esc_state = 3
                else:
                    self._esc_state = 0
                continue
            elif self._esc_state == 2:
                if 64 <= b <= 126:  # CSI final byte
                    self._handle_csi(self._csi, chr(b))
                    self._esc_state = 0
                else:
                    if len(self._csi) < 24:
                        self._csi += chr(b)
                continue
            elif self._esc_state == 3:
                if b == 7 or b == 27:  # BEL or ESC ends OSC
                    self._esc_state = 0
                continue

            if self._utf8_need > 0:
                if (b & 0xC0) == 0x80:
                    self._utf8_buf.append(b)
                    self._utf8_need -= 1
                    if self._utf8_need == 0:
                        try:
                            ch = self._utf8_buf.decode("utf-8")
                            if ch:
                                self._put_char(ch)
                        except UnicodeError:
                            pass
                        self._utf8_buf = bytearray()
                    continue
                else:
                    self._utf8_buf = bytearray()
                    self._utf8_need = 0

            if b == 27:  # ESC
                self._esc_state = 1
            elif b == 13:  # CR
                self.cur_col = 0
            elif b == 10:  # LF
                self.lines.append(self.cur_line)
                if len(self.lines) > 400:
                    self.lines = self.lines[-400:]
                self.cur_line = ""
                self.cur_col = 0
            elif b == 8 or b == 127:  # BS / DEL
                if self.cur_col > 0:
                    self.cur_col -= 1
            elif b == 9:  # TAB
                spaces = 4 - (self.cur_col % 4)
                for _ in range(spaces):
                    self._put_char(" ")
            elif b == 7:  # BEL
                pass
            elif 32 <= b < 127:
                self._put_char(chr(b))
            elif (b & 0xE0) == 0xC0:
                self._utf8_buf = bytearray([b])
                self._utf8_need = 1
            elif (b & 0xF0) == 0xE0:
                self._utf8_buf = bytearray([b])
                self._utf8_need = 2
            elif (b & 0xF8) == 0xF0:
                self._utf8_buf = bytearray([b])
                self._utf8_need = 3

    def _put_char(self, ch):
        if self.cur_col >= self.cols:
            self.lines.append(self.cur_line)
            if len(self.lines) > 400:
                self.lines = self.lines[-400:]
            self.cur_line = ""
            self.cur_col = 0
        if self.cur_col < len(self.cur_line):
            self.cur_line = self.cur_line[:self.cur_col] + ch + self.cur_line[self.cur_col + 1:]
        elif self.cur_col == len(self.cur_line):
            self.cur_line += ch
        else:
            self.cur_line += (" " * (self.cur_col - len(self.cur_line))) + ch
        self.cur_col += 1

    def _handle_csi(self, params, cmd):
        if cmd == "K":  # Erase in line
            if params in ("", "0"):
                self.cur_line = self.cur_line[:self.cur_col]
            elif params == "2":
                self.cur_line = ""
                self.cur_col = 0
        elif cmd == "J":  # Erase display
            if params in ("", "0"):
                self.cur_line = self.cur_line[:self.cur_col]
            elif params in ("2", "3"):
                self.lines = []
                self.cur_line = ""
                self.cur_col = 0
        elif cmd == "D":  # Cursor left
            n = int(params) if params.isdigit() else 1
            self.cur_col = max(0, self.cur_col - n)
        elif cmd == "C":  # Cursor right
            n = int(params) if params.isdigit() else 1
            self.cur_col = min(self.cols, self.cur_col + n)
        elif cmd == "P":  # Delete character (DCH)
            n = int(params) if params.isdigit() else 1
            self.cur_line = self.cur_line[:self.cur_col] + self.cur_line[self.cur_col + n:]
        elif cmd == "H" or cmd == "f":
            if params in ("", "1;1"):
                self.cur_col = 0

    def get_visible_text(self, max_rows, scroll_offset=0):
        tail = self.cur_line[self.cur_col:].rstrip()
        line_with_cur = self.cur_line[:self.cur_col] + "_" + tail
        all_lines = self.lines + [line_with_cur]
        total = len(all_lines)
        end = max(1, total - scroll_offset)
        start = max(0, end - max_rows)
        return "\n".join(all_lines[start:end])

    def close(self):
        if self.master_fd >= 0:
            _c_close(self.master_fd)
            self.master_fd = -1


def make_flat_style(bg_hex, border_hex=None, text_hex=0xE6EDF3, radius=5, pad=8, border_w=2):
    st = lv.style_t()
    st.init()
    st.set_bg_color(lv.color_hex(bg_hex))
    st.set_bg_opa(lv.OPA.COVER)
    st.set_shadow_width(0)
    st.set_radius(radius)
    st.set_text_color(lv.color_hex(text_hex))
    st.set_pad_all(pad)
    if border_hex is not None:
        st.set_border_color(lv.color_hex(border_hex))
        st.set_border_width(border_w)
    else:
        st.set_border_width(0)
    return st


class OnScreenKeyboard:
    """iPhone US English 4-row dark resistive-touch keyboard (abc / ABC / CAPS / 123 / #+=)."""

    MAP_LOWER = [
        "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
        " ", "a", "s", "d", "f", "g", "h", "j", "k", "l", " ", "\n",
        "SHIFT", "z", "x", "c", "v", "b", "n", "m", "BKSP", "\n",
        "123", "space", "return", "",
    ]
    MAP_UPPER = [
        "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
        " ", "A", "S", "D", "F", "G", "H", "J", "K", "L", " ", "\n",
        "SHIFT", "Z", "X", "C", "V", "B", "N", "M", "BKSP", "\n",
        "123", "space", "return", "",
    ]
    MAP_SYM1 = [
        "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
        "-", "/", ":", ";", "(", ")", "$", "&", "@", '"', "\n",
        "#+=", ".", ",", "?", "!", "'", "BKSP", "\n",
        "ABC", "space", "return", "",
    ]
    MAP_SYM2 = [
        "[", "]", "{", "}", "#", "%", "^", "*", "+", "=", "\n",
        "_", "\\", "|", "~", "<", ">", "`", "$", "&", '"', "\n",
        "123", ".", ",", "?", "!", "'", "BKSP", "\n",
        "ABC", "space", "return", "",
    ]

    def __init__(self, parent, width, height, on_key, enter_label="return"):
        self.on_key = on_key
        self.mode = "lower"  # "lower" | "upper" | "caps" | "sym1" | "sym2"
        self.enter_label = enter_label
        self._last_shift_ms = 0

        self.bm = lv.buttonmatrix(parent)
        self.bm.set_size(width, height)
        self._apply_styles()
        self._set_mode("lower")
        self.bm.add_event_cb(self._on_event, lv.EVENT.VALUE_CHANGED, None)

    def _apply_styles(self):
        st_bg = make_flat_style(0x141922, border_hex=0x2B3A4E, radius=0, pad=5, border_w=2)
        st_bg.set_pad_row(6)
        st_bg.set_pad_column(5)

        key_font = lv.font_jbmono_nf_22 if hasattr(lv, "font_jbmono_nf_22") else lv.font_montserrat_24
        st_btn = make_flat_style(0x2A3342, border_hex=0x3F4D63, text_hex=0xFFFFFF, radius=6, pad=0, border_w=1)
        st_btn.set_text_font(key_font)

        # Dark slate style for modifier keys (via CTRL.CHECKED)
        st_mod = make_flat_style(0x1B2230, border_hex=0x36445A, text_hex=0xCBD5E1, radius=6, pad=0, border_w=1)
        st_mod.set_text_font(lv.font_jbmono_nf_18 if hasattr(lv, "font_jbmono_nf_18") else lv.font_montserrat_16)

        st_pr = make_flat_style(0x2563EB, border_hex=0x60A5FA, text_hex=0xFFFFFF, radius=6, pad=0, border_w=1)

        self.bm.add_style(st_bg, 0)
        self.bm.add_style(st_btn, lv.PART.ITEMS)
        self.bm.add_style(st_mod, lv.PART.ITEMS | lv.STATE.CHECKED)
        self.bm.add_style(st_pr, lv.PART.ITEMS | lv.STATE.PRESSED)

    def _set_mode(self, mode):
        self.mode = mode
        if mode in ("upper", "caps"):
            m = list(self.MAP_UPPER)
            if mode == "caps":
                m[23] = "CAPS"
        elif mode == "sym1":
            m = list(self.MAP_SYM1)
        elif mode == "sym2":
            m = list(self.MAP_SYM2)
        else:
            m = list(self.MAP_LOWER)

        m[-2] = self.enter_label
        self.bm.set_map(m)
        self.bm.clear_button_ctrl_all(lv.buttonmatrix.CTRL.HIDDEN | lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)

        if mode in ("lower", "upper", "caps"):
            # Row 1: 0..9 width 2 (total 20)
            for i in range(10):
                self.bm.set_button_width(i, 2)
            # Row 2: 10 (hidden spacer w=1), 11..19 (a..l w=2), 20 (hidden spacer w=1) -> exact iOS centered stagger!
            self.bm.set_button_width(10, 1)
            self.bm.set_button_ctrl(10, lv.buttonmatrix.CTRL.HIDDEN)
            for i in range(11, 20):
                self.bm.set_button_width(i, 2)
            self.bm.set_button_width(20, 1)
            self.bm.set_button_ctrl(20, lv.buttonmatrix.CTRL.HIDDEN)
            # Row 3: 21=SHIFT(3), 22..28=z..m(2), 29=BKSP(3) (total 20)
            self.bm.set_button_width(21, 3)
            for i in range(22, 29):
                self.bm.set_button_width(i, 2)
            self.bm.set_button_width(29, 3)
            # Row 4: 30=123(4), 31=space(12), 32=return(4) (total 20)
            self.bm.set_button_width(30, 4)
            self.bm.set_button_width(31, 12)
            self.bm.set_button_width(32, 4)
            # Modifier shading (leave SHIFT bright when upper/caps so active state is unmistakable!)
            if mode == "lower":
                self.bm.set_button_ctrl(21, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)
            else:
                self.bm.set_button_ctrl(21, lv.buttonmatrix.CTRL.NO_REPEAT)
            self.bm.set_button_ctrl(29, lv.buttonmatrix.CTRL.CHECKED)
            self.bm.set_button_ctrl(30, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)
            self.bm.set_button_ctrl(32, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)
        else:
            # SYM1 / SYM2: Row 1 (0..9 w=2), Row 2 (10..19 w=2)
            for i in range(20):
                self.bm.set_button_width(i, 2)
            # Row 3: 20=#+=/123(3), 21..25=punctuation(3), 26=BKSP(3)
            for i in range(20, 27):
                self.bm.set_button_width(i, 3)
            # Row 4: 27=ABC(4), 28=space(12), 29=return(4)
            self.bm.set_button_width(27, 4)
            self.bm.set_button_width(28, 12)
            self.bm.set_button_width(29, 4)
            self.bm.set_button_ctrl(20, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)
            self.bm.set_button_ctrl(26, lv.buttonmatrix.CTRL.CHECKED)
            self.bm.set_button_ctrl(27, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)
            self.bm.set_button_ctrl(29, lv.buttonmatrix.CTRL.CHECKED | lv.buttonmatrix.CTRL.NO_REPEAT)

    def _on_event(self, _e):
        idx = self.bm.get_selected_button()
        txt = self.bm.get_button_text(idx)
        if not txt or txt == " ":
            return
        if txt == "SHIFT":
            now = time.ticks_ms()
            if self.mode == "lower":
                self._last_shift_ms = now
                self._set_mode("upper")
            elif self.mode == "upper" and time.ticks_diff(now, self._last_shift_ms) <= 500:
                self._set_mode("caps")
            else:
                self._set_mode("lower")
        elif txt == "CAPS":
            self._set_mode("lower")
        elif txt == "ABC":
            self._set_mode("lower")
        elif txt == "123":
            self._set_mode("sym1")
        elif txt == "#+=":
            self._set_mode("sym2")
        elif txt == "space":
            self.on_key(" ")
        elif txt == "BKSP":
            self.on_key("\x08")
        elif txt == self.enter_label or txt == "return":
            self.on_key("\r")
        else:
            self.on_key(txt)
            if self.mode == "upper":
                self._set_mode("lower")
