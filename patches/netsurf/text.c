/*
 * Copyright 2010 Vincent Sanders <vince@simtec.co.uk>
 *
 * Framebuffer windowing toolkit scrollbar widgets.
 *
 * This file is part of NetSurf, http://www.netsurf-browser.org/
 *
 * NetSurf is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; version 2 of the License.
 *
 * NetSurf is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libnsfb.h>
#include <libnsfb_plot.h>
#include <libnsfb_plot_util.h>
#include <libnsfb_event.h>

#include "utils/log.h"
#include "netsurf/browser_window.h"
#include "netsurf/plotters.h"

#include "framebuffer/gui.h"
#include "framebuffer/fbtk.h"
#include "framebuffer/font.h"
#include "framebuffer/framebuffer.h"
#include "framebuffer/image_data.h"

#include "widget.h"

//#define TEXT_WIDGET_BORDER 3 /**< The pixel border round a text widget. */

/* Lighten a colour by taking seven eights of each channel's intensity
 * and adding a full eighth
 */
#define brighten_colour(c1)					\
	(((((7 * ((c1 >> 16) & 0xff)) >> 3) + 32) << 16) |	\
	 ((((7 * ((c1 >> 8) & 0xff)) >> 3) + 32) << 8) |	\
	 ((((7 * (c1 & 0xff)) >> 3) + 32) << 0))

/* Convert pixels to points, assuming a DPI of 90 */
#define px_to_pt(x) (((x) * 72) / FBTK_DPI)

/* Get a font style for a text input */
static inline void
fb_text_font_style(fbtk_widget_t *widget, int *font_height, int *padding,
		plot_font_style_t *font_style)
{
	if (widget->u.text.outline)
		*padding = 1;
	else
		*padding = 0;

#ifdef FB_USE_FREETYPE
	/* Nokia 770 crisp button font cap */
	*padding += widget->height / 6;
	*font_height = widget->height - *padding - *padding;
	if (*font_height > 16) {
		*font_height = 16;
		*padding = (widget->height - *font_height) / 2;
	}
#else
	*font_height = FB_FONT_HEIGHT;
	*padding = (widget->height - *padding - *font_height) / 2;
#endif

	font_style->family = PLOT_FONT_FAMILY_MONOSPACE;
	font_style->size = px_to_pt(*font_height * PLOT_STYLE_SCALE);
	font_style->weight = 400;
	font_style->flags = FONTF_NONE;
	font_style->background = widget->bg;
	font_style->foreground = widget->fg;
}

