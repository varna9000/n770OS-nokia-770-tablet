"""
n770OS Native Mastodon Client (LVGL 9 MicroPython, 800x480 RGB565)
- Timeline Feed (Home / Local / Public / Notifs) with loaded 36x36 avatars & inline photo thumbs
- Post Detail & Thread View with large inline photo, Reply / Boost / Fav / Open Link (NetSurf)
- Fullscreen Image Zoom Viewer (760x340 RGB565, memory freed on close)
- Instance Setup & lv.qrcode OAuth2 Phone-Scan Login + Zero-Login Public Browsing
- Compose / Reply Modal with resistive-touch QWERTY keyboard
- Full Hardware Bezel Key support (D-Pad, OK, Zoom+/- font size, Back, Menu)
"""

import gc
import time
import lvgl as lv

import n770_hw as hw
import n770_masto_api as api

# Palette matching n770OS + approved Mastodon mockups
COL_BG = 0x0D1117
COL_BAR = 0x11161F
COL_CARD = 0x161B22
COL_CARD_FOC = 0x1B2434
COL_CARD_PR = 0x222D40
COL_BORDER = 0x30363D
COL_MASTO = 0x6364FF
COL_MASTO_HI = 0x818CF8
COL_BLUE = 0x2563EB
COL_GREEN = 0x16A34A
COL_GREEN_HI = 0x22C55E
COL_AMBER = 0xD97706
COL_AMBER_HI = 0xF59E0B
COL_RED = 0xEF4444
COL_BTN = 0x21262D
COL_TEXT = 0xF0F6FC
COL_MUTED = 0x8FA3B8

SPIN_CHARS = ("|", "/", "-", "\\")
PRESET_INSTANCES = ("fosstodon.org", "hachyderm.io", "mastodon.social")


