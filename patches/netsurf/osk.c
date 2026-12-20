/*
 * Nokia 770 iPhone US English 4-Row On-Screen Keyboard for NetSurf Framebuffer
 * Pixel-matched to n770OS LVGL 9 OnScreenKeyboard:
 *   - Exact 4-row iPhone US layout (abc / ABC / CAPS / 123 / #+=)
 *   - Identical flat dark palette (#141922 tray, #2A3342 keys, #1B2230 modifiers)
 *   - 6px rounded corners with flat 1px border (no 3D bevels)
 *   - Crisp 22px monospace keycap font (18px on modifiers)
 */

#include <stdbool.h>
#include <limits.h>
#include <time.h>

#include <libnsfb.h>
#include <libnsfb_plot.h>
#include <libnsfb_event.h>
#include <libnsfb_cursor.h>

#include "utils/log.h"
#include "netsurf/browser_window.h"
#include "netsurf/plotters.h"

#include "framebuffer/gui.h"
#include "framebuffer/fbtk.h"
#include "framebuffer/framebuffer.h"
#include "framebuffer/font.h"
#include "framebuffer/image_data.h"

#include "widget.h"

#define OSK_ACT_KEY   0
#define OSK_ACT_SHIFT 1
#define OSK_ACT_SYM1  2
#define OSK_ACT_SYM2  3
#define OSK_ACT_ABC   4

#define OSK_LAYER_ABC  0
#define OSK_LAYER_SYM1 1
#define OSK_LAYER_SYM2 2

#define OSK_PX_TO_PT(x) (((x) * 72) / FBTK_DPI)

struct kbd_button_s {
	int x;
	int y;
	int w;
	int h;
	const char *t;
	const char *t_up;
	enum nsfb_key_code_e keycode;
	bool force_shift;
	bool is_mod;
	int action;
};

/* Exact n770OS LVGL 9 keyboard colors */
#define COL_KB_BG      N770_RGB(0x14, 0x19, 0x22)
#define COL_KB_TOP     N770_RGB(0x2B, 0x3A, 0x4E)
#define COL_KEY        N770_RGB(0x2A, 0x33, 0x42)
#define COL_KEY_BDR    N770_RGB(0x3F, 0x4D, 0x63)
#define COL_MOD        N770_RGB(0x1B, 0x22, 0x30)
#define COL_MOD_BDR    N770_RGB(0x36, 0x44, 0x5A)
#define COL_BLUE       N770_RGB(0x25, 0x63, 0xEB)
#define COL_BLUE_BDR   N770_RGB(0x60, 0xA5, 0xFA)
#define COL_TXT        N770_RGB(0xFF, 0xFF, 0xFF)
#define COL_MOD_TXT    N770_RGB(0xCB, 0xD5, 0xE1)

/* 800x228, 4 rows of 49px-tall keys (y = 8, 63, 118, 173), 5px col gap, 6px row gap */
static struct kbd_button_s kbd_abc[] = {
	/* Row 0 (y=8): q..p (10 wide keys, w=74, step=79) */
	{   7,   8,  74, 49, "q", "Q", NSFB_KEY_q, false, false, OSK_ACT_KEY },
	{  86,   8,  74, 49, "w", "W", NSFB_KEY_w, false, false, OSK_ACT_KEY },
	{ 165,   8,  74, 49, "e", "E", NSFB_KEY_e, false, false, OSK_ACT_KEY },
	{ 244,   8,  74, 49, "r", "R", NSFB_KEY_r, false, false, OSK_ACT_KEY },
	{ 323,   8,  74, 49, "t", "T", NSFB_KEY_t, false, false, OSK_ACT_KEY },
	{ 402,   8,  74, 49, "y", "Y", NSFB_KEY_y, false, false, OSK_ACT_KEY },
	{ 481,   8,  74, 49, "u", "U", NSFB_KEY_u, false, false, OSK_ACT_KEY },
	{ 560,   8,  74, 49, "i", "I", NSFB_KEY_i, false, false, OSK_ACT_KEY },
	{ 639,   8,  74, 49, "o", "O", NSFB_KEY_o, false, false, OSK_ACT_KEY },
	{ 718,   8,  74, 49, "p", "P", NSFB_KEY_p, false, false, OSK_ACT_KEY },