/** Text redraw callback.
 *
 * Called when a text widget requires redrawing.
 *
 * @param widget The widget to be redrawn.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static void fb_draw_flat_rounded_btn(nsfb_t *fb, const nsfb_bbox_t *b,
		colour parent_bg, colour fill, colour bdr);

static int
fb_redraw_text(fbtk_widget_t *widget, fbtk_callback_info *cbi )
{
	nsfb_bbox_t bbox;
	fbtk_widget_t *root;
	plot_font_style_t font_style;
	int caret_x, caret_y, caret_h;
	int fh;
	int padding;
	int scroll = 0;
	bool caret = false;
	struct redraw_context ctx = {
		.interactive = true,
		.background_images = true,
		.plot = &fb_plotters
	};

	fb_text_font_style(widget, &fh, &padding, &font_style);

	if (fbtk_get_caret(widget, &caret_x, &caret_y, &caret_h)) {
		caret = true;
	}

	root = fbtk_get_root_widget(widget);

	fbtk_get_bbox(widget, &bbox);

	nsfb_claim(root->u.root.fb, &bbox);

	/* clear background and draw rounded outline border for URL bar */
	if (widget->u.text.outline) {
		colour pbg = (widget->parent != NULL && (widget->parent->bg & 0xFF000000) != 0)
			? widget->parent->bg : N770_COL_TOPBAR;
		colour bdr = caret ? N770_COL_ACC_BDR : N770_COL_BORDER;
		fb_draw_flat_rounded_btn(root->u.root.fb, &bbox, pbg, widget->bg, bdr);
	} else if ((widget->bg & 0xFF000000) != 0) {
		/* transparent polygon filling isnt working so fake it */
		nsfb_plot_rectangle_fill(root->u.root.fb, &bbox, widget->bg);
	}

	if (widget->u.text.text != NULL && widget->u.text.selected_all && widget->u.text.len > 0) {
		nsfb_bbox_t sel;
		sel.x0 = bbox.x0 + padding;
		sel.y0 = bbox.y0 + 3;
		sel.x1 = bbox.x0 + padding + widget->u.text.width + 4;
		if (sel.x1 > bbox.x1 - 2)
			sel.x1 = bbox.x1 - 2;
		sel.y1 = bbox.y1 - 3;
		nsfb_plot_rectangle_fill(root->u.root.fb, &sel, N770_COL_ACCENT);
		font_style.background = N770_COL_ACCENT;
	}
	if (widget->u.text.text != NULL) {
		int x = bbox.x0 + padding;
		int y = bbox.y0 + ((fh * 3 + 2) / 4) + padding;

#ifdef FB_USE_FREETYPE
		/* Freetype renders text higher */
		y += 1;
#endif

		if (caret && widget->width - padding - padding < caret_x) {
			scroll = (widget->width - padding - padding) - caret_x;
			x +=  scroll;
		}

		/* Call the fb text plotting, baseline is 3/4 down the font */
		ctx.plot->text(&ctx,
			       &font_style,
			       x, y,
			       widget->u.text.text,
			       widget->u.text.len);
	}

	if (caret) {
		/* This widget has caret, so render it */
		nsfb_t *nsfb = fbtk_get_nsfb(widget);
		nsfb_bbox_t line;
		nsfb_plot_pen_t pen;

		line.x0 = bbox.x0 + caret_x + scroll;
		line.y0 = bbox.y0 + caret_y;
		line.x1 = bbox.x0 + caret_x + scroll;
		line.y1 = bbox.y0 + caret_y + caret_h;

		pen.stroke_type = NFSB_PLOT_OPTYPE_SOLID;
		pen.stroke_width = 1;
		pen.stroke_colour = N770_COL_ACC_BDR;

		nsfb_plot_line(nsfb, &line, &pen);
	}

	nsfb_update(root->u.root.fb, &bbox);

	return 0;
}

