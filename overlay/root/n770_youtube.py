"""
n770OS Standalone YouTube Client (LVGL 9 MicroPython, 800x404 RGB565)
- Direct YouTube InnerTube search + stream resolution (no proxy / no API key)
- Async curl requests + batch 128x72 RGB565 thumbnails via n770-imgfetch
- Quality selector: 144p (best ARM9 fps) / 240p (2x HWA/fb scale) / Audio (music/podcasts)
- Quick preset topic chips, recent watch history, and 4-row iPhone US search keyboard
- Hands off cleanly to /usr/bin/n770-yt-launch (n770-ytplay C FFmpeg+ALSA player)
"""

import gc
import os
import sys
import time
import lvgl as lv

import n770_hw as hw
import n770_yt_api as ytapi

COL_BG = 0x0D1117
COL_BAR = 0x11161F
COL_CARD = 0x161B22
COL_CARD_FOC = 0x1B2434
COL_CARD_PR = 0x222D40
COL_BORDER = 0x30363D
COL_YT = 0xEF4444
COL_YT_HI = 0xF87171
COL_BLUE = 0x2563EB
COL_GREEN = 0x22C55E
COL_AMBER = 0xF59E0B
COL_BTN = 0x21262D
COL_TEXT = 0xF0F6FC
COL_MUTED = 0x8FA3B8

SPIN_CHARS = ("|", "/", "-", "\\")
QUALITIES = ("144p", "240p", "audio")
QUALITY_LABELS = {"144p": "144p", "240p": "240p", "audio": "Audio"}
PRESET_CHIPS = (
    ("Nokia 770", "nokia 770"),
    ("Lofi", "lofi hip hop radio"),
    ("Retro Tech", "retro computer tech"),
    ("Blender", "big buck bunny blender"),
    ("Synthwave", "synthwave chill"),
)


def _load_rgb565_dsc(path):
    try:
        with open(path, "rb") as f:
            hdr = f.read(8)
            if len(hdr) != 8 or hdr[:4] != b"N565":
                return None
            w = hdr[4] | (hdr[5] << 8)
            h = hdr[6] | (hdr[7] << 8)
            px = f.read()
        expected = w * h * 2
        if w <= 0 or h <= 0 or len(px) != expected:
            return None
        dsc = lv.image_dsc_t({
            "header": {
                "magic": lv.IMAGE_HEADER_MAGIC,
                "cf": lv.COLOR_FORMAT.RGB565,
                "w": w,
                "h": h,
                "stride": w * 2,
            },
            "data_size": expected,
            "data": px,
        })
        return w, h, px, dsc
    except Exception:
        return None