	/* Row 1 (y=63): centered a..l (9 keys, authentic iPhone half-key stagger) */
	{  47,  63,  74, 49, "a", "A", NSFB_KEY_a, false, false, OSK_ACT_KEY },
	{ 126,  63,  74, 49, "s", "S", NSFB_KEY_s, false, false, OSK_ACT_KEY },
	{ 205,  63,  74, 49, "d", "D", NSFB_KEY_d, false, false, OSK_ACT_KEY },
	{ 284,  63,  74, 49, "f", "F", NSFB_KEY_f, false, false, OSK_ACT_KEY },
	{ 363,  63,  74, 49, "g", "G", NSFB_KEY_g, false, false, OSK_ACT_KEY },
	{ 442,  63,  74, 49, "h", "H", NSFB_KEY_h, false, false, OSK_ACT_KEY },
	{ 521,  63,  74, 49, "j", "J", NSFB_KEY_j, false, false, OSK_ACT_KEY },
	{ 600,  63,  74, 49, "k", "K", NSFB_KEY_k, false, false, OSK_ACT_KEY },
	{ 679,  63,  74, 49, "l", "L", NSFB_KEY_l, false, false, OSK_ACT_KEY },

	/* Row 2 (y=118): SHIFT | z..m | BKSP */
	{   7, 118, 114, 49, "SHIFT", NULL, NSFB_KEY_LSHIFT,    false, true,  OSK_ACT_SHIFT },
	{ 126, 118,  74, 49, "z", "Z",      NSFB_KEY_z,         false, false, OSK_ACT_KEY   },
	{ 205, 118,  74, 49, "x", "X",      NSFB_KEY_x,         false, false, OSK_ACT_KEY   },
	{ 284, 118,  74, 49, "c", "C",      NSFB_KEY_c,         false, false, OSK_ACT_KEY   },
	{ 363, 118,  74, 49, "v", "V",      NSFB_KEY_v,         false, false, OSK_ACT_KEY   },
	{ 442, 118,  74, 49, "b", "B",      NSFB_KEY_b,         false, false, OSK_ACT_KEY   },
	{ 521, 118,  74, 49, "n", "N",      NSFB_KEY_n,         false, false, OSK_ACT_KEY   },
	{ 600, 118,  74, 49, "m", "M",      NSFB_KEY_m,         false, false, OSK_ACT_KEY   },
	{ 679, 118, 113, 49, "BKSP",  NULL, NSFB_KEY_BACKSPACE, false, true,  OSK_ACT_KEY   },

	/* Row 3 (y=173): exact LVGL 3-button bottom row: 123 | space | return (4:12:4) */
	{   7, 173, 154, 49, "123",    NULL, NSFB_KEY_UNKNOWN, false, true,  OSK_ACT_SYM1 },
	{ 166, 173, 467, 49, "space",  NULL, NSFB_KEY_SPACE,   false, false, OSK_ACT_KEY  },
	{ 638, 173, 154, 49, "return", NULL, NSFB_KEY_RETURN,  false, true,  OSK_ACT_KEY  },
};

/* Exact iPhone US 123 layer */
static struct kbd_button_s kbd_sym1[] = {
	{   7,   8,  74, 49, "1", NULL, NSFB_KEY_1, false, false, OSK_ACT_KEY },
	{  86,   8,  74, 49, "2", NULL, NSFB_KEY_2, false, false, OSK_ACT_KEY },
	{ 165,   8,  74, 49, "3", NULL, NSFB_KEY_3, false, false, OSK_ACT_KEY },
	{ 244,   8,  74, 49, "4", NULL, NSFB_KEY_4, false, false, OSK_ACT_KEY },
	{ 323,   8,  74, 49, "5", NULL, NSFB_KEY_5, false, false, OSK_ACT_KEY },
	{ 402,   8,  74, 49, "6", NULL, NSFB_KEY_6, false, false, OSK_ACT_KEY },
	{ 481,   8,  74, 49, "7", NULL, NSFB_KEY_7, false, false, OSK_ACT_KEY },
	{ 560,   8,  74, 49, "8", NULL, NSFB_KEY_8, false, false, OSK_ACT_KEY },
	{ 639,   8,  74, 49, "9", NULL, NSFB_KEY_9, false, false, OSK_ACT_KEY },
	{ 718,   8,  74, 49, "0", NULL, NSFB_KEY_0, false, false, OSK_ACT_KEY },