/** Text destroy callback.
 *
 * Called when a text widget is destroyed.
 *
 * @param widget The widget being destroyed.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static int fb_destroy_text(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	if ((widget == NULL) || (widget->type != FB_WIDGET_TYPE_TEXT)) {
		return 0;
	}

	if (widget->u.text.text != NULL) {
		free(widget->u.text.text);
	}

	return 0;
}

/** Text button redraw callback.
 *
 * Called when a text widget requires redrawing.
 *
 * @param widget The widget to be redrawn.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static void
fb_draw_flat_rounded_btn(nsfb_t *fb, const nsfb_bbox_t *b, colour parent_bg, colour fill, colour bdr)
{
	static const int inset[5] = { 4, 2, 1, 1, 0 };
	nsfb_bbox_t r;
	nsfb_plot_pen_t pen;
	int y;
	int h = b->y1 - b->y0;
	int w = b->x1 - b->x0;

	r = *b;
	nsfb_plot_rectangle_fill(fb, &r, parent_bg);

	if (w < 12 || h < 12) {
		nsfb_plot_rectangle_fill(fb, &r, fill);
		return;
	}

	r.x0 = b->x0; r.x1 = b->x1; r.y0 = b->y0 + 5; r.y1 = b->y1 - 5;
	nsfb_plot_rectangle_fill(fb, &r, fill);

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

	pen.stroke_type = NFSB_PLOT_OPTYPE_SOLID;
	pen.stroke_width = 1;
	pen.stroke_colour = bdr;

	r.x0 = b->x0;     r.y0 = b->y0 + 4; r.x1 = b->x0;     r.y1 = b->y1 - 5;
	nsfb_plot_line(fb, &r, &pen);
	r.x0 = b->x1 - 1; r.y0 = b->y0 + 4; r.x1 = b->x1 - 1; r.y1 = b->y1 - 5;
	nsfb_plot_line(fb, &r, &pen);

	for (y = 1; y < 4; y++) {
		int ins = inset[y];
		int ins_prev = inset[y - 1];
		r.x0 = b->x0 + ins; r.x1 = b->x0 + ins_prev;
		r.y0 = b->y0 + y; r.y1 = b->y0 + y + 1;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
		r.y0 = b->y1 - 1 - y; r.y1 = b->y1 - y;
		nsfb_plot_rectangle_fill(fb, &r, bdr);

		r.x0 = b->x1 - ins_prev; r.x1 = b->x1 - ins;
		r.y0 = b->y0 + y; r.y1 = b->y0 + y + 1;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
		r.y0 = b->y1 - 1 - y; r.y1 = b->y1 - y;
		nsfb_plot_rectangle_fill(fb, &r, bdr);
	}
}

static inline void
fb_icon_px(nsfb_t *fb, int x, int y, int w, int h, colour col)
{
	nsfb_bbox_t r;
	r.x0 = x;
	r.y0 = y;
	r.x1 = x + w;
	r.y1 = y + h;
	nsfb_plot_rectangle_fill(fb, &r, col);
}

static bool
fb_draw_toolbar_icon(nsfb_t *fb, const nsfb_bbox_t *b, const char *txt, colour fg)
{
	int cx = (b->x0 + b->x1) / 2;
	int cy = (b->y0 + b->y1) / 2;
	int i;

	if (txt == NULL)
		return false;

	if (strcmp(txt, "<") == 0) {
		for (i = 0; i <= 6; i++) {
			fb_icon_px(fb, cx - 4 + i, cy - i, 2, 1, fg);
			fb_icon_px(fb, cx - 4 + i, cy + i, 2, 1, fg);
		}
		return true;
	}

	if (strcmp(txt, ">") == 0) {
		for (i = 0; i <= 6; i++) {
			fb_icon_px(fb, cx + 2 - i, cy - i, 2, 1, fg);
			fb_icon_px(fb, cx + 2 - i, cy + i, 2, 1, fg);
		}
		return true;
	}

	if (strcmp(txt, "@R") == 0) {
		/* Crisp circular clockwise refresh icon */
		fb_icon_px(fb, cx - 3, cy - 6, 7, 2, fg);
		fb_icon_px(fb, cx - 5, cy - 5, 2, 2, fg);
		fb_icon_px(fb, cx - 6, cy - 3, 2, 7, fg);
		fb_icon_px(fb, cx - 5, cy + 4, 2, 2, fg);
		fb_icon_px(fb, cx - 3, cy + 5, 7, 2, fg);
		fb_icon_px(fb, cx + 4, cy + 4, 2, 2, fg);
		fb_icon_px(fb, cx + 5, cy + 2, 2, 2, fg);
		/* Top-right arrowhead */
		fb_icon_px(fb, cx + 4, cy - 7, 2, 5, fg);
		fb_icon_px(fb, cx + 1, cy - 4, 5, 2, fg);
		fb_icon_px(fb, cx + 3, cy - 5, 2, 2, fg);
		return true;
	}

	if (strcmp(txt, "@K") == 0) {
		/* Crisp 22x14 keyboard icon with staggered keys & spacebar */
		int x0 = cx - 11;
		int y0 = cy - 7;
		fb_icon_px(fb, x0 + 1, y0,      20, 1, fg);
		fb_icon_px(fb, x0 + 1, y0 + 13, 20, 1, fg);
		fb_icon_px(fb, x0,     y0 + 1,   1, 12, fg);
		fb_icon_px(fb, x0 + 21, y0 + 1,  1, 12, fg);
		/* Row 1: 5 keys */
		for (i = 0; i < 5; i++)
			fb_icon_px(fb, x0 + 2 + i * 4, y0 + 3, 2, 2, fg);
		/* Row 2: 4 staggered keys */
		for (i = 0; i < 4; i++)
			fb_icon_px(fb, x0 + 4 + i * 4, y0 + 6, 2, 2, fg);
		/* Row 3: centered spacebar */
		fb_icon_px(fb, x0 + 6, y0 + 9, 10, 2, fg);
		return true;
	}

	if (strcmp(txt, "@M") == 0) {
		/* Crisp 3-bar hamburger menu icon */
		fb_icon_px(fb, cx - 8, cy - 6, 16, 2, fg);
		fb_icon_px(fb, cx - 8, cy - 1, 16, 2, fg);
		fb_icon_px(fb, cx - 8, cy + 4, 16, 2, fg);
		return true;
	}

	return false;
}