class MastodonApp:
    """Self-contained LVGL 9 Mastodon view mounted inside Nokia770OS (800x404 at y=42)."""

    def __init__(self, shell):
        self.shell = shell
        self.cfg = api.load_config()
        self.img_cache = api.ImageCache()

        # Fonts (Zoom +/- adjusts body font size)
        self.f_sm = shell.f_ui_sm
        self.f_md = shell.f_ui
        self.f_lg = shell.f_ui_lg
        self.body_fonts = [self.f_sm, self.f_md, self.f_lg]
        self.font_idx = max(0, min(2, int(self.cfg.get("font_idx", 1))))

        # State
        self.subview = "timeline"  # "timeline" | "thread" | "login"
        self.feed = "home" if self.cfg.get("access_token") else "local"
        self.posts = []
        self.sel_idx = 0
        self.card_objs = []
        self.revealed_cw = set()

        # Followed hashtags & own profile wall state
        self.followed_tags = []
        self.active_tag = ""
        self.profile_info = None
        self.profile_filter = "posts"  # "posts" | "media" | "bookmarks"

        # Thread state
        self.thread_post = None
        self.thread_ancestors = []
        self.thread_replies = []

        # Async jobs
        self.active_job = None
        self.job_kind = ""
        self.job_extra = None
        self.spin_i = 0
        self.last_spin_ms = 0
        self.last_img_poll_ms = 0

        # Active LVGL image bindings waiting for .565 files: list of dict
        # {path, img_widget, placeholder_widget, target_w, target_h, is_zoom}
        self._img_slots = []
        # Strong Python refs to (raw_bytes, lv.image_dsc_t) currently displayed
        self._img_refs = []

        # Modals
        self.compose_open = False
        self.compose_reply_id = ""
        self.compose_reply_acct = ""
        self.compose_text = ""
        self.compose_vis_idx = 0
        self.compose_vis_opts = ("public", "unlisted", "private")

        self.login_kb_open = False
        self.login_kb_field = "instance"  # "instance" | "code"
        self.login_instance_draft = self.cfg.get("instance", api.DEFAULT_INSTANCE)
        self.login_code_draft = ""
        self.login_qr_url = ""
        self.cb_srv = api.OAuthCallbackServer(8770)
        self.cb_ip = ""
        self.cb_is_wifi = False

        self.zoom_open = False
        self.zoom_media = []
        self.zoom_idx = 0
        self.zoom_img_ref = None
        self.zoom_pending_path = ""

        # Reusable flat styles
        self.st_bar = hw.make_flat_style(COL_BAR, border_hex=COL_BORDER, radius=0, pad=0, border_w=1)
        self.st_pill = hw.make_flat_style(COL_BTN, border_hex=COL_BORDER, text_hex=COL_TEXT, radius=6, pad=4, border_w=1)
        self.st_pill_act = hw.make_flat_style(COL_MASTO, border_hex=COL_MASTO_HI, text_hex=0xFFFFFF, radius=6, pad=4, border_w=1)
        self.st_btn_blue = hw.make_flat_style(COL_BLUE, border_hex=0x60A5FA, text_hex=0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_green = hw.make_flat_style(COL_GREEN, border_hex=COL_GREEN_HI, text_hex=0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_amber = hw.make_flat_style(COL_AMBER, border_hex=COL_AMBER_HI, text_hex=0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_masto = hw.make_flat_style(COL_MASTO, border_hex=COL_MASTO_HI, text_hex=0xFFFFFF, radius=6, pad=6, border_w=1)
        self.st_btn_dark = hw.make_flat_style(COL_BTN, border_hex=COL_BORDER, text_hex=COL_TEXT, radius=6, pad=6, border_w=1)
        self.st_card = hw.make_flat_style(COL_CARD, border_hex=COL_BORDER, text_hex=COL_TEXT, radius=0, pad=10, border_w=1)

        # Root container inside n770OS
        self.root = lv.obj(shell.scr)
        self.root.set_size(800, 404)
        self.root.set_pos(0, 42)
        self.root.set_style_bg_color(lv.color_hex(COL_BG), 0)
        self.root.set_style_bg_opa(lv.OPA.COVER, 0)
        self.root.set_style_border_width(0, 0)
        self.root.set_style_pad_all(0, 0)
        self.root.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.root.add_flag(lv.obj.FLAG.HIDDEN)

        self._build_timeline_view()
        self._build_thread_view()
        self._build_login_view()
        self._build_compose_modal()
        self._build_login_kb_modal()
        self._build_zoom_modal()

        self._show_subview("timeline", refresh_footer=False)

    # -------------------- PUBLIC HOOKS FOR Nokia770OS --------------------
    def on_show(self):
        self._update_tab_styles()
        self._update_img_toggle_style()
        self._update_account_btn()
        if self.subview == "login":
            self._open_login_view()
            return
        if not self.posts:
            # Show cached timeline immediately if available, then refresh in background
            ckey = "%s:%s" % (self.cfg["instance"], self.feed)
            cached = api.load_cached_timeline(ckey)
            if cached:
                self.posts = cached
                self._render_timeline()
            self.refresh_timeline()
        else:
            self._show_subview(self.subview)

    def on_hide(self):
        self.close_zoom()
        self.cb_srv.stop()

    def get_footer_hint(self):
        if self.zoom_open:
            return "[Lt/Rt] Prev/Next Photo   [OK/Back] Close Zoom   [Home] Home"
        if self.compose_open:
            return "[Tap] Type   [2x SHIFT] CAPS   [Post] Publish   [Back] Cancel"
        if self.login_kb_open:
            return "[Tap Keys] Edit Field   [DONE] Apply   [Back] Cancel"
        if self.subview == "login":
            return "[Tap] Choose Server or Browse Public   [Back] Timeline   [Home] Home"
        if self.subview == "thread":
            return "[Up/Dn] Scroll   [OK] Zoom Image   [Zoom] Font   [Back] Timeline"
        return "[Up/Dn] Select  [OK] Thread  [Lt/Rt] Tabs  [Zoom] Font  [Back] Home"

    def handle_key(self, key):
        if self.zoom_open:
            if key in ("ESC", "ENTER"):
                self.close_zoom()
            elif key == "LEFT":
                self._zoom_step(-1)
            elif key == "RIGHT":
                self._zoom_step(1)
            return True

        if self.compose_open:
            if key == "ESC":
                self._close_compose()
            return True

        if self.login_kb_open:
            if key == "ESC":
                self._close_login_kb()
            return True

        if key == "ZOOM_IN":
            self._set_font_idx(self.font_idx + 1)
            return True
        if key == "ZOOM_OUT":
            self._set_font_idx(self.font_idx - 1)
            return True

        if self.subview == "login":
            if key == "ESC":
                self._show_subview("timeline")
                return True
            return False

        if self.subview == "thread":
            if key == "ESC":
                self._show_subview("timeline")
                return True
            elif key == "UP":
                self.thread_list.scroll_by(0, 120, False)
                return True
            elif key == "DOWN":
                self.thread_list.scroll_by(0, -120, False)
                return True
            elif key == "ENTER":
                if self.thread_post and self.thread_post.get("media"):
                    self.open_zoom(self.thread_post["media"], 0)
                elif self.thread_post:
                    self._open_compose(reply_to=self.thread_post)
                return True
            return False

        # Timeline subview
        if key == "UP":
            self._select_card(self.sel_idx - 1)
            return True
        elif key == "DOWN":
            self._select_card(self.sel_idx + 1)
            return True
        elif key == "LEFT":
            self._cycle_tab(-1)
            return True
        elif key == "RIGHT":
            self._cycle_tab(1)
            return True
        elif key == "ENTER":
            if 0 <= self.sel_idx < len(self.posts):
                self.open_thread(self.posts[self.sel_idx])
            else:
                self.refresh_timeline()
            return True
        elif key == "ESC":
            self.shell.go_back()
            return True
        return False

    def poll_login_server(self):
        if self.subview != "login":
            return
        if self.cb_srv.sock is None:
            self.cb_srv.start()
        cb_res = self.cb_srv.poll()
        if cb_res is not None:
            mode, code = cb_res
            self._on_callback_code(mode, code)

    def tick(self, now_ms):
        # 1. Poll active Mastodon REST curl job
        if self.active_job is not None:
            if time.ticks_diff(now_ms, self.last_spin_ms) >= 180:
                self.last_spin_ms = now_ms
                self.spin_i = (self.spin_i + 1) % len(SPIN_CHARS)
                self._update_busy_banner()
            if self.active_job.poll():
                job = self.active_job
                kind = self.job_kind
                extra = self.job_extra
                self.active_job = None
                self.job_kind = ""
                self.job_extra = None
                self._on_job_done(job, kind, extra)

        # 2. Poll local OAuth2 callback server when on Login view (zero-typing!)
        self.poll_login_server()

        # 3. Poll async RGB565 image fetcher + progressively attach loaded images
        if time.ticks_diff(now_ms, self.last_img_poll_ms) >= 220:
            self.last_img_poll_ms = now_ms
            if self.active_job is None:
                self.img_cache.tick()
            self._poll_image_slots()

    # -------------------- BUILD TIMELINE VIEW (LEFT SIDEBAR + FEED + PAGE RAIL) --------------------
    def _build_timeline_view(self):
        v = lv.obj(self.root)
        v.set_size(800, 404)
        v.set_pos(0, 0)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.v_timeline = v

        # 1. LEFT NAVIGATION SIDEBAR (132x404, large 18px font!)
        sb = lv.obj(v)
        sb.set_size(132, 404)
        sb.set_pos(0, 0)
        sb.set_style_bg_color(lv.color_hex(COL_BAR), 0)
        sb.set_style_bg_opa(lv.OPA.COVER, 0)
        sb.set_style_border_width(1, 0)
        sb.set_style_border_side(lv.BORDER_SIDE.RIGHT, 0)
        sb.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        sb.set_style_radius(0, 0)
        sb.set_style_pad_all(0, 0)
        sb.remove_flag(lv.obj.FLAG.SCROLLABLE)

        # Prominent + Toot button at top of sidebar
        self.btn_toot = lv.button(sb)
        self.btn_toot.set_size(116, 38)
        self.btn_toot.set_pos(8, 8)
        self.btn_toot.add_style(self.st_btn_masto, 0)
        lt = lv.label(self.btn_toot)
        lt.set_style_text_font(self.f_md, 0)
        lt.set_text("+ Toot")
        lt.center()
        self.btn_toot.add_event_cb(lambda _e: self._on_compose_btn(), lv.EVENT.CLICKED, None)

        # 6 spacious 18px navigation buttons
        self.tab_order = ("home", "local", "public", "tags", "notifs", "profile")
        nav_defs = (
            ("home",    "Home"),
            ("local",   "Local"),
            ("public",  "Public"),
            ("tags",    "# Tags"),
            ("notifs",  "Notifs"),
            ("profile", "Profile"),
        )
        self.tab_btns = {}
        self.tab_lbls = {}
        ny = 56
        for tid, label in nav_defs:
            b = lv.button(sb)
            b.set_size(116, 40)
            b.set_pos(8, ny)
            b.set_style_bg_color(lv.color_hex(COL_BAR), 0)
            b.set_style_bg_opa(lv.OPA.COVER, 0)
            b.set_style_border_width(0, 0)
            b.set_style_radius(6, 0)
            b.set_style_pad_hor(10, 0)
            b.set_style_pad_ver(0, 0)
            b.remove_flag(lv.obj.FLAG.SCROLLABLE)
            l = lv.label(b)
            l.set_style_text_font(self.f_md, 0)
            l.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            l.set_text(label)
            l.align(lv.ALIGN.LEFT_MID, 0, 0)
            b.add_event_cb(lambda _e, t=tid: self._on_tab_click(t), lv.EVENT.CLICKED, None)
            self.tab_btns[tid] = b
            self.tab_lbls[tid] = l
            ny += 44

        # Subtle divider above Account button
        div = lv.obj(sb)
        div.set_size(116, 1)
        div.set_pos(8, 338)
        div.set_style_bg_color(lv.color_hex(COL_BORDER), 0)
        div.set_style_bg_opa(lv.OPA.COVER, 0)
        div.set_style_border_width(0, 0)
        div.remove_flag(lv.obj.FLAG.SCROLLABLE)

        # Bottom pinned Account / Login button
        self.btn_acct = lv.button(sb)
        self.btn_acct.set_size(116, 40)
        self.btn_acct.set_pos(8, 352)
        self.btn_acct.add_style(self.st_pill, 0)
        self.lbl_acct = lv.label(self.btn_acct)
        self.lbl_acct.set_style_text_font(self.f_sm, 0)
        self.lbl_acct.set_long_mode(lv.label.LONG_MODE.DOTS)
        self.lbl_acct.set_width(104)
        self.lbl_acct.set_style_text_align(lv.TEXT_ALIGN.CENTER, 0)
        self.lbl_acct.center()
        self.btn_acct.add_event_cb(lambda _e: self._open_login_view(), lv.EVENT.CLICKED, None)

        # 2. COMPACT TOP CONTEXT BAR (668x44 at x=132, y=0)
        hdr = lv.obj(v)
        hdr.set_size(668, 44)
        hdr.set_pos(132, 0)
        hdr.add_style(self.st_bar, 0)
        hdr.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_view_title = lv.label(hdr)
        self.lbl_view_title.set_style_text_font(self.f_lg, 0)
        self.lbl_view_title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_view_title.set_text("Home")
        self.lbl_view_title.align(lv.ALIGN.LEFT_MID, 12, 0)

        self.lbl_hdr_host = lv.label(hdr)
        self.lbl_hdr_host.set_style_text_font(self.f_sm, 0)
        self.lbl_hdr_host.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_hdr_host.set_text(self.cfg["instance"])
        self.lbl_hdr_host.align(lv.ALIGN.LEFT_MID, 240, 1)

        # Only 2 crisp utility buttons on right: [IMG:ON] and [Refresh]
        self.btn_img_tog = lv.button(hdr)
        self.btn_img_tog.set_size(84, 32)
        self.btn_img_tog.set_pos(514, 6)
        self.btn_img_tog.add_style(self.st_pill, 0)
        self.lbl_img_tog = lv.label(self.btn_img_tog)
        self.lbl_img_tog.set_style_text_font(self.f_sm, 0)
        self.lbl_img_tog.center()
        self.btn_img_tog.add_event_cb(lambda _e: self._toggle_images(), lv.EVENT.CLICKED, None)

        self.btn_refr = lv.button(hdr)
        self.btn_refr.set_size(52, 32)
        self.btn_refr.set_pos(604, 6)
        self.btn_refr.add_style(self.st_pill, 0)
        lr = lv.label(self.btn_refr)
        if hasattr(self.shell, "f_icon_sm") and self.shell.has_big_icons:
            lr.set_style_text_font(self.shell.f_icon_sm, 0)
            lr.set_text("\uf021")
        else:
            lr.set_style_text_font(self.f_sm, 0)
            lr.set_text("Refr")
        lr.center()
        self.btn_refr.add_event_cb(lambda _e: self._on_refresh_click(), lv.EVENT.CLICKED, None)

        # Status / Loading strip (622x22 at x=132, y=44)
        self.status_bar = lv.obj(v)
        self.status_bar.set_size(622, 22)
        self.status_bar.set_pos(132, 44)
        self.status_bar.set_style_bg_color(lv.color_hex(0x141C2B), 0)
        self.status_bar.set_style_bg_opa(lv.OPA.COVER, 0)
        self.status_bar.set_style_border_width(0, 0)
        self.status_bar.set_style_pad_hor(12, 0)
        self.status_bar.set_style_pad_ver(1, 0)
        self.status_bar.remove_flag(lv.obj.FLAG.SCROLLABLE)
        self.lbl_status = lv.label(self.status_bar)
        self.lbl_status.set_style_text_font(self.f_sm, 0)
        self.lbl_status.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_status.set_text(self.cfg["instance"])
        self.lbl_status.align(lv.ALIGN.LEFT_MID, 0, 0)

        # Dynamic Followed Hashtags Chip Bar (622x42 at x=132, y=66 — shown only in # Tags!)
        self.tag_bar = lv.obj(v)
        self.tag_bar.set_size(622, 42)
        self.tag_bar.set_pos(132, 66)
        self.tag_bar.set_style_bg_color(lv.color_hex(COL_BG), 0)
        self.tag_bar.set_style_bg_opa(lv.OPA.COVER, 0)
        self.tag_bar.set_style_border_width(1, 0)
        self.tag_bar.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        self.tag_bar.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        self.tag_bar.set_style_radius(0, 0)
        self.tag_bar.set_style_pad_hor(10, 0)
        self.tag_bar.set_style_pad_ver(4, 0)
        self.tag_bar.set_style_pad_column(8, 0)
        self.tag_bar.set_flex_flow(lv.FLEX_FLOW.ROW)
        self.tag_bar.set_scroll_dir(lv.DIR.HOR)
        self.tag_bar.set_scrollbar_mode(lv.SCROLLBAR_MODE.OFF)
        self.tag_bar.remove_flag(lv.obj.FLAG.SCROLL_ELASTIC)
        self.tag_bar.add_flag(lv.obj.FLAG.HIDDEN)

        # 3. SCROLLABLE FEED LIST (622x338 at x=132, y=66; shifts to y=108, h=296 in # Tags)
        self.feed_list = lv.obj(v)
        self.feed_list.set_size(622, 338)
        self.feed_list.set_pos(132, 66)
        self.feed_list.set_style_bg_color(lv.color_hex(COL_BG), 0)
        self.feed_list.set_style_bg_opa(lv.OPA.COVER, 0)
        self.feed_list.set_style_border_width(0, 0)
        self.feed_list.set_style_pad_left(10, 0)
        self.feed_list.set_style_pad_right(10, 0)
        self.feed_list.set_style_pad_ver(6, 0)
        self.feed_list.set_style_pad_row(8, 0)
        self.feed_list.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        self.feed_list.set_scroll_dir(lv.DIR.VER)
        self.feed_list.set_scrollbar_mode(lv.SCROLLBAR_MODE.OFF)
        self.feed_list.remove_flag(lv.obj.FLAG.SCROLL_ELASTIC)
        self.feed_list.remove_flag(lv.obj.FLAG.SCROLL_MOMENTUM)

        # 4. RIGHT-EDGE INSTANT PAGE RAIL (46x360 at x=754, y=44)
        rail = lv.obj(v)
        rail.set_size(46, 360)
        rail.set_pos(754, 44)
        rail.set_style_bg_color(lv.color_hex(COL_BAR), 0)
        rail.set_style_bg_opa(lv.OPA.COVER, 0)
        rail.set_style_border_width(1, 0)
        rail.set_style_border_side(lv.BORDER_SIDE.LEFT, 0)
        rail.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        rail.set_style_radius(0, 0)
        rail.set_style_pad_all(0, 0)
        rail.remove_flag(lv.obj.FLAG.SCROLLABLE)

        b_pgup = lv.button(rail)
        b_pgup.set_size(38, 136)
        b_pgup.set_pos(4, 8)
        b_pgup.add_style(self.st_pill, 0)
        lpu = lv.label(b_pgup)
        lpu.set_style_text_font(self.f_lg, 0)
        lpu.set_text("^")
        lpu.center()
        b_pgup.add_event_cb(lambda _e: self._page_feed(-1), lv.EVENT.CLICKED, None)

        self.lbl_rail_pos = lv.label(rail)
        self.lbl_rail_pos.set_style_text_font(self.f_sm, 0)
        self.lbl_rail_pos.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_rail_pos.set_text("-/-")
        self.lbl_rail_pos.align(lv.ALIGN.CENTER, 0, 0)

        b_pgdn = lv.button(rail)
        b_pgdn.set_size(38, 136)
        b_pgdn.set_pos(4, 216)
        b_pgdn.add_style(self.st_pill, 0)
        lpd = lv.label(b_pgdn)
        lpd.set_style_text_font(self.f_lg, 0)
        lpd.set_text("v")
        lpd.center()
        b_pgdn.add_event_cb(lambda _e: self._page_feed(1), lv.EVENT.CLICKED, None)

    # -------------------- BUILD THREAD DETAIL VIEW --------------------
    def _build_thread_view(self):
        v = lv.obj(self.root)
        v.set_size(800, 404)
        v.set_pos(0, 0)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        v.add_flag(lv.obj.FLAG.HIDDEN)
        self.v_thread = v

        # Sub-header (42px)
        hdr = lv.obj(v)
        hdr.set_size(800, 42)
        hdr.set_pos(0, 0)
        hdr.add_style(self.st_bar, 0)
        hdr.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        b_back = lv.button(hdr)
        b_back.set_size(90, 30)
        b_back.set_pos(10, 6)
        b_back.add_style(self.st_pill, 0)
        lb = lv.label(b_back)
        lb.set_style_text_font(self.f_sm, 0)
        lb.set_style_text_color(lv.color_hex(0x60A5FA), 0)
        lb.set_text("< Back")
        lb.center()
        b_back.add_event_cb(lambda _e: self._show_subview("timeline"), lv.EVENT.CLICKED, None)

        self.lbl_thread_title = lv.label(hdr)
        self.lbl_thread_title.set_style_text_font(self.f_md, 0)
        self.lbl_thread_title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_thread_title.set_text("Thread")
        self.lbl_thread_title.align(lv.ALIGN.LEFT_MID, 114, 0)

        self.lbl_thread_inst = lv.label(hdr)
        self.lbl_thread_inst.set_style_text_font(self.f_sm, 0)
        self.lbl_thread_inst.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_thread_inst.set_text(self.cfg["instance"])
        self.lbl_thread_inst.align(lv.ALIGN.RIGHT_MID, -14, 0)

        # Scrollable Thread Area (800x362)
        self.thread_list = lv.obj(v)
        self.thread_list.set_size(800, 362)
        self.thread_list.set_pos(0, 42)
        self.thread_list.set_style_bg_color(lv.color_hex(COL_BG), 0)
        self.thread_list.set_style_bg_opa(lv.OPA.COVER, 0)
        self.thread_list.set_style_border_width(0, 0)
        self.thread_list.set_style_pad_hor(14, 0)
        self.thread_list.set_style_pad_ver(10, 0)
        self.thread_list.set_style_pad_row(10, 0)
        self.thread_list.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        self.thread_list.set_scroll_dir(lv.DIR.VER)
        self.thread_list.set_scrollbar_mode(lv.SCROLLBAR_MODE.OFF)
        self.thread_list.remove_flag(lv.obj.FLAG.SCROLL_ELASTIC)
        self.thread_list.remove_flag(lv.obj.FLAG.SCROLL_MOMENTUM)

    # -------------------- BUILD LOGIN / QR SETUP VIEW --------------------
    def _build_login_view(self):
        v = lv.obj(self.root)
        v.set_size(800, 404)
        v.set_pos(0, 0)
        v.set_style_bg_color(lv.color_hex(COL_BG), 0)
        v.set_style_bg_opa(lv.OPA.COVER, 0)
        v.set_style_border_width(0, 0)
        v.set_style_pad_all(0, 0)
        v.remove_flag(lv.obj.FLAG.SCROLLABLE)
        v.add_flag(lv.obj.FLAG.HIDDEN)
        self.v_login = v

        # Left Panel: Server & Account (432x376)
        lp = lv.obj(v)
        lp.set_size(432, 376)
        lp.set_pos(16, 14)
        lp.add_style(self.st_card, 0)
        lp.set_style_pad_all(14, 0)
        lp.remove_flag(lv.obj.FLAG.SCROLLABLE)

        title = lv.label(lp)
        title.set_style_text_font(self.f_lg, 0)
        title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        title.set_text("Mastodon Account")
        title.set_pos(0, 0)

        self.btn_login_close = lv.button(lp)
        self.btn_login_close.set_size(74, 30)
        self.btn_login_close.set_pos(328, 0)
        self.btn_login_close.add_style(self.st_pill, 0)
        lc = lv.label(self.btn_login_close)
        lc.set_style_text_font(self.f_sm, 0)
        lc.set_text("Back")
        lc.center()
        self.btn_login_close.add_event_cb(lambda _e: self._show_subview("timeline"), lv.EVENT.CLICKED, None)

        lsrv = lv.label(lp)
        lsrv.set_style_text_font(self.f_sm, 0)
        lsrv.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        lsrv.set_text("Server Address (tap to edit):")
        lsrv.set_pos(0, 42)

        # Server input field button
        self.btn_inst_box = lv.button(lp)
        self.btn_inst_box.set_size(402, 42)
        self.btn_inst_box.set_pos(0, 66)
        self.btn_inst_box.set_style_bg_color(lv.color_hex(0x090D12), 0)
        self.btn_inst_box.set_style_bg_opa(lv.OPA.COVER, 0)
        self.btn_inst_box.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        self.btn_inst_box.set_style_border_width(2, 0)
        self.btn_inst_box.set_style_radius(6, 0)
        self.lbl_inst_val = lv.label(self.btn_inst_box)
        self.lbl_inst_val.set_style_text_font(self.f_md, 0)
        self.lbl_inst_val.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_inst_val.align(lv.ALIGN.LEFT_MID, 6, 0)
        self.btn_inst_box.add_event_cb(lambda _e: self._open_login_kb("instance"), lv.EVENT.CLICKED, None)

        # Quick preset pills
        self.preset_btns = {}
        px = 0
        for host in PRESET_INSTANCES:
            bw = 128 if host != "mastodon.social" else 134
            pb = lv.button(lp)
            pb.set_size(bw, 34)
            pb.set_pos(px, 118)
            pb.add_style(self.st_pill, 0)
            pl = lv.label(pb)
            pl.set_style_text_font(self.f_sm, 0)
            pl.set_text(host)
            pl.center()
            pb.add_event_cb(lambda _e, h=host: self._pick_preset(h), lv.EVENT.CLICKED, None)
            self.preset_btns[host] = pb
            px += bw + 6

        # Browse Public (No Login) button
        self.btn_pub_browse = lv.button(lp)
        self.btn_pub_browse.set_size(402, 42)
        self.btn_pub_browse.set_pos(0, 172)
        self.btn_pub_browse.add_style(self.st_btn_dark, 0)
        lpb = lv.label(self.btn_pub_browse)
        lpb.set_style_text_font(self.f_md, 0)
        lpb.set_text("Browse Public (No Login)")
        lpb.center()
        self.btn_pub_browse.add_event_cb(lambda _e: self._browse_public_now(), lv.EVENT.CLICKED, None)

        # Account status card at bottom of left panel
        acard = lv.obj(lp)
        acard.set_size(402, 110)
        acard.set_pos(0, 234)
        acard.set_style_bg_color(lv.color_hex(0x0E141E), 0)
        acard.set_style_bg_opa(lv.OPA.COVER, 0)
        acard.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        acard.set_style_border_width(1, 0)
        acard.set_style_radius(6, 0)
        acard.set_style_pad_all(10, 0)
        acard.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_login_msg = lv.label(acard)
        self.lbl_login_msg.set_style_text_font(self.f_sm, 0)
        self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_login_msg.set_width(378)
        self.lbl_login_msg.set_long_mode(lv.label.LONG_MODE.WRAP)
        self.lbl_login_msg.set_pos(0, 0)

        self.btn_signout = lv.button(acard)
        self.btn_signout.set_size(120, 36)
        self.btn_signout.align(lv.ALIGN.BOTTOM_LEFT, 0, 0)
        self.btn_signout.add_style(self.st_btn_dark, 0)
        self.btn_signout.set_style_border_color(lv.color_hex(COL_RED), 0)
        lso = lv.label(self.btn_signout)
        lso.set_style_text_font(self.f_sm, 0)
        lso.set_style_text_color(lv.color_hex(COL_RED), 0)
        lso.set_text("Sign Out")
        lso.center()
        self.btn_signout.add_event_cb(lambda _e: self._do_sign_out(), lv.EVENT.CLICKED, None)

        # Right Panel: Browser 1-Click Sign-In Instructions (324x376)
        rp = lv.obj(v)
        rp.set_size(324, 376)
        rp.set_pos(460, 14)
        rp.add_style(self.st_card, 0)
        rp.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        rp.set_style_border_width(2, 0)
        rp.set_style_pad_all(14, 0)
        rp.remove_flag(lv.obj.FLAG.SCROLLABLE)

        rt = lv.label(rp)
        rt.set_style_text_font(self.f_lg, 0)
        rt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        rt.set_text("Browser Sign-In")
        rt.align(lv.ALIGN.TOP_MID, 0, 0)

        # Highlighted URL box
        url_box = lv.obj(rp)
        url_box.set_size(294, 52)
        url_box.align(lv.ALIGN.TOP_MID, 0, 38)
        url_box.set_style_bg_color(lv.color_hex(0x090D12), 0)
        url_box.set_style_bg_opa(lv.OPA.COVER, 0)
        url_box.set_style_border_color(lv.color_hex(COL_GREEN_HI), 0)
        url_box.set_style_border_width(2, 0)
        url_box.set_style_radius(6, 0)
        url_box.set_style_pad_all(0, 0)
        url_box.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_cb_url = lv.label(url_box)
        self.lbl_cb_url.set_style_text_font(self.f_md, 0)
        self.lbl_cb_url.set_style_text_color(lv.color_hex(COL_GREEN_HI), 0)
        self.lbl_cb_url.set_text("http://192.168.2.15:8770")
        self.lbl_cb_url.center()

        # Minimal 3-step instructions (loads of breathing room, zero overlap)
        self.lbl_cb_steps = lv.label(rp)
        self.lbl_cb_steps.set_style_text_font(self.f_md, 0)
        self.lbl_cb_steps.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_cb_steps.set_width(292)
        self.lbl_cb_steps.set_long_mode(lv.label.LONG_MODE.WRAP)
        self.lbl_cb_steps.set_pos(4, 114)
        self.lbl_cb_steps.set_text(
            "1. Pick server\n\n"
            "2. Open URL in browser\n\n"
            "3. Click Authorize"
        )

        # Single-line live status at bottom right
        self.lbl_cb_stat = lv.label(rp)
        self.lbl_cb_stat.set_style_text_font(self.f_sm, 0)
        self.lbl_cb_stat.set_style_text_color(lv.color_hex(COL_AMBER_HI), 0)
        self.lbl_cb_stat.set_width(292)
        self.lbl_cb_stat.set_long_mode(lv.label.LONG_MODE.DOTS)
        self.lbl_cb_stat.set_style_text_align(lv.TEXT_ALIGN.CENTER, 0)
        self.lbl_cb_stat.align(lv.ALIGN.BOTTOM_MID, 0, -6)
        self.lbl_cb_stat.set_text("Preparing...")

    # -------------------- BUILD COMPOSE / REPLY MODAL --------------------
    def _build_compose_modal(self):
        m = lv.obj(self.root)
        m.set_size(800, 404)
        m.set_pos(0, 0)
        m.set_style_bg_color(lv.color_hex(COL_BG), 0)
        m.set_style_bg_opa(lv.OPA.COVER, 0)
        m.set_style_border_width(0, 0)
        m.set_style_pad_all(0, 0)
        m.remove_flag(lv.obj.FLAG.SCROLLABLE)
        m.add_flag(lv.obj.FLAG.HIDDEN)
        self.m_compose = m

        # Top compose header (44px)
        hdr = lv.obj(m)
        hdr.set_size(800, 44)
        hdr.set_pos(0, 0)
        hdr.add_style(self.st_bar, 0)
        hdr.set_style_border_side(lv.BORDER_SIDE.BOTTOM, 0)
        hdr.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_comp_title = lv.label(hdr)
        self.lbl_comp_title.set_style_text_font(self.f_md, 0)
        self.lbl_comp_title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_comp_title.set_text("New Toot")
        self.lbl_comp_title.align(lv.ALIGN.LEFT_MID, 14, 0)

        self.lbl_comp_cnt = lv.label(hdr)
        self.lbl_comp_cnt.set_style_text_font(self.f_sm, 0)
        self.lbl_comp_cnt.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_comp_cnt.set_text("0 / 500")
        self.lbl_comp_cnt.set_pos(400, 12)

        self.btn_comp_vis = lv.button(hdr)
        self.btn_comp_vis.set_size(100, 30)
        self.btn_comp_vis.set_pos(494, 7)
        self.btn_comp_vis.add_style(self.st_pill, 0)
        self.lbl_comp_vis = lv.label(self.btn_comp_vis)
        self.lbl_comp_vis.set_style_text_font(self.f_sm, 0)
        self.lbl_comp_vis.set_text("Public")
        self.lbl_comp_vis.center()
        self.btn_comp_vis.add_event_cb(lambda _e: self._cycle_compose_vis(), lv.EVENT.CLICKED, None)

        b_can = lv.button(hdr)
        b_can.set_size(88, 30)
        b_can.set_pos(602, 7)
        b_can.add_style(self.st_pill, 0)
        lca = lv.label(b_can)
        lca.set_style_text_font(self.f_sm, 0)
        lca.set_text("Cancel")
        lca.center()
        b_can.add_event_cb(lambda _e: self._close_compose(), lv.EVENT.CLICKED, None)

        b_send = lv.button(hdr)
        b_send.set_size(94, 30)
        b_send.set_pos(696, 7)
        b_send.add_style(self.st_btn_masto, 0)
        lsd = lv.label(b_send)
        lsd.set_style_text_font(self.f_sm, 0)
        lsd.set_text("Post")
        lsd.center()
        b_send.add_event_cb(lambda _e: self._submit_compose(), lv.EVENT.CLICKED, None)

        # Text input preview box (780x116)
        box = lv.obj(m)
        box.set_size(780, 116)
        box.set_pos(10, 50)
        box.set_style_bg_color(lv.color_hex(COL_CARD), 0)
        box.set_style_bg_opa(lv.OPA.COVER, 0)
        box.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        box.set_style_border_width(2, 0)
        box.set_style_radius(6, 0)
        box.set_style_pad_all(10, 0)
        box.set_scroll_dir(lv.DIR.VER)

        self.lbl_comp_txt = lv.label(box)
        self.lbl_comp_txt.set_style_text_font(self.f_md, 0)
        self.lbl_comp_txt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_comp_txt.set_width(754)
        self.lbl_comp_txt.set_long_mode(lv.label.LONG_MODE.WRAP)
        self.lbl_comp_txt.set_text("_")

        self.comp_kb = hw.OnScreenKeyboard(m, 800, 232, self._on_compose_key, enter_label="return")
        self.comp_kb.bm.set_pos(0, 172)

    # -------------------- BUILD LOGIN FIELD KEYBOARD MODAL --------------------
    def _build_login_kb_modal(self):
        m = lv.obj(self.root)
        m.set_size(800, 404)
        m.set_pos(0, 0)
        m.set_style_bg_color(lv.color_hex(COL_BG), 0)
        m.set_style_bg_opa(lv.OPA.COVER, 0)
        m.set_style_border_width(0, 0)
        m.set_style_pad_all(0, 0)
        m.remove_flag(lv.obj.FLAG.SCROLLABLE)
        m.add_flag(lv.obj.FLAG.HIDDEN)
        self.m_lkb = m

        self.lbl_lkb_title = lv.label(m)
        self.lbl_lkb_title.set_style_text_font(self.f_md, 0)
        self.lbl_lkb_title.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_lkb_title.set_pos(16, 14)

        b_can = lv.button(m)
        b_can.set_size(94, 34)
        b_can.set_pos(690, 10)
        b_can.add_style(self.st_pill, 0)
        lc = lv.label(b_can)
        lc.set_style_text_font(self.f_sm, 0)
        lc.set_text("Cancel")
        lc.center()
        b_can.add_event_cb(lambda _e: self._close_login_kb(), lv.EVENT.CLICKED, None)

        box = lv.obj(m)
        box.set_size(768, 74)
        box.set_pos(16, 56)
        box.set_style_bg_color(lv.color_hex(COL_CARD), 0)
        box.set_style_bg_opa(lv.OPA.COVER, 0)
        box.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        box.set_style_border_width(2, 0)
        box.set_style_radius(6, 0)
        box.set_style_pad_all(10, 0)
        box.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.lbl_lkb_val = lv.label(box)
        self.lbl_lkb_val.set_style_text_font(self.f_lg, 0)
        self.lbl_lkb_val.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        self.lbl_lkb_val.set_width(740)
        self.lbl_lkb_val.set_long_mode(lv.label.LONG_MODE.WRAP)
        self.lbl_lkb_val.set_text("_")

        self.lkb = hw.OnScreenKeyboard(m, 800, 232, self._on_login_kb_key, enter_label="DONE")
        self.lkb.bm.set_pos(0, 172)

    # -------------------- BUILD FULLSCREEN IMAGE ZOOM MODAL --------------------
    def _build_zoom_modal(self):
        m = lv.obj(self.root)
        m.set_size(800, 404)
        m.set_pos(0, 0)
        m.set_style_bg_color(lv.color_hex(0x05080D), 0)
        m.set_style_bg_opa(lv.OPA.COVER, 0)
        m.set_style_border_width(0, 0)
        m.set_style_pad_all(0, 0)
        m.remove_flag(lv.obj.FLAG.SCROLLABLE)
        m.add_flag(lv.obj.FLAG.HIDDEN)
        self.m_zoom = m

        # Center image widget
        self.zoom_img = lv.image(m)
        self.zoom_img.align(lv.ALIGN.CENTER, 0, -14)
        self.zoom_img.add_flag(lv.obj.FLAG.HIDDEN)

        self.lbl_zoom_stat = lv.label(m)
        self.lbl_zoom_stat.set_style_text_font(self.f_md, 0)
        self.lbl_zoom_stat.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_zoom_stat.set_text("Loading photo...")
        self.lbl_zoom_stat.align(lv.ALIGN.CENTER, 0, -14)

        # Bottom caption & controls bar (42px)
        bar = lv.obj(m)
        bar.set_size(800, 42)
        bar.set_pos(0, 362)
        bar.set_style_bg_color(lv.color_hex(COL_BAR), 0)
        bar.set_style_bg_opa(lv.OPA.COVER, 0)
        bar.set_style_border_width(1, 0)
        bar.set_style_border_side(lv.BORDER_SIDE.TOP, 0)
        bar.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        bar.set_style_radius(0, 0)
        bar.set_style_pad_all(0, 0)
        bar.remove_flag(lv.obj.FLAG.SCROLLABLE)

        self.btn_z_prev = lv.button(bar)
        self.btn_z_prev.set_size(74, 30)
        self.btn_z_prev.set_pos(10, 6)
        self.btn_z_prev.add_style(self.st_pill, 0)
        lzp = lv.label(self.btn_z_prev)
        lzp.set_style_text_font(self.f_sm, 0)
        lzp.set_text("< Prev")
        lzp.center()
        self.btn_z_prev.add_event_cb(lambda _e: self._zoom_step(-1), lv.EVENT.CLICKED, None)

        self.btn_z_next = lv.button(bar)
        self.btn_z_next.set_size(74, 30)
        self.btn_z_next.set_pos(90, 6)
        self.btn_z_next.add_style(self.st_pill, 0)
        lzn = lv.label(self.btn_z_next)
        lzn.set_style_text_font(self.f_sm, 0)
        lzn.set_text("Next >")
        lzn.center()
        self.btn_z_next.add_event_cb(lambda _e: self._zoom_step(1), lv.EVENT.CLICKED, None)

        self.lbl_zoom_cap = lv.label(bar)
        self.lbl_zoom_cap.set_style_text_font(self.f_sm, 0)
        self.lbl_zoom_cap.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        self.lbl_zoom_cap.set_width(510)
        self.lbl_zoom_cap.set_long_mode(lv.label.LONG_MODE.DOTS)
        self.lbl_zoom_cap.align(lv.ALIGN.LEFT_MID, 176, 0)

        b_close = lv.button(bar)
        b_close.set_size(94, 30)
        b_close.set_pos(696, 6)
        b_close.add_style(self.st_btn_masto, 0)
        lzc = lv.label(b_close)
        lzc.set_style_text_font(self.f_sm, 0)
        lzc.set_text("Close")
        lzc.center()
        b_close.add_event_cb(lambda _e: self.close_zoom(), lv.EVENT.CLICKED, None)

    # -------------------- SUBVIEW SWITCHING & HELPERS --------------------
    def _show_subview(self, name, refresh_footer=True):
        if self.subview == "login" and name != "login":
            self.cb_srv.stop()
        elif name == "login":
            self.cb_srv.start()
        self.subview = name
        for k, obj in (("timeline", self.v_timeline), ("thread", self.v_thread), ("login", self.v_login)):
            if k == name:
                obj.remove_flag(lv.obj.FLAG.HIDDEN)
            else:
                obj.add_flag(lv.obj.FLAG.HIDDEN)
        if refresh_footer:
            self.shell._update_footer_hints()
            lv.refr_now(self.shell.disp)

    def _set_status(self, txt, col=COL_MUTED):
        self.lbl_status.set_style_text_color(lv.color_hex(col), 0)
        self.lbl_status.set_text(txt)

    def _update_busy_banner(self):
        sp = SPIN_CHARS[self.spin_i]
        if self.job_kind == "timeline":
            self._set_status("[%s] Loading %s on %s..." % (sp, self.feed, self.cfg["instance"]), COL_AMBER_HI)
        elif self.job_kind == "followed_tags":
            self._set_status("[%s] Loading followed hashtags..." % sp, COL_AMBER_HI)
        elif self.job_kind == "profile_load":
            self._set_status("[%s] Loading profile..." % sp, COL_AMBER_HI)
        elif self.job_kind == "context":
            self.lbl_thread_title.set_text("Thread [%s]" % sp)
        elif self.job_kind == "post":
            self._set_status("[%s] Publishing toot..." % sp, COL_AMBER_HI)
        elif self.job_kind in ("register", "oauth_token", "verify"):
            self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_AMBER_HI), 0)
            self.lbl_login_msg.set_text("[%s] Talking to %s..." % (sp, self.login_instance_draft))

    def _update_tab_styles(self):
        titles = {
            "home": "Home",
            "local": "Local",
            "public": "Public",
            "tags": "# Followed Tags",
            "notifs": "Notifications",
            "profile": "My Profile",
        }
        self.lbl_view_title.set_text(titles.get(self.feed, "Mastodon"))
        self.lbl_hdr_host.set_text(self.cfg["instance"])
        for tid, b in self.tab_btns.items():
            lbl = self.tab_lbls[tid]
            if tid == self.feed:
                b.set_style_bg_color(lv.color_hex(COL_MASTO), 0)
                lbl.set_style_text_color(lv.color_hex(0xFFFFFF), 0)
            else:
                b.set_style_bg_color(lv.color_hex(COL_BAR), 0)
                lbl.set_style_text_color(lv.color_hex(COL_MUTED), 0)

        # Toggle hashtag chip bar height dynamically
        if self.feed == "tags":
            self.tag_bar.remove_flag(lv.obj.FLAG.HIDDEN)
            self.feed_list.set_pos(132, 108)
            self.feed_list.set_size(622, 296)
        else:
            self.tag_bar.add_flag(lv.obj.FLAG.HIDDEN)
            self.feed_list.set_pos(132, 66)
            self.feed_list.set_size(622, 338)

    def _update_img_toggle_style(self):
        on = bool(self.cfg.get("images_enabled", True))
        if on:
            self.btn_img_tog.set_style_bg_color(lv.color_hex(0x143322), 0)
            self.btn_img_tog.set_style_border_color(lv.color_hex(COL_GREEN_HI), 0)
            self.lbl_img_tog.set_style_text_color(lv.color_hex(COL_GREEN_HI), 0)
            self.lbl_img_tog.set_text("IMG:ON")
        else:
            self.btn_img_tog.set_style_bg_color(lv.color_hex(COL_BTN), 0)
            self.btn_img_tog.set_style_border_color(lv.color_hex(COL_BORDER), 0)
            self.lbl_img_tog.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            self.lbl_img_tog.set_text("IMG:OFF")

    def _update_account_btn(self):
        acct = self.cfg.get("acct", "")
        if self.cfg.get("access_token") and acct:
            short = "@" + acct.split("@")[0]
            self.lbl_acct.set_text(short[:10])
            self.btn_acct.set_style_border_color(lv.color_hex(COL_GREEN_HI), 0)
        else:
            self.lbl_acct.set_text("Login")
            self.btn_acct.set_style_border_color(lv.color_hex(COL_BORDER), 0)

    def _toggle_images(self):
        self.cfg["images_enabled"] = not bool(self.cfg.get("images_enabled", True))
        api.save_config(self.cfg)
        self._update_img_toggle_style()
        if self.subview == "timeline":
            self._render_timeline()
        elif self.subview == "thread" and self.thread_post:
            self._render_thread()

    def _set_font_idx(self, idx):
        idx = max(0, min(2, idx))
        if idx == self.font_idx:
            return
        self.font_idx = idx
        self.cfg["font_idx"] = idx
        api.save_config(self.cfg)
        if self.subview == "timeline":
            self._render_timeline()
        elif self.subview == "thread" and self.thread_post:
            self._render_thread()

    def _cycle_tab(self, delta):
        i = self.tab_order.index(self.feed) if self.feed in self.tab_order else 1
        nxt = self.tab_order[(i + delta) % len(self.tab_order)]
        self._on_tab_click(nxt)

    def _on_tab_click(self, tid):
        if tid in ("home", "notifs", "tags", "profile") and not self.cfg.get("access_token"):
            self._set_status("Sign in to view %s (or browse Local / Public)" % tid.upper(), COL_AMBER_HI)
            self._open_login_view()
            return
        self.feed = tid
        self._update_tab_styles()
        self.posts = []
        self.sel_idx = 0
        if tid == "tags":
            self._render_tag_bar()
            self._render_timeline()
            if not self.followed_tags:
                self._fetch_followed_tags()
            elif self.active_tag:
                self.refresh_timeline()
            return
        if tid == "profile":
            self._render_timeline()
            if self.profile_info is None:
                self._fetch_own_profile()
            else:
                self.refresh_timeline()
            return
        ckey = "%s:%s" % (self.cfg["instance"], self.feed)
        cached = api.load_cached_timeline(ckey)
        if cached:
            self.posts = cached
        self._render_timeline()
        self.refresh_timeline()

    def _on_refresh_click(self):
        if self.feed == "tags" and not self.followed_tags:
            self._fetch_followed_tags()
        elif self.feed == "profile" and self.profile_info is None:
            self._fetch_own_profile()
        else:
            self.refresh_timeline()

    def _fetch_followed_tags(self):
        if self.active_job is not None:
            self.active_job = None
            self.job_kind = ""
        self.active_job = api.start_followed_tags(self.cfg["instance"], self.cfg.get("access_token", ""))
        self.job_kind = "followed_tags"
        self.job_extra = None
        self.last_spin_ms = 0
        self._update_busy_banner()

    def _fetch_own_profile(self):
        if self.active_job is not None:
            self.active_job = None
            self.job_kind = ""
        self.active_job = api.start_verify_credentials(self.cfg["instance"], self.cfg.get("access_token", ""))
        self.job_kind = "profile_load"
        self.job_extra = None
        self.last_spin_ms = 0
        self._update_busy_banner()

    def _render_tag_bar(self):
        self.tag_bar.clean()
        if not self.followed_tags:
            l = lv.label(self.tag_bar)
            l.set_style_text_font(self.f_sm, 0)
            l.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            l.set_text("Loading followed hashtags..." if self.job_kind == "followed_tags" else "No followed hashtags on this account.")
            return
        for tag in self.followed_tags:
            b = lv.button(self.tag_bar)
            b.set_size(lv.SIZE_CONTENT, 32)
            b.add_style(self.st_pill_act if tag == self.active_tag else self.st_pill, 0)
            b.set_style_pad_hor(12, 0)
            l = lv.label(b)
            l.set_style_text_font(self.f_sm, 0)
            l.set_text("#" + tag)
            b.add_event_cb(lambda _e, t=tag: self._select_tag(t), lv.EVENT.CLICKED, None)

    def _select_tag(self, tag):
        self.active_tag = tag
        self._render_tag_bar()
        self.posts = []
        self.sel_idx = 0
        self._render_timeline()
        self.refresh_timeline()

    def _select_profile_filter(self, flt):
        if flt == self.profile_filter:
            return
        self.profile_filter = flt
        self.posts = []
        self.sel_idx = 0
        self._render_timeline()
        self.refresh_timeline()

    # -------------------- TIMELINE FETCH & RENDER --------------------
    def refresh_timeline(self, append_max_id=""):
        if self.active_job is not None:
            if not append_max_id:
                self.active_job = None
                self.job_kind = ""
            else:
                return
        tok = self.cfg.get("access_token", "")
        inst = self.cfg["instance"]
        if self.feed == "tags":
            if not self.active_tag:
                self._fetch_followed_tags()
                return
            self.active_job = api.start_tag_timeline(inst, self.active_tag, token=tok, max_id=append_max_id, limit=10)
            self.job_kind = "timeline"
            self.job_extra = {"append": bool(append_max_id), "feed": "tags:" + self.active_tag}
        elif self.feed == "profile":
            aid = (self.profile_info or {}).get("id") or self.cfg.get("account_id", "")
            if self.profile_filter == "bookmarks":
                self.active_job = api.start_bookmarks(inst, tok, max_id=append_max_id, limit=10)
            elif aid:
                self.active_job = api.start_account_statuses(
                    inst, aid, tok, only_media=(self.profile_filter == "media"), max_id=append_max_id, limit=10
                )
            else:
                self._fetch_own_profile()
                return
            self.job_kind = "timeline"
            self.job_extra = {"append": bool(append_max_id), "feed": "profile:" + self.profile_filter}
        else:
            self.active_job = api.start_timeline(inst, self.feed, token=tok, max_id=append_max_id, limit=10)
            self.job_kind = "timeline"
            self.job_extra = {"append": bool(append_max_id), "feed": self.feed}
        self.last_spin_ms = 0
        self._update_busy_banner()

    def _clear_active_images(self):
        self._img_slots = []
        self._img_refs = []
        self.img_cache.clear_pending()

    def _attach_avatar(self, parent, url, size, initials):
        box = lv.obj(parent)
        box.set_size(size, size)
        box.set_style_bg_color(lv.color_hex(0x222C3E), 0)
        box.set_style_bg_opa(lv.OPA.COVER, 0)
        box.set_style_radius(0, 0)
        box.set_style_border_width(0, 0)
        box.set_style_pad_all(0, 0)
        box.remove_flag(lv.obj.FLAG.SCROLLABLE)
        box.remove_flag(lv.obj.FLAG.CLICKABLE)

        ph = lv.label(box)
        ph.set_style_text_font(self.f_sm, 0)
        ph.set_style_text_color(lv.color_hex(COL_MASTO_HI), 0)
        ph.set_text((initials or "?")[:2].upper())
        ph.center()

        if self.cfg.get("images_enabled", True) and url:
            img = lv.image(box)
            img.center()
            img.add_flag(lv.obj.FLAG.HIDDEN)
            path = self.img_cache.request(url, size, size, "cover")
            self._img_slots.append({
                "path": path,
                "img": img,
                "ph": ph,
                "box": box,
                "is_avatar": True,
            })
        return box

    def _attach_photo_thumb(self, parent, media_list, idx, max_w, max_h, badge_txt=""):
        m = media_list[idx]
        box = lv.button(parent)
        box.set_size(max_w, max_h)
        box.set_style_bg_color(lv.color_hex(0x0E141E), 0)
        box.set_style_bg_opa(lv.OPA.COVER, 0)
        box.set_style_radius(0, 0)
        box.set_style_border_color(lv.color_hex(COL_BORDER), 0)
        box.set_style_border_width(1, 0)
        box.set_style_pad_all(0, 0)
        box.remove_flag(lv.obj.FLAG.SCROLLABLE)
        box.add_event_cb(lambda _e, ml=media_list, i=idx: self.open_zoom(ml, i), lv.EVENT.CLICKED, None)

        ph = lv.label(box)
        ph.set_style_text_font(self.f_sm, 0)
        ph.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        ph.set_text("Loading photo...")
        ph.center()

        img = lv.image(box)
        img.center()
        img.add_flag(lv.obj.FLAG.HIDDEN)

        if badge_txt:
            bg = lv.obj(box)
            bg.set_size(lv.SIZE_CONTENT, lv.SIZE_CONTENT)
            bg.set_style_bg_color(lv.color_hex(0x090D12), 0)
            bg.set_style_bg_opa(lv.OPA.COVER, 0)
            bg.set_style_radius(0, 0)
            bg.set_style_border_color(lv.color_hex(COL_BORDER), 0)
            bg.set_style_border_width(1, 0)
            bg.set_style_pad_hor(6, 0)
            bg.set_style_pad_ver(2, 0)
            bg.align(lv.ALIGN.BOTTOM_RIGHT, -4, -4)
            bg.remove_flag(lv.obj.FLAG.SCROLLABLE)
            bg.remove_flag(lv.obj.FLAG.CLICKABLE)
            bl = lv.label(bg)
            bl.set_style_text_font(self.f_sm, 0)
            bl.set_style_text_color(lv.color_hex(0xFFFFFF), 0)
            bl.set_text(badge_txt)

        path = self.img_cache.request(m["preview"], max_w, max_h, "fit")
        self._img_slots.append({
            "path": path,
            "img": img,
            "ph": ph,
            "box": box,
            "is_avatar": False,
        })
        return box

    def _poll_image_slots(self):
        # Never inject images mid-scroll (prevents layout jank on 252 MHz ARM9)
        if self.feed_list.is_scrolling() or self.thread_list.is_scrolling():
            return
        # First check fullscreen zoom image if waiting
        if self.zoom_open and self.zoom_pending_path:
            if self.img_cache.is_ready(self.zoom_pending_path):
                res = api.load_rgb565_dsc(lv, self.zoom_pending_path)
                self.zoom_pending_path = ""
                if res is not None:
                    _w, _h, px, dsc = res
                    self.zoom_img_ref = (px, dsc)
                    self.zoom_img.set_src(dsc)
                    self.zoom_img.remove_flag(lv.obj.FLAG.HIDDEN)
                    self.lbl_zoom_stat.add_flag(lv.obj.FLAG.HIDDEN)
                else:
                    self.lbl_zoom_stat.set_text("Unsupported image format")
            elif self.img_cache.has_error(self.zoom_pending_path):
                self.zoom_pending_path = ""
                self.lbl_zoom_stat.set_text("Could not load photo (unsupported or offline)")

        if not self._img_slots:
            return
        # Load at most 3 ready images per tick so UI stays ultra-smooth
        loaded = 0
        rem = []
        for slot in self._img_slots:
            p = slot["path"]
            if loaded < 3 and p and self.img_cache.is_ready(p):
                res = api.load_rgb565_dsc(lv, p)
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
            elif p and self.img_cache.has_error(p):
                try:
                    if not slot.get("is_avatar"):
                        slot["ph"].set_text("Preview unavailable")
                except Exception:
                    pass
                continue
            rem.append(slot)
        self._img_slots = rem

    def _render_profile_header_card(self):
        pr = self.profile_info
        pcard = lv.obj(self.feed_list)
        pcard.set_size(602, lv.SIZE_CONTENT)
        pcard.add_style(self.st_card, 0)
        pcard.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        pcard.set_style_border_width(2, 0)
        pcard.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        pcard.set_style_pad_row(8, 0)
        pcard.remove_flag(lv.obj.FLAG.SCROLLABLE)

        if not pr:
            l = lv.label(pcard)
            l.set_style_text_font(self.f_md, 0)
            l.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            l.set_text("Loading profile for @%s..." % self.cfg.get("acct", ""))
            return

        top = lv.obj(pcard)
        top.set_size(580, 56)
        top.set_style_bg_opa(lv.OPA.TRANSP, 0)
        top.set_style_border_width(0, 0)
        top.set_style_pad_all(0, 0)
        top.remove_flag(lv.obj.FLAG.SCROLLABLE)

        av = self._attach_avatar(top, pr.get("avatar", ""), 52, pr.get("name", "?"))
        av.set_pos(0, 2)

        ln = lv.label(top)
        ln.set_style_text_font(self.f_lg, 0)
        ln.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        ln.set_width(516)
        ln.set_long_mode(lv.label.LONG_MODE.DOTS)
        ln.set_text(pr.get("name", ""))
        ln.set_pos(62, 0)

        la = lv.label(top)
        la.set_style_text_font(self.f_sm, 0)
        la.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        la.set_width(516)
        la.set_long_mode(lv.label.LONG_MODE.DOTS)
        la.set_text("%s@%s" % (pr.get("acct", ""), self.cfg["instance"]))
        la.set_pos(62, 28)

        if pr.get("bio"):
            lb = lv.label(pcard)
            lb.set_style_text_font(self.f_sm, 0)
            lb.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            lb.set_width(580)
            lb.set_long_mode(lv.label.LONG_MODE.WRAP)
            lb.set_text(pr["bio"])

        ls = lv.label(pcard)
        ls.set_style_text_font(self.f_sm, 0)
        ls.set_style_text_color(lv.color_hex(COL_MASTO_HI), 0)
        ls.set_text("%d Posts    %d Following    %d Followers" % (
            pr.get("posts", 0), pr.get("following", 0), pr.get("followers", 0)
        ))

        # Filter pills: Posts | With Media | Bookmarks
        frow = lv.obj(pcard)
        frow.set_size(580, 34)
        frow.set_style_bg_opa(lv.OPA.TRANSP, 0)
        frow.set_style_border_width(0, 0)
        frow.set_style_pad_all(0, 0)
        frow.set_style_pad_column(8, 0)
        frow.set_flex_flow(lv.FLEX_FLOW.ROW)
        frow.remove_flag(lv.obj.FLAG.SCROLLABLE)

        for fid, flbl in (("posts", "Posts"), ("media", "With Media"), ("bookmarks", "Bookmarks")):
            fb = lv.button(frow)
            fb.set_size(lv.SIZE_CONTENT, 32)
            fb.add_style(self.st_pill_act if self.profile_filter == fid else self.st_pill, 0)
            fb.set_style_pad_hor(12, 0)
            fl = lv.label(fb)
            fl.set_style_text_font(self.f_sm, 0)
            fl.set_text(flbl)
            fb.add_event_cb(lambda _e, f=fid: self._select_profile_filter(f), lv.EVENT.CLICKED, None)

    def _render_timeline(self):
        self._clear_active_images()
        self.feed_list.clean()
        self.card_objs = []
        gc.collect()

        if self.feed == "profile":
            self._render_profile_header_card()

        if not self.posts:
            empty = lv.label(self.feed_list)
            empty.set_style_text_font(self.f_md, 0)
            empty.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            if self.feed == "tags" and not self.followed_tags:
                empty.set_text("Follow hashtags on Mastodon to see them here.")
            elif self.active_job is not None:
                empty.set_text("Loading posts...")
            else:
                empty.set_text("No posts here yet.")
            self.lbl_rail_pos.set_text("-/-")
            self.img_cache.tick()
            return

        body_f = self.body_fonts[self.font_idx]
        img_on = bool(self.cfg.get("images_enabled", True))

        for idx, p in enumerate(self.posts):
            card = lv.obj(self.feed_list)
            card.set_size(602, lv.SIZE_CONTENT)
            card.add_style(self.st_card, 0)
            card.set_flex_flow(lv.FLEX_FLOW.COLUMN)
            card.set_style_pad_row(6, 0)
            card.remove_flag(lv.obj.FLAG.SCROLLABLE)
            card.add_event_cb(lambda _e, i=idx: self._on_card_click(i), lv.EVENT.CLICKED, None)
            self.card_objs.append(card)

            # Boost / Notification label
            if p.get("notif"):
                nl = lv.label(card)
                nl.set_style_text_font(self.f_sm, 0)
                nl.set_style_text_color(lv.color_hex(COL_MASTO_HI), 0)
                nl.set_text("* " + p["notif"])
            elif p.get("reblogged_by"):
                rl = lv.label(card)
                rl.set_style_text_font(self.f_sm, 0)
                rl.set_style_text_color(lv.color_hex(COL_GREEN_HI), 0)
                rl.set_text("Boosted by " + p["reblogged_by"])

            # Author header row (36x36 avatar + name + handle + time)
            hrow = lv.obj(card)
            hrow.set_size(580, 40)
            hrow.set_style_bg_opa(lv.OPA.TRANSP, 0)
            hrow.set_style_border_width(0, 0)
            hrow.set_style_pad_all(0, 0)
            hrow.remove_flag(lv.obj.FLAG.SCROLLABLE)
            hrow.add_flag(lv.obj.FLAG.EVENT_BUBBLE)

            av = self._attach_avatar(hrow, p.get("avatar", ""), 36, p.get("name", "?"))
            av.set_pos(0, 1)

            ln = lv.label(hrow)
            ln.set_style_text_font(self.f_md, 0)
            ln.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            ln.set_width(470)
            ln.set_long_mode(lv.label.LONG_MODE.CLIP)
            ln.set_text(p.get("name", ""))
            ln.set_pos(44, 0)

            la = lv.label(hrow)
            la.set_style_text_font(self.f_sm, 0)
            la.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            la.set_width(470)
            la.set_long_mode(lv.label.LONG_MODE.CLIP)
            la.set_text(p.get("acct", ""))
            la.set_pos(44, 21)

            lt = lv.label(hrow)
            lt.set_style_text_font(self.f_sm, 0)
            lt.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            lt.set_text(p.get("time", ""))
            lt.align(lv.ALIGN.TOP_RIGHT, 0, 2)

            # CW Spoiler banner
            cw = p.get("cw", "")
            pid = p.get("id", "")
            cw_hidden = bool(cw) and (pid not in self.revealed_cw)
            if cw:
                cwb = lv.button(card)
                cwb.set_size(580, lv.SIZE_CONTENT)
                cwb.set_style_bg_color(lv.color_hex(0x2B2112), 0)
                cwb.set_style_bg_opa(lv.OPA.COVER, 0)
                cwb.set_style_border_color(lv.color_hex(COL_AMBER), 0)
                cwb.set_style_border_width(1, 0)
                cwb.set_style_radius(0, 0)
                cwb.set_style_pad_hor(8, 0)
                cwb.set_style_pad_ver(5, 0)
                cwl = lv.label(cwb)
                cwl.set_style_text_font(self.f_sm, 0)
                cwl.set_style_text_color(lv.color_hex(COL_AMBER_HI), 0)
                cwl.set_width(560)
                cwl.set_long_mode(lv.label.LONG_MODE.WRAP)
                cwl.set_text("CW: %s  [%s]" % (cw, "Show" if cw_hidden else "Hide"))
                cwb.add_event_cb(lambda _e, s=pid: self._toggle_cw(s), lv.EVENT.CLICKED, None)

            # Post text + inline media (unless hidden by CW)
            if not cw_hidden:
                txt = p.get("text", "")
                if txt:
                    bt = lv.label(card)
                    bt.set_style_text_font(body_f, 0)
                    bt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
                    bt.set_width(580)
                    bt.set_long_mode(lv.label.LONG_MODE.WRAP)
                    bt.set_text(txt[:260] + ("..." if len(txt) > 260 else ""))

                media = p.get("media") or []
                if media:
                    if img_on:
                        mrow = lv.obj(card)
                        mrow.set_size(580, lv.SIZE_CONTENT)
                        mrow.set_style_bg_opa(lv.OPA.TRANSP, 0)
                        mrow.set_style_border_width(0, 0)
                        mrow.set_style_pad_all(0, 0)
                        mrow.set_style_pad_column(8, 0)
                        mrow.set_flex_flow(lv.FLEX_FLOW.ROW)
                        mrow.remove_flag(lv.obj.FLAG.SCROLLABLE)
                        if len(media) == 1:
                            self._attach_photo_thumb(mrow, media, 0, 290, 140, "Tap to zoom")
                        else:
                            self._attach_photo_thumb(mrow, media, 0, 260, 126, "1/%d · Zoom" % len(media))
                            self._attach_photo_thumb(mrow, media, 1, 260, 126, "2/%d" % len(media))
                    else:
                        mb = lv.button(card)
                        mb.set_size(lv.SIZE_CONTENT, 30)
                        mb.add_style(self.st_pill, 0)
                        mb.set_style_border_color(lv.color_hex(COL_MASTO), 0)
                        ml = lv.label(mb)
                        ml.set_style_text_font(self.f_sm, 0)
                        ml.set_style_text_color(lv.color_hex(COL_MASTO_HI), 0)
                        ml.set_text("[IMG x%d · Tap to view]" % len(media))
                        mb.add_event_cb(lambda _e, mlst=media: self.open_zoom(mlst, 0), lv.EVENT.CLICKED, None)

            # Single lightweight footer counts label
            l_st = lv.label(card)
            l_st.set_style_text_font(self.f_sm, 0)
            l_st.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            l_st.set_text("Rep %d   Boost %d%s   Fav %d%s   [Thread >]" % (
                p.get("replies", 0),
                p.get("reblogs", 0), "*" if p.get("reblogged") else "",
                p.get("favs", 0), "*" if p.get("favourited") else "",
            ))

        # Load Older Posts pagination button
        last_id = self.posts[-1].get("id", "")
        if last_id and not last_id.startswith("notif_") and self.feed != "trends":
            b_more = lv.button(self.feed_list)
            b_more.set_size(602, 42)
            b_more.add_style(self.st_btn_dark, 0)
            b_more.set_style_border_color(lv.color_hex(COL_MASTO), 0)
            lm = lv.label(b_more)
            lm.set_style_text_font(self.f_md, 0)
            lm.set_text("Load Older Posts")
            lm.center()
            b_more.add_event_cb(lambda _e, mid=last_id: self.refresh_timeline(append_max_id=mid), lv.EVENT.CLICKED, None)

        self._prev_sel = -1
        self._select_card(min(self.sel_idx, max(0, len(self.posts) - 1)), scroll=False)
        self.img_cache.tick()

    def _page_feed(self, delta):
        if not self.card_objs:
            return
        self._select_card(self.sel_idx + delta, scroll=True)

    def _toggle_cw(self, pid):
        if pid in self.revealed_cw:
            self.revealed_cw.discard(pid)
        else:
            self.revealed_cw.add(pid)
        self._render_timeline()

    def _select_card(self, idx, scroll=True):
        if not self.card_objs:
            self.sel_idx = 0
            self.lbl_rail_pos.set_text("-/-")
            return
        idx = max(0, min(len(self.card_objs) - 1, idx))
        prev = getattr(self, "_prev_sel", -1)
        if 0 <= prev < len(self.card_objs) and prev != idx:
            pc = self.card_objs[prev]
            pc.set_style_border_color(lv.color_hex(COL_BORDER), 0)
            pc.set_style_border_width(1, 0)
            pc.set_style_bg_color(lv.color_hex(COL_CARD), 0)
        self.sel_idx = idx
        self._prev_sel = idx
        cc = self.card_objs[idx]
        cc.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        cc.set_style_border_width(2, 0)
        cc.set_style_bg_color(lv.color_hex(COL_CARD_FOC), 0)
        self.lbl_rail_pos.set_text("%d/%d" % (idx + 1, len(self.card_objs)))
        if scroll:
            cc.scroll_to_view(False)

    def _on_card_click(self, idx):
        self._select_card(idx, scroll=False)
        if 0 <= idx < len(self.posts):
            self.open_thread(self.posts[idx])

    # -------------------- THREAD DETAIL VIEW --------------------
    def open_thread(self, post):
        self.thread_post = post
        self.thread_ancestors = []
        self.thread_replies = []
        self.lbl_thread_inst.set_text(self.cfg["instance"])
        self.lbl_thread_title.set_text("Thread")
        self._show_subview("thread")
        self._render_thread()

        pid = post.get("id", "")
        if pid and not pid.startswith("notif_") and self.active_job is None:
            self.active_job = api.start_context(self.cfg["instance"], pid, token=self.cfg.get("access_token", ""))
            self.job_kind = "context"
            self.job_extra = pid
            self.last_spin_ms = 0
            self._update_busy_banner()

    def _render_thread(self):
        p = self.thread_post
        if not p:
            return
        self._clear_active_images()
        self.thread_list.clean()
        gc.collect()

        body_f = self.body_fonts[self.font_idx]
        img_on = bool(self.cfg.get("images_enabled", True))
        media = p.get("media") or []

        # Optional ancestor cards above main post
        for anc in self.thread_ancestors[-3:]:
            self._add_reply_card(anc, accent=COL_BORDER)

        # Main Highlighted Post Card (split layout when image present, matching mockup!)
        card = lv.obj(self.thread_list)
        card.set_size(770, lv.SIZE_CONTENT)
        card.add_style(self.st_card, 0)
        card.set_style_border_color(lv.color_hex(COL_MASTO), 0)
        card.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        card.set_style_pad_row(10, 0)
        card.remove_flag(lv.obj.FLAG.SCROLLABLE)

        has_split_img = img_on and bool(media)
        if has_split_img:
            top = lv.obj(card)
            top.set_size(744, lv.SIZE_CONTENT)
            top.set_style_bg_opa(lv.OPA.TRANSP, 0)
            top.set_style_border_width(0, 0)
            top.set_style_pad_all(0, 0)
            top.set_style_pad_column(12, 0)
            top.set_flex_flow(lv.FLEX_FLOW.ROW)
            top.remove_flag(lv.obj.FLAG.SCROLLABLE)

            left = lv.obj(top)
            left.set_size(426, lv.SIZE_CONTENT)
            left.set_style_bg_opa(lv.OPA.TRANSP, 0)
            left.set_style_border_width(0, 0)
            left.set_style_pad_all(0, 0)
            left.set_style_pad_row(8, 0)
            left.set_flex_flow(lv.FLEX_FLOW.COLUMN)
            left.remove_flag(lv.obj.FLAG.SCROLLABLE)

            self._build_thread_author_row(left, p, 426)
            bt = lv.label(left)
            bt.set_style_text_font(body_f, 0)
            bt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            bt.set_width(424)
            bt.set_long_mode(lv.label.LONG_MODE.WRAP)
            bt.set_text(p.get("text", "") or "(Image post)")

            badge = "Fullscreen" if len(media) == 1 else ("1/%d · Fullscreen" % len(media))
            self._attach_photo_thumb(top, media, 0, 304, 168, badge)
        else:
            self._build_thread_author_row(card, p, 744)
            bt = lv.label(card)
            bt.set_style_text_font(body_f, 0)
            bt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
            bt.set_width(744)
            bt.set_long_mode(lv.label.LONG_MODE.WRAP)
            bt.set_text(p.get("text", ""))
            if media:
                mb = lv.button(card)
                mb.set_size(lv.SIZE_CONTENT, 32)
                mb.add_style(self.st_pill, 0)
                mb.set_style_border_color(lv.color_hex(COL_MASTO), 0)
                ml = lv.label(mb)
                ml.set_style_text_font(self.f_sm, 0)
                ml.set_text("[View %d Photo(s) Fullscreen]" % len(media))
                mb.add_event_cb(lambda _e, mlst=media: self.open_zoom(mlst, 0), lv.EVENT.CLICKED, None)

        # 4 Touch-Friendly Action Buttons Row
        arow = lv.obj(card)
        arow.set_size(744, 42)
        arow.set_style_bg_opa(lv.OPA.TRANSP, 0)
        arow.set_style_border_width(0, 0)
        arow.set_style_pad_all(0, 0)
        arow.set_style_pad_column(10, 0)
        arow.set_flex_flow(lv.FLEX_FLOW.ROW)
        arow.remove_flag(lv.obj.FLAG.SCROLLABLE)

        b_rep = lv.button(arow)
        b_rep.set_size(178, 40)
        b_rep.add_style(self.st_btn_blue, 0)
        l1 = lv.label(b_rep)
        l1.set_style_text_font(self.f_sm, 0)
        l1.set_text("Reply (%d)" % p.get("replies", 0))
        l1.center()
        b_rep.add_event_cb(lambda _e: self._on_compose_btn(reply_to=p), lv.EVENT.CLICKED, None)

        b_rb = lv.button(arow)
        b_rb.set_size(178, 40)
        b_rb.add_style(self.st_btn_green if p.get("reblogged") else self.st_btn_dark, 0)
        if not p.get("reblogged"):
            b_rb.set_style_border_color(lv.color_hex(COL_GREEN), 0)
        l2 = lv.label(b_rb)
        l2.set_style_text_font(self.f_sm, 0)
        l2.set_text("%s (%d)" % ("Boosted" if p.get("reblogged") else "Boost", p.get("reblogs", 0)))
        l2.center()
        b_rb.add_event_cb(lambda _e: self._toggle_post_action("reblog"), lv.EVENT.CLICKED, None)

        b_fv = lv.button(arow)
        b_fv.set_size(178, 40)
        b_fv.add_style(self.st_btn_amber if p.get("favourited") else self.st_btn_dark, 0)
        if not p.get("favourited"):
            b_fv.set_style_border_color(lv.color_hex(COL_AMBER), 0)
        l3 = lv.label(b_fv)
        l3.set_style_text_font(self.f_sm, 0)
        l3.set_text("%s (%d)" % ("Fav'd" if p.get("favourited") else "Fav", p.get("favs", 0)))
        l3.center()
        b_fv.add_event_cb(lambda _e: self._toggle_post_action("favourite"), lv.EVENT.CLICKED, None)

        b_lnk = lv.button(arow)
        b_lnk.set_size(178, 40)
        b_lnk.add_style(self.st_btn_dark, 0)
        l4 = lv.label(b_lnk)
        l4.set_style_text_font(self.f_sm, 0)
        l4.set_text("Open Link")
        l4.center()
        b_lnk.add_event_cb(lambda _e: self._open_post_in_netsurf(p), lv.EVENT.CLICKED, None)

        # Replies Section
        for rep in self.thread_replies:
            self._add_reply_card(rep, accent=COL_MASTO)

        self.img_cache.tick()

    def _build_thread_author_row(self, parent, p, width):
        hrow = lv.obj(parent)
        hrow.set_size(width, 42)
        hrow.set_style_bg_opa(lv.OPA.TRANSP, 0)
        hrow.set_style_border_width(0, 0)
        hrow.set_style_pad_all(0, 0)
        hrow.remove_flag(lv.obj.FLAG.SCROLLABLE)

        av = self._attach_avatar(hrow, p.get("avatar", ""), 40, p.get("name", "?"))
        av.set_pos(0, 1)

        ln = lv.label(hrow)
        ln.set_style_text_font(self.f_md, 0)
        ln.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        ln.set_width(width - 52)
        ln.set_long_mode(lv.label.LONG_MODE.DOTS)
        ln.set_text(p.get("name", ""))
        ln.set_pos(50, 0)

        la = lv.label(hrow)
        la.set_style_text_font(self.f_sm, 0)
        la.set_style_text_color(lv.color_hex(COL_MUTED), 0)
        la.set_width(width - 52)
        la.set_long_mode(lv.label.LONG_MODE.DOTS)
        la.set_text("%s · %s" % (p.get("acct", ""), p.get("time", "")))
        la.set_pos(50, 22)

    def _add_reply_card(self, rep, accent=COL_MASTO):
        rc = lv.obj(self.thread_list)
        rc.set_size(770, lv.SIZE_CONTENT)
        rc.add_style(self.st_card, 0)
        rc.set_style_border_width(1, 0)
        rc.set_style_pad_left(14, 0)
        rc.set_flex_flow(lv.FLEX_FLOW.COLUMN)
        rc.set_style_pad_row(4, 0)
        rc.remove_flag(lv.obj.FLAG.SCROLLABLE)
        rc.add_event_cb(lambda _e, r=rep: self.open_thread(r), lv.EVENT.CLICKED, None)

        # Left accent indicator via border? Use thin bar inside or left border side
        rc.set_style_border_color(lv.color_hex(accent), 0)
        rc.set_style_border_width(3, 0)
        rc.set_style_border_side(lv.BORDER_SIDE.LEFT, 0)

        hr = lv.obj(rc)
        hr.set_size(736, 34)
        hr.set_style_bg_opa(lv.OPA.TRANSP, 0)
        hr.set_style_border_width(0, 0)
        hr.set_style_pad_all(0, 0)
        hr.remove_flag(lv.obj.FLAG.SCROLLABLE)
        hr.add_flag(lv.obj.FLAG.EVENT_BUBBLE)

        av = self._attach_avatar(hr, rep.get("avatar", ""), 32, rep.get("name", "?"))
        av.set_pos(0, 1)

        lh = lv.label(hr)
        lh.set_style_text_font(self.f_sm, 0)
        lh.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        lh.set_width(688)
        lh.set_long_mode(lv.label.LONG_MODE.DOTS)
        lh.set_text("%s  %s · %s" % (rep.get("name", ""), rep.get("acct", ""), rep.get("time", "")))
        lh.set_pos(42, 7)

        bt = lv.label(rc)
        bt.set_style_text_font(self.body_fonts[self.font_idx], 0)
        bt.set_style_text_color(lv.color_hex(COL_TEXT), 0)
        bt.set_width(736)
        bt.set_long_mode(lv.label.LONG_MODE.WRAP)
        bt.set_text(rep.get("text", ""))

    def _toggle_post_action(self, kind):
        if not self.cfg.get("access_token"):
            self._open_login_view()
            return
        p = self.thread_post
        if not p or self.active_job is not None:
            return
        if kind == "reblog":
            act = "unreblog" if p.get("reblogged") else "reblog"
        else:
            act = "unfavourite" if p.get("favourited") else "favourite"
        self.active_job = api.start_action(self.cfg["instance"], p["id"], act, self.cfg["access_token"])
        self.job_kind = "action"
        self.job_extra = (kind, act)

    def _open_post_in_netsurf(self, post):
        url = post.get("ext_url") or post.get("url") or ("https://" + self.cfg["instance"])
        self.shell._launch_netsurf(url)

    # -------------------- FULLSCREEN IMAGE ZOOM VIEWER --------------------
    def open_zoom(self, media_list, idx=0):
        if not media_list:
            return
        self.zoom_media = media_list
        self.zoom_idx = max(0, min(len(media_list) - 1, idx))
        self.zoom_open = True
        self.m_zoom.remove_flag(lv.obj.FLAG.HIDDEN)
        self.m_zoom.move_to_index(-1)
        self._load_zoom_current()
        self.shell._update_footer_hints()

    def _load_zoom_current(self):
        m = self.zoom_media[self.zoom_idx]
        self.zoom_img_ref = None
        self.zoom_img.add_flag(lv.obj.FLAG.HIDDEN)
        self.lbl_zoom_stat.set_text("Loading photo %d/%d..." % (self.zoom_idx + 1, len(self.zoom_media)))
        self.lbl_zoom_stat.remove_flag(lv.obj.FLAG.HIDDEN)

        cap = m.get("desc") or ("Photo %d of %d" % (self.zoom_idx + 1, len(self.zoom_media)))
        self.lbl_zoom_cap.set_text(cap)

        multi = len(self.zoom_media) > 1
        if multi:
            self.btn_z_prev.remove_flag(lv.obj.FLAG.HIDDEN)
            self.btn_z_next.remove_flag(lv.obj.FLAG.HIDDEN)
        else:
            self.btn_z_prev.add_flag(lv.obj.FLAG.HIDDEN)
            self.btn_z_next.add_flag(lv.obj.FLAG.HIDDEN)

        # Fetch crisp 760x348 RGB565 (use full image URL for image type, preview for video/gifv)
        url = m["full"] if m.get("type") == "image" else m["preview"]
        self.zoom_pending_path = self.img_cache.request(url, 760, 348, "fit", priority=True)
        self.img_cache.tick()
        if self.img_cache.is_ready(self.zoom_pending_path):
            self._poll_image_slots()

    def _zoom_step(self, delta):
        if len(self.zoom_media) <= 1:
            return
        self.zoom_idx = (self.zoom_idx + delta) % len(self.zoom_media)
        self._load_zoom_current()

    def close_zoom(self):
        if not self.zoom_open:
            return
        self.zoom_open = False
        self.zoom_pending_path = ""
        self.zoom_img.add_flag(lv.obj.FLAG.HIDDEN)
        self.zoom_img_ref = None
        self.m_zoom.add_flag(lv.obj.FLAG.HIDDEN)
        gc.collect()
        self.shell._update_footer_hints()

    # -------------------- LOGIN / QR OAUTH2 VIEW --------------------
    def _detect_callback_ip(self):
        self.shell._read_bg_status()
        wip = self.shell.wifi_status_cache.get("ip", "-")
        if wip and wip != "-" and "." in wip:
            return wip, True
        uip = self.shell.usb_ip_cache or "-"
        if uip and uip != "-" and "." in uip:
            return uip, False
        return "192.168.2.15", False

    def _open_login_view(self):
        self.login_instance_draft = self.cfg.get("instance", api.DEFAULT_INSTANCE)
        self.login_code_draft = ""
        self.cb_ip, self.cb_is_wifi = self._detect_callback_ip()
        srv_ok = self.cb_srv.start()
        self._refresh_login_ui()
        self._show_subview("login")
        if not srv_ok:
            self.lbl_cb_stat.set_style_text_color(lv.color_hex(COL_RED), 0)
            self.lbl_cb_stat.set_text("HTTP err: %s" % (self.cb_srv.last_error[:24] or "bind failed"))
        # Auto-generate real OAuth2 QR + 1-click callback URL immediately!
        self._start_qr_login(force=True)

    def _refresh_login_ui(self):
        self.lbl_inst_val.set_text(self.login_instance_draft)
        for host, pb in self.preset_btns.items():
            if host == self.login_instance_draft:
                pb.set_style_bg_color(lv.color_hex(COL_MASTO), 0)
                pb.set_style_border_color(lv.color_hex(COL_MASTO_HI), 0)
            else:
                pb.set_style_bg_color(lv.color_hex(COL_BTN), 0)
                pb.set_style_border_color(lv.color_hex(COL_BORDER), 0)

        ip_show = self.cb_ip or "192.168.2.15"
        self.lbl_cb_url.set_text("http://%s:8770" % ip_show)

        if self.cfg.get("access_token") and self.cfg.get("acct"):
            self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_GREEN_HI), 0)
            self.lbl_login_msg.set_text("@%s (%s)" % (self.cfg["acct"], self.cfg["instance"]))
            self.btn_signout.remove_flag(lv.obj.FLAG.HIDDEN)
        else:
            self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_MUTED), 0)
            self.lbl_login_msg.set_text("Not signed in")
            self.btn_signout.add_flag(lv.obj.FLAG.HIDDEN)

    def _pick_preset(self, host):
        self.login_instance_draft = host
        self._refresh_login_ui()
        self._start_qr_login(force=True)

    def _open_login_kb(self, field):
        self.login_kb_field = field
        self.login_kb_open = True
        if field == "instance":
            self.lbl_lkb_title.set_text("Mastodon Server Domain (e.g. fosstodon.org):")
            self._lkb_buf = self.login_instance_draft
        else:
            self.lbl_lkb_title.set_text("Enter OAuth Authorization Code (or Access Token):")
            self._lkb_buf = self.login_code_draft
        self.lbl_lkb_val.set_text(self._lkb_buf + "_")
        self.m_lkb.remove_flag(lv.obj.FLAG.HIDDEN)
        self.m_lkb.move_to_index(-1)
        self.shell._update_footer_hints()

    def _on_login_kb_key(self, ch):
        if ch == "\x08":
            self._lkb_buf = self._lkb_buf[:-1]
        elif ch == "\x15":
            self._lkb_buf = ""
        elif ch == "\r":
            is_inst = (self.login_kb_field == "instance")
            if is_inst:
                self.login_instance_draft = api.clean_instance(self._lkb_buf)
            else:
                self.login_code_draft = self._lkb_buf.strip()
            self._close_login_kb()
            self._refresh_login_ui()
            if is_inst:
                self._start_qr_login(force=True)
            return
        elif len(self._lkb_buf) < 96:
            self._lkb_buf += ch
        self.lbl_lkb_val.set_text(self._lkb_buf + "_")

    def _close_login_kb(self):
        self.login_kb_open = False
        self.m_lkb.add_flag(lv.obj.FLAG.HIDDEN)
        self.shell._update_footer_hints()

    def _browse_public_now(self):
        self.cfg["instance"] = api.clean_instance(self.login_instance_draft)
        api.save_config(self.cfg)
        self.feed = "local"
        self.posts = []
        self._update_tab_styles()
        self._show_subview("timeline")
        self.refresh_timeline()

    def _set_qr_loading(self, msg):
        self.lbl_cb_stat.set_style_text_color(lv.color_hex(COL_AMBER_HI), 0)
        self.lbl_cb_stat.set_text(msg)

    def _start_qr_login(self, force=False):
        if self.active_job is not None:
            if force and self.job_kind not in ("oauth_token", "verify"):
                self.active_job = None
                self.job_kind = ""
            else:
                return
        inst = api.clean_instance(self.login_instance_draft)
        self.login_instance_draft = inst
        self.cb_ip, self.cb_is_wifi = self._detect_callback_ip()
        self.lbl_cb_url.set_text("http://%s:8770" % self.cb_ip)
        cb_uri = "http://%s:8770/cb" % self.cb_ip if self.cb_ip else ""
        if (self.cfg.get("instance") == inst and self.cfg.get("client_id")
                and self.cfg.get("client_secret") and self.cfg.get("redirect_uri") == cb_uri):
            self._display_oauth_qr(inst, self.cfg["client_id"], cb_uri)
            return
        self._set_qr_loading("Registering app on %s..." % inst)
        self.cb_srv.set_auth_target(inst, "")
        self.active_job = api.start_register_app(inst, cb_uri=cb_uri)
        self.job_kind = "register"
        self.job_extra = (inst, cb_uri)
        self.last_spin_ms = 0
        self._update_busy_banner()

    def _display_oauth_qr(self, inst, client_id, cb_uri=""):
        cb_auth_url = api.build_oauth_url(inst, client_id, cb_uri) if cb_uri else ""
        oob_auth_url = api.build_oauth_url(inst, client_id, "urn:ietf:wg:oauth:2.0:oob")
        self.cb_srv.set_auth_target(inst, cb_auth_url or oob_auth_url)
        if self.cb_srv.sock is None and not self.cb_srv.start():
            self.lbl_cb_stat.set_style_text_color(lv.color_hex(COL_RED), 0)
            self.lbl_cb_stat.set_text("HTTP err: %s" % (self.cb_srv.last_error[:24] or "bind failed"))
        else:
            self.lbl_cb_stat.set_style_text_color(lv.color_hex(COL_GREEN_HI), 0)
            self.lbl_cb_stat.set_text("Ready: %s" % inst)

    def _on_callback_code(self, mode, code):
        inst = api.clean_instance(self.login_instance_draft)
        self.login_code_draft = code
        self._refresh_login_ui()
        if self.active_job is not None:
            self.active_job = None
            self.job_kind = ""
        self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_AMBER_HI), 0)
        self.lbl_login_msg.set_text("Code received! Signing into %s..." % inst)
        cb_uri = self.cfg.get("redirect_uri", "")
        redir = cb_uri if (mode == "cb" and cb_uri) else "urn:ietf:wg:oauth:2.0:oob"
        if self.cfg.get("client_id") and self.cfg.get("client_secret") and self.cfg.get("instance") == inst:
            self.active_job = api.start_exchange_code(
                inst, self.cfg["client_id"], self.cfg["client_secret"], code, redirect_uri=redir
            )
            self.job_kind = "oauth_token"
            self.job_extra = (inst, code, mode)
        else:
            self.active_job = api.start_verify_credentials(inst, code)
            self.job_kind = "verify"
            self.job_extra = (inst, code)
        self.last_spin_ms = 0
        self._update_busy_banner()

    def _do_sign_out(self):
        self.cfg["access_token"] = ""
        self.cfg["account_id"] = ""
        self.cfg["acct"] = ""
        self.cfg["display_name"] = ""
        api.save_config(self.cfg)
        self.followed_tags = []
        self.active_tag = ""
        self.profile_info = None
        self.feed = "local"
        self._update_account_btn()
        self._update_tab_styles()
        self._refresh_login_ui()

    # -------------------- COMPOSE / REPLY MODAL --------------------
    def _on_compose_btn(self, reply_to=None):
        if not self.cfg.get("access_token"):
            self._set_status("Sign in via Browser Sign-In to post or reply!", COL_AMBER_HI)
            self._open_login_view()
            return
        self._open_compose(reply_to=reply_to)

    def _open_compose(self, reply_to=None):
        self.compose_open = True
        self.compose_vis_idx = 0
        self.lbl_comp_vis.set_text("Public")
        if reply_to:
            self.compose_reply_id = reply_to.get("id", "")
            acct = reply_to.get("acct", "")
            self.compose_reply_acct = acct
            self.compose_text = (acct + " ") if acct else ""
            self.lbl_comp_title.set_text("Reply to %s" % acct[:24])
        else:
            self.compose_reply_id = ""
            self.compose_reply_acct = ""
            self.compose_text = ""
            self.lbl_comp_title.set_text("New Toot (%s)" % self.cfg["instance"])
        self._refresh_compose_txt()
        self.m_compose.remove_flag(lv.obj.FLAG.HIDDEN)
        self.m_compose.move_to_index(-1)
        self.shell._update_footer_hints()

    def _cycle_compose_vis(self):
        self.compose_vis_idx = (self.compose_vis_idx + 1) % len(self.compose_vis_opts)
        names = ("Public", "Unlisted", "Followers")
        self.lbl_comp_vis.set_text(names[self.compose_vis_idx])

    def _refresh_compose_txt(self):
        self.lbl_comp_txt.set_text(self.compose_text + "_")
        n = len(self.compose_text)
        self.lbl_comp_cnt.set_text("%d / 500" % n)
        self.lbl_comp_cnt.set_style_text_color(lv.color_hex(COL_RED if n > 480 else COL_MUTED), 0)

    def _on_compose_key(self, ch):
        if ch == "\x08":
            self.compose_text = self.compose_text[:-1]
        elif ch == "\x15":
            self.compose_text = ""
        elif ch == "\r":
            if len(self.compose_text) < 500:
                self.compose_text += "\n"
        elif len(self.compose_text) < 500:
            self.compose_text += ch
        self._refresh_compose_txt()

    def _close_compose(self):
        self.compose_open = False
        self.m_compose.add_flag(lv.obj.FLAG.HIDDEN)
        self.shell._update_footer_hints()

    def _submit_compose(self):
        txt = self.compose_text.strip()
        if not txt or self.active_job is not None:
            return
        vis = self.compose_vis_opts[self.compose_vis_idx]
        self._close_compose()
        self.active_job = api.start_post_status(
            self.cfg["instance"], txt, self.cfg["access_token"],
            reply_to_id=self.compose_reply_id, visibility=vis
        )
        self.job_kind = "post"
        self.job_extra = None
        self.last_spin_ms = 0
        self._update_busy_banner()

    # -------------------- ASYNC JOB COMPLETION HANDLER --------------------
    def _on_job_done(self, job, kind, extra):
        if kind == "timeline":
            if job.ok and isinstance(job.data, list):
                if extra["feed"] == "notifs":
                    items = api.normalize_notifications(job.data)
                else:
                    items = []
                    for raw in job.data:
                        it = api.normalize_status(raw)
                        if it:
                            items.append(it)
                job.data = None
                gc.collect()
                if extra["append"]:
                    seen = set(p["id"] for p in self.posts)
                    for it in items:
                        if it["id"] not in seen:
                            self.posts.append(it)
                else:
                    self.posts = items
                    self.sel_idx = 0
                    if self.feed in ("home", "local", "public", "notifs"):
                        api.save_cached_timeline("%s:%s" % (self.cfg["instance"], self.feed), self.posts)
                lbl_feed = ("#" + self.active_tag) if self.feed == "tags" else (
                    self.profile_filter.upper() if self.feed == "profile" else self.feed.upper()
                )
                self._set_status("%s · %s (%d posts)" % (self.cfg["instance"], lbl_feed, len(self.posts)), COL_MUTED)
                self._render_timeline()
            else:
                # Auto-fallback to /api/v1/trends/statuses if server requires auth for public feed
                if job.http_code in (401, 403) and not self.cfg.get("access_token") and extra["feed"] in ("local", "public"):
                    self._set_status("%s requires login for %s — loading Trending..." % (self.cfg["instance"], extra["feed"]), COL_AMBER_HI)
                    self.active_job = api.start_timeline(self.cfg["instance"], "trends", limit=10)
                    self.job_kind = "timeline"
                    self.job_extra = {"append": False, "feed": "trends"}
                    return
                self._set_status("Error: %s" % (job.error or "Failed"), COL_RED)

        elif kind == "context":
            if job.ok and isinstance(job.data, dict):
                self.thread_ancestors = [api.normalize_status(x) for x in (job.data.get("ancestors") or []) if x]
                self.thread_ancestors = [x for x in self.thread_ancestors if x]
                self.thread_replies = [api.normalize_status(x) for x in (job.data.get("descendants") or [])[:20] if x]
                self.thread_replies = [x for x in self.thread_replies if x]
                job.data = None
                gc.collect()
                self.lbl_thread_title.set_text("Thread (%d replies)" % len(self.thread_replies))
                if self.subview == "thread":
                    self._render_thread()
            else:
                self.lbl_thread_title.set_text("Thread (offline)")

        elif kind == "action":
            if job.ok and isinstance(job.data, dict) and self.thread_post:
                updated = api.normalize_status(job.data)
                if updated:
                    self.thread_post["reblogged"] = updated["reblogged"]
                    self.thread_post["favourited"] = updated["favourited"]
                    self.thread_post["reblogs"] = updated["reblogs"]
                    self.thread_post["favs"] = updated["favs"]
                    if self.subview == "thread":
                        self._render_thread()
            else:
                self._set_status("Action failed: %s" % (job.error or ""), COL_RED)

        elif kind == "post":
            if job.ok:
                self._set_status("Toot published!", COL_GREEN_HI)
                if self.subview == "thread" and self.thread_post:
                    self.open_thread(self.thread_post)
                else:
                    self.refresh_timeline()
            else:
                self._set_status("Post failed: %s" % (job.error or ""), COL_RED)

        elif kind == "register":
            inst, cb_uri = extra
            if job.ok and isinstance(job.data, dict) and job.data.get("client_id"):
                self.cfg["instance"] = inst
                self.cfg["client_id"] = job.data["client_id"]
                self.cfg["client_secret"] = job.data.get("client_secret", "")
                self.cfg["redirect_uri"] = cb_uri
                api.save_config(self.cfg)
                self._display_oauth_qr(inst, self.cfg["client_id"], cb_uri)
            else:
                self._set_qr_loading("Could not register on %s. Tap server to retry." % inst)
                self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_RED), 0)
                self.lbl_login_msg.set_text("Register failed: %s" % (job.error or ""))

        elif kind == "oauth_token":
            inst, orig_code, mode = extra
            if job.ok and isinstance(job.data, dict) and job.data.get("access_token"):
                tok = job.data["access_token"]
                self.active_job = api.start_verify_credentials(inst, tok)
                self.job_kind = "verify"
                self.job_extra = (inst, tok)
                self._update_busy_banner()
            elif mode == "paste":
                # Fallback: maybe user pasted a Personal Access Token directly!
                self.active_job = api.start_verify_credentials(inst, orig_code)
                self.job_kind = "verify"
                self.job_extra = (inst, orig_code)
                self._update_busy_banner()
            else:
                self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_RED), 0)
                self.lbl_login_msg.set_text("Auth failed: %s" % (job.error or "Invalid code"))

        elif kind == "followed_tags":
            if job.ok and isinstance(job.data, list):
                self.followed_tags = [str(t.get("name", "")) for t in job.data if isinstance(t, dict) and t.get("name")]
                job.data = None
                gc.collect()
                if self.followed_tags and self.active_tag not in self.followed_tags:
                    self.active_tag = self.followed_tags[0]
                self._render_tag_bar()
                if self.active_tag:
                    self._set_status("%d followed tags · #%s" % (len(self.followed_tags), self.active_tag), COL_MUTED)
                    self.refresh_timeline()
                else:
                    self._set_status("No followed hashtags on %s" % self.cfg["instance"], COL_MUTED)
                    self._render_timeline()
            else:
                self._set_status("Tags error: %s" % (job.error or "Failed"), COL_RED)

        elif kind == "profile_load":
            if job.ok and isinstance(job.data, dict) and job.data.get("id"):
                self.profile_info = api.normalize_profile(job.data)
                self.cfg["account_id"] = self.profile_info["id"]
                api.save_config(self.cfg)
                job.data = None
                gc.collect()
                self._render_timeline()
                self.refresh_timeline()
            else:
                self._set_status("Profile error: %s" % (job.error or "Failed"), COL_RED)

        elif kind == "verify":
            inst, tok = extra
            if job.ok and isinstance(job.data, dict) and job.data.get("acct"):
                self.cfg["instance"] = inst
                self.cfg["access_token"] = tok
                self.cfg["account_id"] = str(job.data.get("id", ""))
                self.cfg["acct"] = job.data.get("acct", "")
                self.cfg["display_name"] = job.data.get("display_name", "")
                self.profile_info = api.normalize_profile(job.data)
                api.save_config(self.cfg)
                self.followed_tags = []
                self.active_tag = ""
                self.login_code_draft = ""
                self.feed = "home"
                self._update_account_btn()
                self._update_tab_styles()
                self._refresh_login_ui()
                self._show_subview("timeline")
                self.posts = []
                self.refresh_timeline()
            else:
                self.lbl_login_msg.set_style_text_color(lv.color_hex(COL_RED), 0)
                self.lbl_login_msg.set_text("Verify failed: %s" % (job.error or ""))