	{   7,  63,  74, 49, "-",  NULL, NSFB_KEY_MINUS,      false, false, OSK_ACT_KEY },
	{  86,  63,  74, 49, "/",  NULL, NSFB_KEY_SLASH,      false, false, OSK_ACT_KEY },
	{ 165,  63,  74, 49, ":",  NULL, NSFB_KEY_COLON,      false, false, OSK_ACT_KEY },
	{ 244,  63,  74, 49, ";",  NULL, NSFB_KEY_SEMICOLON,  false, false, OSK_ACT_KEY },
	{ 323,  63,  74, 49, "(",  NULL, NSFB_KEY_LEFTPAREN,  false, false, OSK_ACT_KEY },
	{ 402,  63,  74, 49, ")",  NULL, NSFB_KEY_RIGHTPAREN, false, false, OSK_ACT_KEY },
	{ 481,  63,  74, 49, "$",  NULL, NSFB_KEY_DOLLAR,     false, false, OSK_ACT_KEY },
	{ 560,  63,  74, 49, "&",  NULL, NSFB_KEY_AMPERSAND,  false, false, OSK_ACT_KEY },
	{ 639,  63,  74, 49, "@",  NULL, NSFB_KEY_AT,         false, false, OSK_ACT_KEY },
	{ 718,  63,  74, 49, "\"", NULL, NSFB_KEY_QUOTEDBL,   false, false, OSK_ACT_KEY },

	{   7, 118, 114, 49, "#+=",  NULL, NSFB_KEY_UNKNOWN,   false, true,  OSK_ACT_SYM2 },
	{ 126, 118, 105, 49, ".",    NULL, NSFB_KEY_PERIOD,    false, false, OSK_ACT_KEY  },
	{ 236, 118, 105, 49, ",",    NULL, NSFB_KEY_COMMA,     false, false, OSK_ACT_KEY  },
	{ 346, 118, 105, 49, "?",    NULL, NSFB_KEY_QUESTION,  false, false, OSK_ACT_KEY  },
	{ 456, 118, 105, 49, "!",    NULL, NSFB_KEY_EXCLAIM,   false, false, OSK_ACT_KEY  },
	{ 566, 118, 108, 49, "'",    NULL, NSFB_KEY_QUOTE,     false, false, OSK_ACT_KEY  },
	{ 679, 118, 113, 49, "BKSP", NULL, NSFB_KEY_BACKSPACE, false, true,  OSK_ACT_KEY  },

	{   7, 173, 154, 49, "ABC",    NULL, NSFB_KEY_UNKNOWN, false, true,  OSK_ACT_ABC },
	{ 166, 173, 467, 49, "space",  NULL, NSFB_KEY_SPACE,   false, false, OSK_ACT_KEY },
	{ 638, 173, 154, 49, "return", NULL, NSFB_KEY_RETURN,  false, true,  OSK_ACT_KEY },
};

/* Exact iPhone US #+= layer */
static struct kbd_button_s kbd_sym2[] = {
	{   7,   8,  74, 49, "[", NULL, NSFB_KEY_LEFTBRACKET,  false, false, OSK_ACT_KEY },
	{  86,   8,  74, 49, "]", NULL, NSFB_KEY_RIGHTBRACKET, false, false, OSK_ACT_KEY },
	{ 165,   8,  74, 49, "{", NULL, NSFB_KEY_LEFTBRACKET,  true,  false, OSK_ACT_KEY },
	{ 244,   8,  74, 49, "}", NULL, NSFB_KEY_RIGHTBRACKET, true,  false, OSK_ACT_KEY },
	{ 323,   8,  74, 49, "#", NULL, NSFB_KEY_HASH,         false, false, OSK_ACT_KEY },
	{ 402,   8,  74, 49, "%", NULL, NSFB_KEY_5,            true,  false, OSK_ACT_KEY },
	{ 481,   8,  74, 49, "^", NULL, NSFB_KEY_6,            true,  false, OSK_ACT_KEY },
	{ 560,   8,  74, 49, "*", NULL, NSFB_KEY_ASTERISK,     false, false, OSK_ACT_KEY },
	{ 639,   8,  74, 49, "+", NULL, NSFB_KEY_PLUS,         false, false, OSK_ACT_KEY },
	{ 718,   8,  74, 49, "=", NULL, NSFB_KEY_EQUALS,       false, false, OSK_ACT_KEY },