static int
fb_redraw_text_button(fbtk_widget_t *widget, fbtk_callback_info *cbi )
{
	nsfb_bbox_t bbox;
	plot_font_style_t font_style;
	int fh;
	int border;
	colour bdr, pbg;
	fbtk_widget_t *root = fbtk_get_root_widget(widget);
	struct redraw_context ctx = {
		.interactive = true,
		.background_images = true,
		.plot = &fb_plotters
	};

	fb_text_font_style(widget, &fh, &border, &font_style);
	fbtk_get_bbox(widget, &bbox);

	pbg = (widget->parent != NULL && (widget->parent->bg & 0xFF000000) != 0)
		? widget->parent->bg : N770_COL_TOPBAR;

	if (widget->bg == N770_COL_ACCENT) {
		bdr = N770_COL_ACC_BDR;
	} else if (widget->bg == N770_COL_RED_BG || widget->fg == N770_COL_RED) {
		bdr = N770_COL_RED;
	} else {
		bdr = N770_COL_BORDER;
	}

	nsfb_claim(root->u.root.fb, &bbox);
	fb_draw_flat_rounded_btn(root->u.root.fb, &bbox, pbg, widget->bg, bdr);

	if (widget->u.text.text != NULL &&
	    !fb_draw_toolbar_icon(root->u.root.fb, &bbox, widget->u.text.text, widget->fg)) {
		int tw = 0;
		int tx, ty;
		fb_font_width(&font_style, widget->u.text.text, widget->u.text.len, &tw);
		tx = bbox.x0 + ((bbox.x1 - bbox.x0) - tw) / 2;
		if (tx < bbox.x0 + 2)
			tx = bbox.x0 + 2;
		ty = bbox.y0 + ((bbox.y1 - bbox.y0) + (fh * 2) / 3) / 2;
		ctx.plot->text(&ctx,
			       &font_style,
			       tx,
			       ty,
			       widget->u.text.text,
			       widget->u.text.len);
	}

	nsfb_update(root->u.root.fb, &bbox);

	return 0;
}

static void
fb_text_input_remove_caret_cb(fbtk_widget_t *widget)
{
	int c_x, c_y, c_h;

	if (fbtk_get_caret(widget, &c_x, &c_y, &c_h)) {
		fbtk_request_redraw(widget);
	}
}