class YouTubeApp:
    """Self-contained LVGL 9 YouTube view mounted inside Nokia770OS (800x404 at y=42)."""

    def __init__(self, shell):
        self.shell = shell
        self.f_sm = shell.f_ui_sm
        self.f_md = shell.f_ui
        self.f_lg = shell.f_ui_lg

        self.thumbs = ytapi.ThumbCache()
        os.system("rm -f /tmp/yt_api/req_* 2>/dev/null")
        self.videos = []
        self.sel_idx = 0
        self.card_objs = []
        self.query = ""
        self.qual_idx = 0  # 0="144p", 1="240p", 2="audio"
        self.showing_history = False

        # Async job state
        self.job = None
        self.job_kind = ""  # "search" | "resolve"
        self.job_video = None
        self.spin_i = 0
        self.last_spin_ms = 0
        self.last_thumb_ms = 0

        # Thumbnail image refs & pending widget slots
        self._img_slots = []
        self._img_refs = []

        # Search keyboard overlay
        self.kb_open = False
        self.search_draft = ""

        # Styles
        self.st_bar = hw.make_flat_style(COL_BAR, border_hex=COL_BORDER, radius=0, pad=0, border_w=1)
        self.st_btn = hw.make_flat_style(COL_BTN, border_hex=COL_BORDER, text_hex=COL_TEXT, radius=6, pad=4, border_w=1)
        self.st_btn_pr = hw.make_flat_style(COL_CARD_PR, border_hex=COL_YT_HI, text_hex=0xFFFFFF, radius=6, pad=4, border_w=1)
        self.st_btn_yt = hw.make_flat_style(COL_YT, border_hex=COL_YT_HI, text_hex=0xFFFFFF, radius=6, pad=4, border_w=1)
        self.st_chip = hw.make_flat_style(COL_CARD, border_hex=COL_BORDER, text_hex=COL_MUTED, radius=12, pad=4, border_w=1)
        self.st_chip_pr = hw.make_flat_style(0x2B161A, border_hex=COL_YT, text_hex=COL_TEXT, radius=12, pad=4, border_w=1)
        self.st_card = hw.make_flat_style(COL_CARD, border_hex=COL_BORDER, text_hex=COL_TEXT, radius=8, pad=6, border_w=1)

        self._build_ui()

        # Restore last search results immediately if returning from video playback
        last_q, last_vids = ytapi.load_last_results()
        if last_vids:
            self.query = last_q
            self.videos = last_vids
            self.lbl_search_txt.set_text(last_q if last_q else "Search YouTube or Video ID...")
            self._render_list()
            self.thumbs.fetch_batch(self.videos)

    def _build_ui(self):
        root = lv.obj(self.shell.scr)
        root.set_size(800, 404)
        root.set_pos(0, 42)
        root.set_style_bg_color(lv.color_hex(COL_BG), 0)
        root.set_style_bg_opa(lv.OPA.COVER, 0)
        root.set_style_border_width(0, 0)
        root.set_style_pad_all(0, 0)
        root.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.root = root

        # ---- Top Search & Quality Bar (44px) ----
        top = lv.obj(root)
        top.set_size(800, 44)
        top.set_pos(0, 0)
        top.add_style(self.st_bar, 0)
        top.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        top.remove_flag(lv.obj.FLAG.SCROLLABLE)

        # Red YouTube badge
        badge = lv.obj(top)
        badge.set_size(34, 24)
        badge.set_pos(10, 10)
        badge.set_style_bg_color(lv.color_hex(COL_YT), 0)
        badge.set_style_bg_opa(lv.OPA.COVER, 0)
        badge.set_style_radius(6, 0)
        badge.set_style_border_width(0, 0)
        badge.set_style_pad_all(0, 0)
        badge.remove_flag(lv.obj.FLAG.SCROLLABLE)
        blbl = lv.label(badge)
        blbl.set_style_text_font(self.f_sm, 0)
        blbl.set_style_text_color(lv.color_hex(0xFFFFFF), 0)
        blbl.set_text(">")
        blbl.center()

        # Search input button (opens OSK)
        btn_search = lv.button(top)
        btn_search.set_size(452, 32)
        btn_search.set_pos(52, 6)
        btn_search.add_style(self.st_btn, 0)
        btn_search.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        self.lbl_search_txt = lv.label(btn_search)
        self.lbl_search_txt.set_style_text_font(self.f_sm, 0)
        self.lbl_search_txt.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_search_txt.set_text("Tap to search YouTube or enter Video ID...")
        self.lbl_search_txt.align(lv.ALIGN.LEFT_MID, 6, 0)
        btn_search.add_event_cb(lambda _e: self._open_search_kb(), lv.EVENT.CLICKED, None)

        # Quality toggle button (144p / 240p / Audio)
        btn_q = lv.button(top)
        btn_q.set_size(98, 32)
        btn_q.set_pos(512, 6)
        btn_q.add_style(self.st_btn_yt, 0)
        self.lbl_qual = lv.label(btn_q)
        self.lbl_qual.set_style_text_font(self.f_sm, 0)
        self.lbl_qual.set_text("Q: 144p")
        self.lbl_qual.center()
        btn_q.add_event_cb(lambda _e: self._cycle_quality(), lv.EVENT.CLICKED, None)

        # Recent / History button
        btn_hist = lv.button(top)
        btn_hist.set_size(84, 32)
        btn_hist.set_pos(618, 6)
        btn_hist.add_style(self.st_btn, 0)
        btn_hist.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        hlbl = lv.label(btn_hist)
        hlbl.set_style_text_font(self.f_sm, 0)
        hlbl.set_text("Recent")
        hlbl.center()
        btn_hist.add_event_cb(lambda _e: self._show_history(), lv.EVENT.CLICKED, None)

        # Search trigger button
        btn_go = lv.button(top)
        btn_go.set_size(80, 32)
        btn_go.set_pos(710, 6)
        btn_go.add_style(self.st_btn, 0)
        btn_go.add_style(self.st_btn_pr, lv.STATE.PRESSED)
        glbl = lv.label(btn_go)
        glbl.set_style_text_font(self.f_sm, 0)
        glbl.set_text("Search")
        glbl.center()
        btn_go.add_event_cb(lambda _e: self._open_search_kb(), lv.EVENT.CLICKED, None)

        # ---- Preset Chips & Status Strip (34px) ----
        chips = lv.obj(root)
        chips.set_size(800, 34)
        chips.set_pos(0, 44)
        chips.set_style_bg_color(lv.color_hex(COL_BG), 0)
        chips.set_style_bg_opa(lv.OPA.COVER, 0)
        chips.set_style_border_width(0, 0)
        chips.set_style_pad_all(0, 0)
        chips.remove_flag(lv.obj.FLAG.SCROLLABLE)

        cx = 10
        for label, q in PRESET_CHIPS:
            w = max(72, len(label) * 9 + 22)
            cb = lv.button(chips)
            cb.set_size(w, 26)
            cb.set_pos(cx, 4)
            cb.add_style(self.st_chip, 0)
            cb.add_style(self.st_chip_pr, lv.STATE.PRESSED)
            cl = lv.label(cb)
            cl.set_style_text_font(self.f_sm, 0)
            cl.set_text(label)
            cl.center()
            cb.add_event_cb(lambda _e, qq=q: self.start_search(qq), lv.EVENT.CLICKED, None)
            cx += w + 8

        self.lbl_status = lv.label(chips)
        self.lbl_status.set_style_text_font(self.f_sm, 0)
        self.lbl_status.set_style_text_color(lv.color_hex(COL_AMBER), 0)
        self.lbl_status.set_text("Standalone YouTube")
        self.lbl_status.align(lv.ALIGN.RIGHT_MID, -12, 0)

        # ---- Scrollable Video List (324px tall) ----
        lst = lv.obj(root)
        lst.set_size(784, 320)
        lst.set_pos(8, 80)
        lst.set_style_bg_color(lv.color_hex(COL_BG), 0)
        lst.set_style_bg_opa(lv.OPA.COVER, 0)
        lst.set_style_border_width(0, 0)
        lst.set_style_pad_all(2, 0)
        lst.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        lst.set_style_pad_row(8, 0)
        self.list_box = lst

        # ---- Search Keyboard Overlay (hidden by default) ----
        ov = lv.obj(root)
        ov.set_size(800, 404)
        ov.set_pos(0, 0)
        ov.set_style_bg_color(lv.color_hex(COL_BG), 0)
        ov.set_style_bg_opa(lv.OPA.COVER, 0)
        ov.set_style_border_width(0, 0)
        ov.set_style_pad_all(0, 0)
        ov.remove_flag(lv.obj.FLAG.SCROLLABLE)
        ov.add_flag(lv.obj.FLAG.HIDDEN)
        self.kb_overlay = ov

        # Input preview bar
        ibar = lv.obj(ov)
        ibar.set_size(780, 52)
        ibar.set_pos(10, 10)
        ibar.add_style(self.st_card, 0)
        ibar.set_style_border_color(lv.color_hex(COL_YT), 0)
        ibar.set_style_border_width(2, 0)
        ibar.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_kb_input = lv.label(ibar)
        self.lbl_kb_input.set_style_text_font(self.f_lg, 0)
        self.lbl_kb_input.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_kb_input.align(lv.ALIGN.LEFT_MID, 6, 0)

        btn_cancel = lv.button(ov)
        btn_cancel.set_size(110, 40)
        btn_cancel.set_pos(10, 70)
        btn_cancel.add_style(self.st_btn, 0)
        cl = lv.label(btn_cancel)
        cl.set_style_text_font(self.f_md, 0)
        cl.set_text("Cancel")
        cl.center()
        btn_cancel.add_event_cb(lambda _e: self._close_search_kb(), lv.EVENT.CLICKED, None)

        btn_clr = lv.button(ov)
        btn_clr.set_size(110, 40)
        btn_clr.set_pos(130, 70)
        btn_clr.add_style(self.st_btn, 0)
        crl = lv.label(btn_clr)
        crl.set_style_text_font(self.f_md, 0)
        crl.set_text("Clear")
        crl.center()
        btn_clr.add_event_cb(lambda _e: self._kb_clear(), lv.EVENT.CLICKED, None)

        btn_sub = lv.button(ov)
        btn_sub.set_size(140, 40)
        btn_sub.set_pos(650, 70)
        btn_sub.add_style(self.st_btn_yt, 0)
        sl = lv.label(btn_sub)
        sl.set_style_text_font(self.f_md, 0)
        sl.set_text("Search")
        sl.center()
        btn_sub.add_event_cb(lambda _e: self._submit_search_kb(), lv.EVENT.CLICKED, None)

        self.osk = hw.OnScreenKeyboard(ov, 800, 280, self._on_osk_key, enter_label="Search")
        self.osk.bm.set_pos(0, 124)

    def get_footer_hint(self):
        if self.kb_open:
            return "[Type] Query or Video ID   [Search/OK] Go   [Back] Cancel"
        return "[Up/Dn] Select  [OK] Play  [Zoom] Quality  [Full] Search  [Back] Back"

    def on_show(self):
        self.shell._update_footer_hints()
        if not self.videos and self.job is None:
            hist = ytapi.load_history()
            if hist:
                self.showing_history = True
                self.videos = hist
                self.lbl_status.set_text("Recent (%d)" % len(hist))
                self._render_list()
                self.thumbs.fetch_batch(self.videos)
            else:
                self.start_search("nokia 770")

    def on_hide(self):
        self._close_search_kb()

    def _set_status(self, txt, col=COL_AMBER):
        self.lbl_status.set_style_text_color(lv.color_hex(col), 0)
        self.lbl_status.set_text(txt)

    def _cycle_quality(self, step=1):
        self.qual_idx = (self.qual_idx + step) % len(QUALITIES)
        q = QUALITIES[self.qual_idx]
        self.lbl_qual.set_text("Q: " + QUALITY_LABELS[q])
        self._set_status("Quality: " + QUALITY_LABELS[q], COL_GREEN)

    def _show_history(self):
        hist = ytapi.load_history()
        self.showing_history = True
        self.videos = hist
        self.sel_idx = 0
        self.lbl_search_txt.set_text("Recent Watch History")
        self._set_status("Recent (%d)" % len(hist), COL_MUTED)
        self._render_list()
        if hist:
            self.thumbs.fetch_batch(hist)

    def _open_search_kb(self):
        self.kb_open = True
        self.search_draft = self.query
        self._update_kb_label()
        self.kb_overlay.remove_flag(lv.obj.FLAG.HIDDEN)
        self.shell._update_footer_hints()

    def _close_search_kb(self):
        if not self.kb_open:
            return
        self.kb_open = False
        self.kb_overlay.add_flag(lv.obj.FLAG.HIDDEN)
        self.shell._update_footer_hints()

    def _kb_clear(self):
        self.search_draft = ""
        self._update_kb_label()

    def _update_kb_label(self):
        self.lbl_kb_input.set_text((self.search_draft + "_") if self.search_draft else "Type search or Video ID...")

    def _on_osk_key(self, ch):
        if ch == "\b":
            self.search_draft = self.search_draft[:-1]
            self._update_kb_label()
        elif ch in ("\r", "\n"):
            self._submit_search_kb()
        else:
            if len(self.search_draft) < 60:
                self.search_draft += ch
                self._update_kb_label()

    def _submit_search_kb(self):
        q = self.search_draft.strip()
        self._close_search_kb()
        if not q:
            return
        vid = ytapi.extract_video_id(q)
        if vid:
            self.start_play({"id": vid, "title": "YouTube " + vid, "channel": "Direct ID", "duration": "", "views": ""})
        else:
            self.start_search(q)

    def start_search(self, query):
        if self.job is not None:
            self.job.cleanup()
            self.job = None
        self.showing_history = False
        self.query = query
        self.lbl_search_txt.set_text(query)
        self.lbl_search_txt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self._set_status("Searching...", COL_AMBER)
        self.job = ytapi.start_search(query)
        self.job_kind = "search"
        self.job_video = None

    def start_play(self, video):
        if self.job is not None:
            self.job.cleanup()
            self.job = None
        q = QUALITIES[self.qual_idx]
        self._set_status("Resolving %s..." % QUALITY_LABELS[q], COL_AMBER)
        self.job = ytapi.start_resolve(video["id"], q)
        self.job_kind = "resolve"
        self.job_video = video

    def _launch_player(self, stream_info, video):
        ytapi.add_history(video)
        ytapi.write_play_args(stream_info, fallback_title=video.get("title", ""))

        # Paint brief launch splash before handing /dev/fb0 to n770-ytplay
        splash = lv.obj(self.shell.scr)
        splash.set_size(800, 480)
        splash.set_pos(0, 0)
        splash.set_style_bg_color(lv.color_hex(COL_BG), 0)
        splash.set_style_bg_opa(lv.OPA.COVER, 0)
        splash.set_style_border_width(0, 0)
        splash.remove_flag(lv.obj.FLAG.SCROLLABLE)

        card = lv.obj(splash)
        card.set_size(520, 190)
        card.center()
        card.add_style(self.st_card, 0)
        card.set_style_border_color(lv.color_hex(COL_YT), 0)
        card.set_style_border_width(2, 0)
        card.remove_flag(lv.obj.FLAG.SCROLLABLE)

        l1 = lv.label(card)
        l1.set_style_text_font(self.f_lg, 0)
        l1.set_style_text_color(lv.color_hex(COL_YT_HI), 0)
        l1.set_text("Starting YouTube Stream...")
        l1.align(lv.ALIGN.TOP_MID, 0, 16)

        l2 = lv.label(card)
        l2.set_style_text_font(self.f_md, 0)
        l2.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        l2.set_text((video.get("title") or "")[:44])
        l2.align(lv.ALIGN.CENTER, 0, 4)

        l3 = lv.label(card)
        l3.set_style_text_font(self.f_sm, 0)
        l3.set_style_text_color(lv.color_hex(COL_GREEN), 0)
        l3.set_text(stream_info.get("label", "144p H.264+AAC"))
        l3.align(lv.ALIGN.BOTTOM_MID, 0, -18)

        lv.refr_now(self.shell.disp)
        self.shell.hw_buttons.close()
        os.system("(/usr/bin/n770-yt-launch /tmp/yt_play_args.env) >/var/log/ytlaunch.log 2>&1 &")
        sys.exit(0)

    def _clear_list(self):
        self._img_slots = []
        self._img_refs = []
        self.card_objs = []
        self.list_box.clean()
        gc.collect()

    def _render_list(self):
        self._clear_list()
        if not self.videos:
            lbl = lv.label(self.list_box)
            lbl.set_style_text_font(self.f_md, 0)
            lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lbl.set_text("No videos yet. Tap Search or pick a topic chip above.")
            return

        if self.sel_idx >= len(self.videos):
            self.sel_idx = 0

        for idx, v in enumerate(self.videos):
            card = lv.button(self.list_box)
            card.set_size(766, 86)
            card.add_style(self.st_card, 0)
            card.set_style_pad_all(6, 0)
            card.remove_flag(lv.obj.FLAG.SCROLLABLE)

            # Thumbnail container (128x72)
            tbox = lv.obj(card)
            tbox.set_size(128, 72)
            tbox.set_pos(2, 1)
            tbox.set_style_bg_color(lv.color_hex(0x0B0F15), 0)
            tbox.set_style_bg_opa(lv.OPA.COVER, 0)
            tbox.set_style_border_color(lv.color_hex(COL_BORDER), 0)
            tbox.set_style_border_width(1, 0)
            tbox.set_style_radius(5, 0)
            tbox.set_style_pad_all(0, 0)
            tbox.remove_flag(lv.obj.FLAG.SCROLLABLE)
            tbox.remove_flag(lv.obj.FLAG.CLICKABLE)

            img_w = lv.image(tbox)
            img_w.set_size(128, 72)
            img_w.set_pos(0, 0)
            img_w.add_flag(lv.obj.FLAG.HIDDEN)

            ph = lv.label(tbox)
            ph.set_style_text_font(self.f_sm, 0)
            ph.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            ph.set_text("YT")
            ph.center()

            # Duration badge over bottom-right of thumbnail
            dur = v.get("duration", "")
            if dur:
                db = lv.obj(tbox)
                db.set_size(min(64, len(dur) * 9 + 10), 18)
                db.align(lv.ALIGN.BOTTOM_RIGHT, -3, -3)
                db.set_style_bg_color(lv.color_hex(0x000000), 0)
                db.set_style_bg_opa(lv.OPA.COVER, 0)
                db.set_style_border_width(0, 0)
                db.set_style_radius(3, 0)
                db.set_style_pad_all(0, 0)
                db.remove_flag(lv.obj.FLAG.SCROLLABLE)
                dl = lv.label(db)
                dl.set_style_text_font(self.f_sm, 0)
                dl.set_style_text_color(lv.color_hex(0xFFFFFF), 0)
                dl.set_text(dur)
                dl.center()

            self._img_slots.append({
                "id": v["id"],
                "path": self.thumbs.path_for(v["id"]),
                "img": img_w,
                "ph": ph,
            })

            # Title
            lt = lv.label(card)
            lt.set_style_text_font(self.f_md, 0)
            lt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            lt.set_width(530)
            lt.set_pos(142, 4)
            lt.set_text(v.get("title", "")[:56])

            # Meta line (channel + views)
            meta = v.get("channel", "YouTube")
            if v.get("views"):
                meta += "  |  " + v["views"]
            lm = lv.label(card)
            lm.set_style_text_font(self.f_sm, 0)
            lm.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lm.set_width(530)
            lm.set_pos(142, 48)
            lm.set_text(meta)

            # Play pill on right
            play_p = lv.obj(card)
            play_p.set_size(68, 36)
            play_p.align(lv.ALIGN.RIGHT_MID, -6, 0)
            play_p.set_style_bg_color(lv.color_hex(COL_YT), 0)
            play_p.set_style_bg_opa(lv.OPA.COVER, 0)
            play_p.set_style_radius(6, 0)
            play_p.set_style_border_width(0, 0)
            play_p.remove_flag(lv.obj.FLAG.SCROLLABLE)
            play_p.remove_flag(lv.obj.FLAG.CLICKABLE)
            pl = lv.label(play_p)
            pl.set_style_text_font(self.f_sm, 0)
            pl.set_style_text_color(lv.color_hex(0xFFFFFF), 0)
            pl.set_text("Play")
            pl.center()

            card.add_event_cb(lambda _e, i=idx: self._on_card_click(i), lv.EVENT.CLICKED, None)
            self.card_objs.append(card)

        self._update_focus()
        self._poll_thumbs(force=True)

    def _update_focus(self):
        for i, c in enumerate(self.card_objs):
            if i == self.sel_idx:
                c.set_style_border_color(lv.color_hex(COL_YT), 0)
                c.set_style_border_width(2, 0)
                c.set_style_bg_color(lv.color_hex(COL_CARD_FOC), 0)
                try:
                    c.scroll_to_view(lv.ANIM.OFF)
                except Exception:
                    pass
            else:
                c.set_style_border_color(lv.color_hex(COL_BORDER), 0)
                c.set_style_border_width(1, 0)
                c.set_style_bg_color(lv.color_hex(COL_CARD), 0)

    def _on_card_click(self, idx):
        if 0 <= idx < len(self.videos):
            self.sel_idx = idx
            self._update_focus()
            self.start_play(self.videos[idx])

    def handle_key(self, key):
        if self.kb_open:
            if key == "ESC":
                self._close_search_kb()
            elif key == "ENTER":
                self._submit_search_kb()
            return True

        if key == "ESC":
            self.shell.go_back()
            return True
        if key == "UP" and self.videos:
            self.sel_idx = (self.sel_idx - 1) % len(self.videos)
            self._update_focus()
            return True
        if key == "DOWN" and self.videos:
            self.sel_idx = (self.sel_idx + 1) % len(self.videos)
            self._update_focus()
            return True
        if key == "ENTER" and self.videos:
            self.start_play(self.videos[self.sel_idx])
            return True
        if key == "ZOOM_IN":
            self._cycle_quality(1)
            return True
        if key == "ZOOM_OUT":
            self._cycle_quality(-1)
            return True
        if key == "FULLSCREEN":
            self._open_search_kb()
            return True
        return False

    def _poll_thumbs(self, force=False):
        if not self._img_slots:
            return
        now = time.ticks_ms()
        if not force and time.ticks_diff(now, self.last_thumb_ms) < 250:
            return
        self.last_thumb_ms = now
        remaining = []
        loaded = 0
        for slot in self._img_slots:
            if loaded < 3 and self.thumbs.has_thumb(slot["id"]):
                res = _load_rgb565_dsc(slot["path"])
                if res is not None:
                    _w, _h, px, dsc = res
                    self._img_refs.append((px, dsc))
                    try:
                        slot["img"].set_src(dsc)
                        slot["img"].remove_flag(lv.obj.FLAG.HIDDEN)
                        slot["ph"].add_flag(lv.obj.FLAG.HIDDEN)
                    except Exception:
                        pass
                    loaded += 1
                    continue
            remaining.append(slot)
        self._img_slots = remaining

    def tick(self, now):
        self._poll_thumbs()

        if self.job is None:
            return

        if time.ticks_diff(now, self.last_spin_ms) >= 180:
            self.last_spin_ms = now
            self.spin_i = (self.spin_i + 1) % len(SPIN_CHARS)
            verb = "Searching" if self.job_kind == "search" else "Resolving"
            self._set_status("%s %s" % (verb, SPIN_CHARS[self.spin_i]), COL_AMBER)

        if not self.job.poll():
            return

        job = self.job
        kind = self.job_kind
        vid = self.job_video
        self.job = None
        self.job_kind = ""
        self.job_video = None

        if job.http_code != 200:
            job.cleanup()
            self._set_status("HTTP %d (check Wi-Fi/clock)" % job.http_code, COL_YT)
            return

        if kind == "search":
            items = ytapi.parse_search_file(job.out_path, limit=12)
            job.cleanup()
            self.videos = items
            self.sel_idx = 0
            if items:
                ytapi.save_last_results(self.query, items)
                self._set_status("%d videos" % len(items), COL_GREEN)
                self._render_list()
                self.thumbs.fetch_batch(items)
            else:
                self._set_status("No results", COL_MUTED)
                self._render_list()
        elif kind == "resolve":
            q = QUALITIES[self.qual_idx]
            info, err = ytapi.parse_player_file(job.out_path, quality=q)
            job.cleanup()
            if info:
                self._set_status("Launching " + info.get("label", ""), COL_GREEN)
                self._launch_player(info, vid or {"id": "", "title": "YouTube"})
            else:
                self._set_status(err or "Stream unavailable", COL_YT)