	{   7,  63,  74, 49, "_",  NULL, NSFB_KEY_UNDERSCORE, false, false, OSK_ACT_KEY },
	{  86,  63,  74, 49, "\\", NULL, NSFB_KEY_BACKSLASH,  false, false, OSK_ACT_KEY },
	{ 165,  63,  74, 49, "|",  NULL, NSFB_KEY_BACKSLASH,  true,  false, OSK_ACT_KEY },
	{ 244,  63,  74, 49, "~",  NULL, NSFB_KEY_CARET,      false, false, OSK_ACT_KEY },
	{ 323,  63,  74, 49, "<",  NULL, NSFB_KEY_LESS,       false, false, OSK_ACT_KEY },
	{ 402,  63,  74, 49, ">",  NULL, NSFB_KEY_GREATER,    false, false, OSK_ACT_KEY },
	{ 481,  63,  74, 49, "`",  NULL, NSFB_KEY_BACKQUOTE,  false, false, OSK_ACT_KEY },
	{ 560,  63,  74, 49, "$",  NULL, NSFB_KEY_DOLLAR,     false, false, OSK_ACT_KEY },
	{ 639,  63,  74, 49, "&",  NULL, NSFB_KEY_AMPERSAND,  false, false, OSK_ACT_KEY },
	{ 718,  63,  74, 49, "\"", NULL, NSFB_KEY_QUOTEDBL,   false, false, OSK_ACT_KEY },

	{   7, 118, 114, 49, "123",  NULL, NSFB_KEY_UNKNOWN,   false, true,  OSK_ACT_SYM1 },
	{ 126, 118, 105, 49, ".",    NULL, NSFB_KEY_PERIOD,    false, false, OSK_ACT_KEY  },
	{ 236, 118, 105, 49, ",",    NULL, NSFB_KEY_COMMA,     false, false, OSK_ACT_KEY  },
	{ 346, 118, 105, 49, "?",    NULL, NSFB_KEY_QUESTION,  false, false, OSK_ACT_KEY  },
	{ 456, 118, 105, 49, "!",    NULL, NSFB_KEY_EXCLAIM,   false, false, OSK_ACT_KEY  },
	{ 566, 118, 108, 49, "'",    NULL, NSFB_KEY_QUOTE,     false, false, OSK_ACT_KEY  },
	{ 679, 118, 113, 49, "BKSP", NULL, NSFB_KEY_BACKSPACE, false, true,  OSK_ACT_KEY  },

	{   7, 173, 154, 49, "ABC",    NULL, NSFB_KEY_UNKNOWN, false, true,  OSK_ACT_ABC },
	{ 166, 173, 467, 49, "space",  NULL, NSFB_KEY_SPACE,   false, false, OSK_ACT_KEY },
	{ 638, 173, 154, 49, "return", NULL, NSFB_KEY_RETURN,  false, true,  OSK_ACT_KEY },
};

#define ABC_COUNT  ((int)(sizeof(kbd_abc)  / sizeof(kbd_abc[0])))
#define SYM1_COUNT ((int)(sizeof(kbd_sym1) / sizeof(kbd_sym1[0])))
#define SYM2_COUNT ((int)(sizeof(kbd_sym2) / sizeof(kbd_sym2[0])))

static fbtk_widget_t *osk = NULL;
static fbtk_widget_t *osk_layers[3] = { NULL, NULL, NULL };
static fbtk_widget_t *abc_widgets[ABC_COUNT];
static fbtk_widget_t *shift_btn = NULL;

static bool osk_visible = false;
static int  cur_layer = OSK_LAYER_ABC;
static int  shift_mode = 0; /* 0 = lower, 1 = shift (1 char), 2 = CAPS */
static long long last_shift_ms = 0;