/** Routine called when text events occour in writeable widget.
 *
 * @param widget The widget reciving input events.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static int
text_input(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	int value;
	static fbtk_modifier_type modifier = FBTK_MOD_CLEAR;
	char *temp;
	plot_font_style_t font_style;
	int fh;
	int border;
	bool caret_moved = false;

	fb_text_font_style(widget, &fh, &border, &font_style);

	if (cbi->event == NULL) {
		/* gain focus */
		if (widget->u.text.text == NULL)
			widget->u.text.text = calloc(1,1);

		return 0;
	}

	value = cbi->event->value.keycode;

	if (cbi->event->type != NSFB_EVENT_KEY_DOWN) {
		switch (value) {
		case NSFB_KEY_RSHIFT:
			modifier &= ~FBTK_MOD_RSHIFT;
			break;

		case NSFB_KEY_LSHIFT:
			modifier &= ~FBTK_MOD_LSHIFT;
			break;

		case NSFB_KEY_RCTRL:
			modifier &= ~FBTK_MOD_RCTRL;
			break;

		case NSFB_KEY_LCTRL:
			modifier &= ~FBTK_MOD_LCTRL;
			break;

		default:
			break;
		}
		return 0;
	}

	switch (value) {
	case NSFB_KEY_BACKSPACE:
		if (widget->u.text.selected_all) {
			widget->u.text.selected_all = false;
			widget->u.text.idx = 0;
			widget->u.text.len = 0;
			if (widget->u.text.text)
				widget->u.text.text[0] = '\0';
			widget->u.text.width = 0;
			caret_moved = true;
			break;
		}
		if (widget->u.text.idx <= 0)
			break;
		memmove(widget->u.text.text + widget->u.text.idx - 1,
				widget->u.text.text + widget->u.text.idx,
				widget->u.text.len - widget->u.text.idx);
		widget->u.text.idx--;
		widget->u.text.len--;
		widget->u.text.text[widget->u.text.len] = 0;

		fb_font_width(&font_style, widget->u.text.text,
				widget->u.text.len, &widget->u.text.width);

		caret_moved = true;
		break;

	case NSFB_KEY_RETURN:
		widget->u.text.enter(widget->u.text.pw, widget->u.text.text);
		break;

	case NSFB_KEY_RIGHT:
		if (widget->u.text.idx < widget->u.text.len) {
			if (modifier == FBTK_MOD_CLEAR)
				widget->u.text.idx++;
			else
				widget->u.text.idx = widget->u.text.len;

			caret_moved = true;
		}
		break;

	case NSFB_KEY_LEFT:
		if (widget->u.text.idx > 0) {
			if (modifier == FBTK_MOD_CLEAR)
				widget->u.text.idx--;
			else
				widget->u.text.idx = 0;

			caret_moved = true;
		}
		break;

	case NSFB_KEY_HOME:
		if (widget->u.text.idx > 0) {
			widget->u.text.idx = 0;

			caret_moved = true;
		}
		break;

	case NSFB_KEY_END:
		if (widget->u.text.idx < widget->u.text.len) {
			widget->u.text.idx = widget->u.text.len;

			caret_moved = true;
		}
		break;

	case NSFB_KEY_PAGEUP:
	case NSFB_KEY_PAGEDOWN:
	case NSFB_KEY_UP:
	case NSFB_KEY_DOWN:
		/* Not handling any of these correctly yet, but avoid putting
		 * charcters in the text widget when they're pressed. */
		break;

	case NSFB_KEY_RSHIFT:
		modifier |= FBTK_MOD_RSHIFT;
		break;

	case NSFB_KEY_LSHIFT:
		modifier |= FBTK_MOD_LSHIFT;
		break;

	case NSFB_KEY_RCTRL:
		modifier |= FBTK_MOD_RCTRL;
		break;

	case NSFB_KEY_LCTRL:
		modifier |= FBTK_MOD_LCTRL;
		break;

	default:
		if (modifier & FBTK_MOD_LCTRL || modifier & FBTK_MOD_RCTRL) {
			/* CTRL pressed, don't enter any text */
			if (value == NSFB_KEY_a) {
				widget->u.text.selected_all = (widget->u.text.len > 0);
				widget->u.text.idx = widget->u.text.len;
				caret_moved = true;
			} else if (value == NSFB_KEY_u) {
				widget->u.text.selected_all = false;
				widget->u.text.idx = 0;
				widget->u.text.len = 0;
				widget->u.text.text[widget->u.text.len] = '\0';
				widget->u.text.width = 0;
				caret_moved = true;
			}
			break;
		}
		if (widget->u.text.selected_all) {
			widget->u.text.selected_all = false;
			widget->u.text.idx = 0;
			widget->u.text.len = 0;
			if (widget->u.text.text)
				widget->u.text.text[0] = '\0';
			widget->u.text.width = 0;
		}

		/* allow for new character and null */
		temp = realloc(widget->u.text.text, widget->u.text.len + 2);
		if (temp == NULL) {
			break;
		}

		widget->u.text.text = temp;
		memmove(widget->u.text.text + widget->u.text.idx + 1,
				widget->u.text.text + widget->u.text.idx,
				widget->u.text.len - widget->u.text.idx);
		widget->u.text.text[widget->u.text.idx] =
				fbtk_keycode_to_ucs4(value, modifier);
		widget->u.text.idx++;
		widget->u.text.len++;
		widget->u.text.text[widget->u.text.len] = '\0';

		fb_font_width(&font_style, widget->u.text.text,
				widget->u.text.len, &widget->u.text.width);
		caret_moved = true;
		break;
	}

	if (caret_moved) {
		fb_font_width(&font_style, widget->u.text.text,
				widget->u.text.idx, &widget->u.text.idx_offset);
		fbtk_set_caret(widget, true,
				widget->u.text.idx_offset + border,
				border,
				widget->height - border - border,
				fb_text_input_remove_caret_cb);
	}

	fbtk_request_redraw(widget);

	return 0;
}

/** Routine called when click events occour in writeable widget.
 *
 * @param widget The widget reciving click events.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static int
text_input_click(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	plot_font_style_t font_style;
	int fh;
	int border;
	size_t idx;

	if (cbi->event != NULL && cbi->event->type != NSFB_EVENT_KEY_DOWN)
		return 0;

	fb_text_font_style(widget, &fh, &border, &font_style);

	if (!widget->u.text.selected_all && widget->u.text.len > 0) {
		widget->u.text.selected_all = true;
		widget->u.text.idx = widget->u.text.len;
		fb_font_width(&font_style, widget->u.text.text,
			      widget->u.text.len, &widget->u.text.idx_offset);
	} else {
		widget->u.text.selected_all = false;
		fb_font_position(&font_style, widget->u.text.text,
				widget->u.text.len, cbi->x - border,
				&idx,
				&widget->u.text.idx_offset);
		widget->u.text.idx = idx;
	}
	fbtk_set_caret(widget, true,
			widget->u.text.idx_offset + border,
			border,
			widget->height - border - border,
			fb_text_input_remove_caret_cb);

	fbtk_request_redraw(widget);
	map_osk();

	return 0;
}

/** Routine called when "stripped of focus" event occours for writeable widget.
 *
 * @param widget The widget reciving "stripped of focus" event.
 * @param cbi The callback parameters.
 * @return The callback result.
 */
static int
text_input_strip_focus(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	widget->u.text.selected_all = false;
	fbtk_set_caret(widget, false, 0, 0, 0, NULL);

	return 0;
}

/* exported function documented in fbtk.h */
void
fbtk_writable_text(fbtk_widget_t *widget, fbtk_enter_t enter, void *pw)
{
	widget->u.text.enter = enter;
	widget->u.text.pw = pw;

	fbtk_set_handler(widget, FBTK_CBT_INPUT, text_input, widget);
}

/* exported function documented in fbtk.h */
void
fbtk_set_text(fbtk_widget_t *widget, const char *text)
{
	plot_font_style_t font_style;
	int c_x, c_y, c_h;
	int fh;
	int border;

	if ((widget == NULL) || (widget->type != FB_WIDGET_TYPE_TEXT))
		return;
	if (widget->u.text.text != NULL) {
		if (strcmp(widget->u.text.text, text) == 0)
			return; /* text is being set to the same thing */
		free(widget->u.text.text);
	}
	widget->u.text.text = strdup(text);
	widget->u.text.len = strlen(text);
	widget->u.text.idx = widget->u.text.len;


	fb_text_font_style(widget, &fh, &border, &font_style);
	fb_font_width(&font_style, widget->u.text.text,
			widget->u.text.len, &widget->u.text.width);
	fb_font_width(&font_style, widget->u.text.text,
			widget->u.text.idx, &widget->u.text.idx_offset);

	if (fbtk_get_caret(widget, &c_x, &c_y, &c_h)) {
		/* Widget has caret; move it to end of new string */
		fbtk_set_caret(widget, true,
				widget->u.text.idx_offset + border,
				border,
				widget->height - border - border,
				fb_text_input_remove_caret_cb);
	}

	fbtk_request_redraw(widget);
}