/* Active tap highlight + held-key repeat state (matches LVGL OnScreenKeyboard) */
static fbtk_widget_t *pressed_widget = NULL;
static struct kbd_button_s *pressed_btn = NULL;
static bool pressed_held = false;
static long long pressed_down_ms = 0;
static long long pressed_release_at_ms = 0;
static long long last_repeat_ms = 0;

static long long
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + (ts.tv_nsec / 1000000LL);
}

/* Draw crisp flat rounded keycap (radius=5px) matching LVGL 9 OnScreenKeyboard */
static void
draw_rounded_key(nsfb_t *fb, const nsfb_bbox_t *b, colour fill, colour bdr)
{
	static const int inset[5] = { 4, 2, 1, 1, 0 };
	nsfb_bbox_t r;
	nsfb_plot_pen_t pen;
	int y;
	int h = b->y1 - b->y0;
	int w = b->x1 - b->x0;

	/* Clear corners to tray background */
	r = *b;
	nsfb_plot_rectangle_fill(fb, &r, COL_KB_BG);

	if (w < 12 || h < 12) {
		nsfb_plot_rectangle_fill(fb, &r, fill);
		return;
	}

	/* Middle flat body */
	r.x0 = b->x0;
	r.x1 = b->x1;
	r.y0 = b->y0 + 5;
	r.y1 = b->y1 - 5;
	nsfb_plot_rectangle_fill(fb, &r, fill);

	/* Top & bottom rounded horizontal bands */
	for (y = 0; y < 5; y++) {
		int ins = inset[y];
		r.x0 = b->x0 + ins;
		r.x1 = b->x1 - ins;
		r.y0 = b->y0 + y;
		r.y1 = b->y0 + y + 1;
		nsfb_plot_rectangle_fill(fb, &r, (y == 0) ? bdr : fill);

		r.y0 = b->y1 - 1 - y;
		r.y1 = b->y1 - y;
		nsfb_plot_rectangle_fill(fb, &r, (y == 0) ? bdr : fill);
	}

	/* Flat 1px left/right & corner border pixels */
	pen.stroke_type = NFSB_PLOT_OPTYPE_SOLID;
	pen.stroke_width = 1;
	pen.stroke_colour = bdr;

	/* Left & right straight edges */
	r.x0 = b->x0;     r.y0 = b->y0 + 4; r.x1 = b->x0;     r.y1 = b->y1 - 5;
	nsfb_plot_line(fb, &r, &pen);
	r.x0 = b->x1 - 1; r.y0 = b->y0 + 4; r.x1 = b->x1 - 1; r.y1 = b->y1 - 5;
	nsfb_plot_line(fb, &r, &pen);

	/* Rounded corner edge pixels */
	for (y = 1; y < 4; y++) {
		int ins = inset[y];
		int ins_prev = inset[y - 1];
		int x0 = b->x0 + ins;
		int x1 = b->x0 + ins_prev;
		r.x0 = x0; r.x1 = x1; r.y0 = b->y0 + y; r.y1 = b->y0 + y + 1;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
		r.y0 = b->y1 - 1 - y; r.y1 = b->y1 - y;
		nsfb_plot_rectangle_fill(fb, &r, bdr);

		r.x0 = b->x1 - ins_prev; r.x1 = b->x1 - ins; r.y0 = b->y0 + y; r.y1 = b->y0 + y + 1;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
		r.y0 = b->y1 - 1 - y; r.y1 = b->y1 - y;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
	}
}

static int
osk_redraw_key(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	struct kbd_button_s *btn = cbi->context;
	fbtk_widget_t *root = fbtk_get_root_widget(widget);
	nsfb_t *fb = root->u.root.fb;
	nsfb_bbox_t bbox;
	plot_font_style_t fs;
	struct redraw_context ctx = {
		.interactive = true,
		.background_images = true,
		.plot = &fb_plotters
	};
	colour fill, bdr, fg;
	int px_h, tw = 0, tx, ty;
	bool is_pressed = (widget == pressed_widget);
	bool is_active_shift = (btn->action == OSK_ACT_SHIFT && shift_mode > 0);

	if (is_pressed) {
		fill = COL_BLUE;
		bdr  = COL_BLUE_BDR;
		fg   = COL_TXT;
	} else if (is_active_shift) {
		fill = COL_KEY;
		bdr  = COL_KEY_BDR;
		fg   = COL_TXT;
	} else if (btn->is_mod) {
		fill = COL_MOD;
		bdr  = COL_MOD_BDR;
		fg   = COL_MOD_TXT;
	} else {
		fill = COL_KEY;
		bdr  = COL_KEY_BDR;
		fg   = COL_TXT;
	}

	fbtk_get_bbox(widget, &bbox);
	nsfb_claim(fb, &bbox);

	draw_rounded_key(fb, &bbox, fill, bdr);

	if (widget->u.text.text != NULL && widget->u.text.len > 0) {
		px_h = btn->is_mod ? 18 : 22;
		fs.family = PLOT_FONT_FAMILY_MONOSPACE;
		fs.size = OSK_PX_TO_PT(px_h * PLOT_STYLE_SCALE);
		fs.weight = 400;
		fs.flags = FONTF_NONE;
		fs.background = fill;
		fs.foreground = fg;

		fb_font_width(&fs, widget->u.text.text, widget->u.text.len, &tw);
		tx = bbox.x0 + ((bbox.x1 - bbox.x0) - tw) / 2;
		if (tx < bbox.x0 + 2)
			tx = bbox.x0 + 2;
		ty = bbox.y0 + ((bbox.y1 - bbox.y0) + (px_h * 2) / 3) / 2;

		ctx.plot->text(&ctx, &fs, tx, ty, widget->u.text.text, widget->u.text.len);
	}

	nsfb_update(fb, &bbox);
	return 0;
}

static int
osk_redraw_tray(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	fbtk_widget_t *root = fbtk_get_root_widget(widget);
	nsfb_t *fb = root->u.root.fb;
	nsfb_bbox_t bbox, topbar;

	fbtk_get_bbox(widget, &bbox);
	nsfb_claim(fb, &bbox);
	nsfb_plot_rectangle_fill(fb, &bbox, COL_KB_BG);
	topbar = bbox;
	topbar.y1 = topbar.y0 + 2;
	nsfb_plot_rectangle_fill(fb, &topbar, COL_KB_TOP);
	nsfb_update(fb, &bbox);
	return 0;
}

static void
send_key(fbtk_widget_t *widget, enum nsfb_key_code_e code, enum nsfb_event_type_e type)
{
	nsfb_event_t ev;
	ev.type = type;
	ev.value.keycode = code;
	fbtk_input(widget, &ev);
}

static void
set_shift_mode(int mode)
{
	int k;
	shift_mode = mode;
	for (k = 0; k < ABC_COUNT; k++) {
		if (kbd_abc[k].t_up != NULL && abc_widgets[k] != NULL) {
			fbtk_set_text(abc_widgets[k], mode ? kbd_abc[k].t_up : kbd_abc[k].t);
		}
	}
	if (shift_btn != NULL) {
		fbtk_set_text(shift_btn, (mode == 2) ? "CAPS" : "SHIFT");
		fbtk_request_redraw(shift_btn);
	}
}

static void
clear_pressed_key(bool redraw_now)
{
	fbtk_widget_t *prev = pressed_widget;
	pressed_widget = NULL;
	pressed_btn = NULL;
	pressed_held = false;
	pressed_release_at_ms = 0;
	last_repeat_ms = 0;
	if (prev != NULL && osk_visible) {
		if (redraw_now) {
			fbtk_redraw_widget_now(prev);
		} else {
			fbtk_request_redraw(prev);
		}
	}
}

static void
set_layer(int layer)
{
	int i;
	clear_pressed_key(false);
	cur_layer = layer;
	for (i = 0; i < 3; i++) {
		if (osk_layers[i] != NULL) {
			fbtk_set_mapping(osk_layers[i], (i == layer));
		}
	}
	if (osk != NULL && osk_visible) {
		fbtk_request_redraw(osk);
	}
}