/* exported function documented in fbtk.h */
fbtk_widget_t *
fbtk_create_text(fbtk_widget_t *parent,
		 int x,
		 int y,
		 int width,
		 int height,
		 colour bg,
		 colour fg,
		 bool outline)
{
	fbtk_widget_t *neww;

	neww = fbtk_widget_new(parent, FB_WIDGET_TYPE_TEXT, x, y, width, height);
	neww->fg = fg;
	neww->bg = bg;
	neww->mapped = true;
	neww->u.text.outline = outline;

	fbtk_set_handler(neww, FBTK_CBT_REDRAW, fb_redraw_text, NULL);
	fbtk_set_handler(neww, FBTK_CBT_DESTROY, fb_destroy_text, NULL);

	return neww;
}

/* exported function documented in fbtk.h */
fbtk_widget_t *
fbtk_create_writable_text(fbtk_widget_t *parent,
			  int x,
			  int y,
			  int width,
			  int height,
			  colour bg,
			  colour fg,
			  bool outline,
			  fbtk_enter_t enter,
			  void *pw)
{
	fbtk_widget_t *neww;

	neww = fbtk_widget_new(parent, FB_WIDGET_TYPE_TEXT, x, y, width, height);
	neww->fg = fg;
	neww->bg = bg;
	neww->mapped = true;

	neww->u.text.outline = outline;
	neww->u.text.enter = enter;
	neww->u.text.pw = pw;

	fbtk_set_handler(neww, FBTK_CBT_REDRAW, fb_redraw_text, NULL);
	fbtk_set_handler(neww, FBTK_CBT_DESTROY, fb_destroy_text, NULL);
	fbtk_set_handler(neww, FBTK_CBT_CLICK, text_input_click, pw);
	fbtk_set_handler(neww, FBTK_CBT_STRIP_FOCUS, text_input_strip_focus, NULL);
	fbtk_set_handler(neww, FBTK_CBT_INPUT, text_input, neww);

	return neww;
}

/* exported function documented in fbtk.h */
fbtk_widget_t *
fbtk_create_text_button(fbtk_widget_t *parent,
			int x,
			int y,
			int width,
			int height,
			colour bg,
			colour fg,
			fbtk_callback click,
			void *pw)
{
	fbtk_widget_t *neww;

	neww = fbtk_widget_new(parent, FB_WIDGET_TYPE_TEXT, x, y, width, height);
	neww->fg = fg;
	neww->bg = bg;
	neww->mapped = true;

	neww->u.text.outline = true;

	fbtk_set_handler(neww, FBTK_CBT_REDRAW, fb_redraw_text_button, NULL);
	fbtk_set_handler(neww, FBTK_CBT_DESTROY, fb_destroy_text, NULL);
	fbtk_set_handler(neww, FBTK_CBT_CLICK, click, pw);
	fbtk_set_handler(neww, FBTK_CBT_POINTERENTER, fbtk_set_ptr, &hand_image);

	return neww;
}

/*
 * Local Variables:
 * c-basic-offset:8
 * End:
 */

void
fbtk_set_bg(fbtk_widget_t *widget, colour bg)
{
	if (widget == NULL)
		return;
	widget->bg = bg;
	fbtk_request_redraw(widget);
}

void
fbtk_set_fg(fbtk_widget_t *widget, colour fg)
{
	if (widget == NULL)
		return;
	widget->fg = fg;
	fbtk_request_redraw(widget);
}