static int
osk_leave(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	(void)cbi;
	if (widget == pressed_widget && pressed_held) {
		pressed_held = false;
		pressed_release_at_ms = now_ms();
	}
	return 0;
}

void
osk_tick(void)
{
	long long t;
	if (!osk_visible || pressed_widget == NULL)
		return;
	t = now_ms();
	if (!pressed_held) {
		if (pressed_release_at_ms > 0 && t >= pressed_release_at_ms) {
			clear_pressed_key(true);
		}
		return;
	}
	/* Match LVGL OnScreenKeyboard: repeat only BKSP and space when held */
	if (pressed_btn != NULL &&
	    (pressed_btn->keycode == NSFB_KEY_BACKSPACE ||
	     pressed_btn->keycode == NSFB_KEY_SPACE)) {
		if ((t - pressed_down_ms) >= 400 &&
		    (last_repeat_ms == 0 || (t - last_repeat_ms) >= 90)) {
			last_repeat_ms = t;
			send_key(pressed_widget, pressed_btn->keycode, NSFB_EVENT_KEY_DOWN);
			send_key(pressed_widget, pressed_btn->keycode, NSFB_EVENT_KEY_UP);
		}
	}
}

static int
osk_click(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	struct kbd_button_s *btn = cbi->context;
	bool use_shift;
	long long t;

	if (cbi->event->type == NSFB_EVENT_KEY_UP) {
		if (pressed_widget != NULL) {
			pressed_held = false;
			t = now_ms();
			if ((t - pressed_down_ms) < 45) {
				pressed_release_at_ms = pressed_down_ms + 45;
			} else {
				clear_pressed_key(true);
			}
		}
		return 0;
	}

	if (cbi->event->type != NSFB_EVENT_KEY_DOWN)
		return 0;

	/* Hide cursor on tap and flash just this key bright blue immediately */
	fbtk_hide_cursor_now(widget);
	clear_pressed_key(true);
	t = now_ms();
	pressed_widget = widget;
	pressed_btn = btn;
	pressed_held = true;
	pressed_down_ms = t;
	pressed_release_at_ms = 0;
	last_repeat_ms = 0;
	fbtk_redraw_widget_now(widget);

	if (btn->action == OSK_ACT_SHIFT) {
		if (shift_mode == 0) {
			last_shift_ms = t;
			set_shift_mode(1);
		} else if (shift_mode == 1 && (t - last_shift_ms) <= 500) {
			set_shift_mode(2);
		} else {
			set_shift_mode(0);
		}
		return 0;
	}

	if (btn->action == OSK_ACT_SYM1) {
		set_layer(OSK_LAYER_SYM1);
		return 0;
	}
	if (btn->action == OSK_ACT_SYM2) {
		set_layer(OSK_LAYER_SYM2);
		return 0;
	}
	if (btn->action == OSK_ACT_ABC) {
		set_layer(OSK_LAYER_ABC);
		return 0;
	}

	use_shift = btn->force_shift || (cur_layer == OSK_LAYER_ABC && btn->t_up != NULL && shift_mode > 0);

	if (use_shift) {
		send_key(widget, NSFB_KEY_LSHIFT, NSFB_EVENT_KEY_DOWN);
	}

	send_key(widget, btn->keycode, NSFB_EVENT_KEY_DOWN);
	send_key(widget, btn->keycode, NSFB_EVENT_KEY_UP);

	if (use_shift) {
		send_key(widget, NSFB_KEY_LSHIFT, NSFB_EVENT_KEY_UP);
	}

	if (cur_layer == OSK_LAYER_ABC && btn->t_up != NULL && shift_mode == 1) {
		set_shift_mode(0);
	}

	return 0;
}

static fbtk_widget_t *
build_layer(fbtk_widget_t *parent, int ww, int wh,
	    struct kbd_button_s *defs, int count, bool is_abc)
{
	fbtk_widget_t *win = fbtk_create_window(parent, 0, 0, ww, wh, COL_KB_BG);
	int k;
	if (win == NULL)
		return NULL;
	fbtk_set_handler(win, FBTK_CBT_REDRAW, NULL, NULL);
	fbtk_set_handler(win, FBTK_CBT_POINTERENTER, fbtk_hide_ptr, NULL);

	for (k = 0; k < count; k++) {
		int x = (defs[k].x * ww) / 800;
		int w = (defs[k].w * ww) / 800;
		colour bg = defs[k].is_mod ? COL_MOD : COL_KEY;
		fbtk_widget_t *wgt = fbtk_create_text_button(win,
							     x,
							     defs[k].y,
							     w,
							     defs[k].h,
							     bg,
							     COL_TXT,
							     osk_click,
							     &defs[k]);
		fbtk_set_text(wgt, defs[k].t);
		fbtk_set_handler(wgt, FBTK_CBT_REDRAW, osk_redraw_key, &defs[k]);
		fbtk_set_handler(wgt, FBTK_CBT_POINTERENTER, fbtk_hide_ptr, NULL);
		fbtk_set_handler(wgt, FBTK_CBT_POINTERLEAVE, osk_leave, NULL);
		if (is_abc) {
			abc_widgets[k] = wgt;
			if (defs[k].action == OSK_ACT_SHIFT) {
				shift_btn = wgt;
			}
		}
	}
	return win;
}

void
fbtk_enable_oskb(fbtk_widget_t *fbtk)
{
	fbtk_widget_t *root = fbtk_get_root_widget(fbtk);
	int ww = fbtk_get_width(root);
	int wh = 228;

	osk = fbtk_create_window(root, 0, fbtk_get_height(root) - wh, ww, wh, COL_KB_BG);
	if (osk == NULL)
		return;
	fbtk_set_handler(osk, FBTK_CBT_REDRAW, osk_redraw_tray, NULL);
	fbtk_set_handler(osk, FBTK_CBT_POINTERENTER, fbtk_hide_ptr, NULL);

	osk_layers[OSK_LAYER_ABC]  = build_layer(osk, ww, wh, kbd_abc,  ABC_COUNT,  true);
	osk_layers[OSK_LAYER_SYM1] = build_layer(osk, ww, wh, kbd_sym1, SYM1_COUNT, false);
	osk_layers[OSK_LAYER_SYM2] = build_layer(osk, ww, wh, kbd_sym2, SYM2_COUNT, false);

	set_layer(OSK_LAYER_ABC);
	osk_visible = false;
	shift_mode = 0;
}

void
map_osk(void)
{
	fbtk_widget_t *root;
	if (osk == NULL)
		return;
	root = fbtk_get_root_widget(osk);
	if (osk_visible) {
		if (root != NULL)
			root->u.root.grabbed = NULL;
		return;
	}
	if (root != NULL) {
		root->u.root.grabbed = NULL;
		root->u.root.prev = NULL;
	}
	fbtk_hide_cursor_now(osk);
	clear_pressed_key(false);
	gui_update_osk_viewport(true, fbtk_get_height(osk));
	set_layer(cur_layer);
	fbtk_set_zorder(osk, INT_MIN);
	fbtk_set_mapping(osk, true);
	fbtk_request_redraw(osk);
	osk_visible = true;
	if (window_list != NULL && window_list->osk_btn != NULL) {
		fbtk_set_bg(window_list->osk_btn, N770_COL_ACCENT);
	}
}

void
hide_osk(void)
{
	fbtk_widget_t *root;
	int i;
	if (osk == NULL)
		return;
	clear_pressed_key(false);
	root = fbtk_get_root_widget(osk);
	if (root != NULL)
		root->u.root.grabbed = NULL;
	fbtk_set_mapping(osk, false);
	for (i = 0; i < 3; i++) {
		if (osk_layers[i] != NULL)
			fbtk_set_mapping(osk_layers[i], false);
	}
	cur_layer = OSK_LAYER_ABC;
	set_shift_mode(0);
	if (osk_visible) {
		osk_visible = false;
		gui_update_osk_viewport(false, 0);
	}
	if (window_list != NULL && window_list->osk_btn != NULL) {
		fbtk_set_bg(window_list->osk_btn, N770_COL_BTN);
	}
	if (root != NULL)
		fbtk_request_redraw(root);
}

bool
osk_is_visible(void)
{
	return osk_visible;
}

void
toggle_osk(void)
{
	if (osk_visible)
		hide_osk();
	else
		map_osk();
}
