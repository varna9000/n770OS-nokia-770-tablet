/*
 * Copyright 2010 Vincent Sanders <vince@simtec.co.uk>
 *
 * Framebuffer windowing toolkit event processing.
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

#include <sys/types.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include <poll.h>
#include "framebuffer/gui.h"

static int n770_ev_fds[4] = { -1, -1, -1, -1 };
static int n770_ev_cnt = 0;
static bool n770_ev_inited = false;

static void n770_init_hw_keys(void)
{
	int idx;
	if (n770_ev_inited)
		return;
	n770_ev_inited = true;
	for (idx = 0; idx < 8 && n770_ev_cnt < 4; idx++) {
		char spath[64], dpath[32], name[64];
		FILE *f;
		snprintf(spath, sizeof(spath), "/sys/class/input/event%d/device/name", idx);
		f = fopen(spath, "r");
		if (!f)
			continue;
		name[0] = '\0';
		if (fgets(name, sizeof(name), f) != NULL) {
			if (strstr(name, "keypad") || strstr(name, "pwrbutton") || strstr(name, "keyboard")) {
				int fd;
				snprintf(dpath, sizeof(dpath), "/dev/input/event%d", idx);
				fd = open(dpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
				if (fd >= 0) {
					int rc = ioctl(fd, EVIOCGRAB, (void *)1);
					n770_ev_fds[n770_ev_cnt++] = fd;
					fprintf(stderr, "[n770] opened %s (%s) fd=%d grab_rc=%d\n", dpath, name, fd, rc);
				}
			}
		}
		fclose(f);
	}
	fflush(stderr);
}

static uint64_t n770_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint64_t n770_pwr_down_ms = 0;
static bool n770_pwr_held = false;
static bool n770_pwr_long_fired = false;

static bool n770_poll_hw_keys(struct fbtk_widget_s *root)
{
	struct input_event ev[8];
	bool handled = false;
	uint64_t now = n770_now_ms();
	int i;

	n770_init_hw_keys();
	for (i = 0; i < n770_ev_cnt; i++) {
		ssize_t n;
		if (n770_ev_fds[i] < 0)
			continue;
		while ((n = read(n770_ev_fds[i], ev, sizeof(ev))) > 0) {
			int count = n / (int)sizeof(struct input_event);
			int j;
			for (j = 0; j < count; j++) {
				if (ev[j].type != EV_KEY)
					continue;
				fprintf(stderr, "[n770] EV_KEY fd=%d code=%u val=%d\n", n770_ev_fds[i], ev[j].code, ev[j].value);
				fflush(stderr);
				if (ev[j].code == KEY_POWER) {
					if (ev[j].value == 1) {
						n770_pwr_down_ms = now;
						n770_pwr_held = true;
						n770_pwr_long_fired = false;
					} else if (ev[j].value == 0) {
						if (n770_pwr_held && !n770_pwr_long_fired) {
							gui_handle_hw_key(root, KEY_POWER);
							handled = true;
						}
						n770_pwr_held = false;
						n770_pwr_long_fired = false;
					}
					continue;
				}
				if (ev[j].value == 1 || ev[j].value == 2) {
					if (ev[j].value == 1 ||
					    ev[j].code == KEY_UP || ev[j].code == KEY_DOWN ||
					    ev[j].code == KEY_LEFT || ev[j].code == KEY_RIGHT ||
					    ev[j].code == KEY_F7 || ev[j].code == KEY_F8) {
						gui_handle_hw_key(root, ev[j].code);
						handled = true;
					}
				}
			}
		}
	}
	if (n770_pwr_held && !n770_pwr_long_fired && (now - n770_pwr_down_ms) >= 2500ULL) {
		n770_pwr_long_fired = true;
		sync();
		if (system("poweroff &") != 0) { /* best effort */ }
	}
	return handled;
}

#include <libnsfb.h>
#include <libnsfb_plot.h>
#include <libnsfb_plot_util.h>
#include <libnsfb_event.h>
#include <libnsfb_cursor.h>

#include "utils/utils.h"
#include "utils/log.h"
#include "netsurf/browser_window.h"
#include "netsurf/keypress.h"

#include "framebuffer/gui.h"
#include "framebuffer/fbtk.h"
#include "framebuffer/image_data.h"

#include "widget.h"

/* exported function documented in fbtk.h */
void
fbtk_input(fbtk_widget_t *root, nsfb_event_t *event)
{
	fbtk_widget_t *input;

	root = fbtk_get_root_widget(root);

	/* obtain widget with input focus */
	input = root->u.root.input;
	if (input == NULL) {
		NSLOG(netsurf, INFO, "No widget has input focus.");
		return; /* no widget with input */
	}

	fbtk_post_callback(input, FBTK_CBT_INPUT, event);
}

/* exported function documented in fbtk.h */
void
fbtk_click(fbtk_widget_t *widget, nsfb_event_t *event)
{
	fbtk_widget_t *root;
	fbtk_widget_t *clicked;
	nsfb_bbox_t cloc;
	int x, y;

	/* ensure we have the root widget */
	root = fbtk_get_root_widget(widget);

	nsfb_cursor_loc_get(root->u.root.fb, &cloc);

	if (root->u.root.grabbed != NULL && event->type == NSFB_EVENT_KEY_UP) {
		clicked = root->u.root.grabbed;
	} else {
		clicked = fbtk_get_widget_at(root, cloc.x0, cloc.y0);
	}

	if (clicked == NULL)
		return;

	if (fbtk_get_handler(clicked, FBTK_CBT_INPUT) != NULL) {
		fbtk_set_focus(clicked);
	}

	x = fbtk_get_absx(clicked);
	y = fbtk_get_absy(clicked);

	NSLOG(netsurf, DEEPDEBUG, "clicked %p at %d,%d", clicked, x, y);

	/* post the click */
	fbtk_post_callback(clicked, FBTK_CBT_CLICK, event, cloc.x0 - x, cloc.y0 - y);
}

/* exported function documented in fbtk.h */
bool
fbtk_tgrab_pointer(fbtk_widget_t *widget)
{
	fbtk_widget_t *root;

	/* ensure we have the root widget */
	root = fbtk_get_root_widget(widget);

	if (root->u.root.grabbed == widget) {
		/* release pointer grab */
		root->u.root.grabbed = NULL;
		return true;
	} else if (root->u.root.grabbed == NULL) {
		/* set pointer grab */
		root->u.root.grabbed = widget;
		return true;
	}
	/* pointer was already grabbed */
	return false;
}

/* exported function documented in fbtk.h */
void
fbtk_warp_pointer(fbtk_widget_t *widget, int x, int y, bool relative)
{
	fbtk_widget_t *root;
	fbtk_widget_t *moved;
	nsfb_bbox_t cloc;

	/* ensure we have the root widget */
	root = fbtk_get_root_widget(widget);

	if (relative) {
		nsfb_cursor_loc_get(root->u.root.fb, &cloc);
		cloc.x0 += x;
		cloc.y0 += y;
	} else {
		cloc.x0 = x;
		cloc.y0 = y;
	}

	/* ensure cursor location lies within the root widget */
	if (cloc.x0 < root->x)
		cloc.x0 = root->x;
	if (cloc.x0 >= (root->x + root->width))
		cloc.x0 = (root->x + root->width) - 1;
	if (cloc.y0 < root->y)
		cloc.y0 = root->y;
	if (cloc.y0 >= (root->y + root->height))
		cloc.y0 = (root->y + root->height) - 1;

	/* Never let a stale browser drag grab hijack touches inside the visible OSK */
	if (root->u.root.grabbed != NULL && osk_is_visible() &&
	    cloc.y0 >= (root->height - 228)) {
		root->u.root.grabbed = NULL;
	}

	if (root->u.root.grabbed == NULL) {
		moved = fbtk_get_widget_at(root, cloc.x0, cloc.y0);

		/* Hide cursor before moving onto touch-only widgets (OSK, @K, @M, menu)
		 * so the pointer never flickers over them for even a single frame. */
		if (moved != NULL &&
		    moved->callback[FBTK_CBT_POINTERENTER] == fbtk_hide_ptr) {
			fbtk_hide_cursor_now(moved);
		}

		/* update the pointer cursor */
		nsfb_cursor_loc_set(root->u.root.fb, &cloc);

		x = fbtk_get_absx(moved);
		y = fbtk_get_absy(moved);

		/* post enter and leaving messages */
		if (moved != root->u.root.prev) {
			fbtk_post_callback(root->u.root.prev, FBTK_CBT_POINTERLEAVE);
			root->u.root.prev = moved;
			fbtk_post_callback(root->u.root.prev, FBTK_CBT_POINTERENTER);
		}
	} else {
		/* pointer movement has been grabbed by a widget */
		moved = root->u.root.grabbed;

		/* ensure pointer remains within widget boundary */
		x = fbtk_get_absx(moved);
		y = fbtk_get_absy(moved);

		if (cloc.x0 < x)
			cloc.x0 = x;
		if (cloc.y0 < y)
			cloc.y0 = y;
		if (cloc.x0 > (x + moved->width))
			cloc.x0 = (x + moved->width);
		if (cloc.y0 > (y + moved->height))
			cloc.y0 = (y + moved->height);

		/* update the pointer cursor */
		nsfb_cursor_loc_set(root->u.root.fb, &cloc);
	}

	/* post the movement */
	fbtk_post_callback(moved, FBTK_CBT_POINTERMOVE, cloc.x0 - x, cloc.y0 - y);

}

/* exported function documented in fbtk.h */
bool
fbtk_event(fbtk_widget_t *root, nsfb_event_t *event, int timeout)
{
	nsfb_bbox_t cloc;
	bool unused = false; /* is the event available */
	bool move_pointer = false; /* whether pointer move events occured */

	/* ensure we have the root widget */
	root = fbtk_get_root_widget(root);

	osk_tick();

	if (n770_poll_hw_keys(root)) {
		return false;
	}

	do {
		/* Always poll SDL non-blocking so SDL_WaitEvent/AddTimer can never stall hw keys */
		if (nsfb_event(root->u.root.fb, event, 0) == false) {
			if (move_pointer) {
				fbtk_warp_pointer(root, cloc.x0, cloc.y0,
						false);
				return false;
			}
			if (timeout != 0) {
				/* Use usleep (clock_nanosleep) — NEVER blocking poll(timeout>0) which hits
				 * ~900ms OMAP1 32KHz timer slack stalls on Linux 6.12! */
				int max_pms = osk_is_visible() ? 4 : 8;
				int pms = (timeout < 0 || timeout > max_pms) ? max_pms : timeout;
				usleep((useconds_t)(pms * 1000));
				n770_poll_hw_keys(root);
				osk_tick();
			}
			return false;
		}

		if (move_pointer && event->type != NSFB_EVENT_MOVE_RELATIVE &&
				event->type != NSFB_EVENT_MOVE_ABSOLUTE) {
			/* Flush the movements */
			fbtk_warp_pointer(root, cloc.x0, cloc.y0, false);

		} else if (!move_pointer &&
				event->type == NSFB_EVENT_MOVE_RELATIVE) {
			/* Get current pointer coords */
			nsfb_cursor_loc_get(root->u.root.fb, &cloc);
		}

		switch (event->type) {
		case NSFB_EVENT_KEY_DOWN:
		case NSFB_EVENT_KEY_UP:
			if ((event->value.keycode >= NSFB_KEY_MOUSE_1) &&
			    (event->value.keycode <= NSFB_KEY_MOUSE_5)) {
				fbtk_click(root, event);
			} else {
				fbtk_input(root, event);
			}
			break;

		case NSFB_EVENT_CONTROL:
			unused = true;
			break;

		case NSFB_EVENT_MOVE_RELATIVE:
			/* Consecutive move events are consolidated into a
			 * single pointer warp */
			move_pointer = true;
			cloc.x0 += event->value.vector.x;
			cloc.y0 += event->value.vector.y;
			timeout = 0;
			break;

		case NSFB_EVENT_MOVE_ABSOLUTE:
			/* Consecutive move events are consolidated into a
			 * single pointer warp */
			move_pointer = true;
			cloc.x0 = event->value.vector.x;
			cloc.y0 = event->value.vector.y;
			timeout = 0;
			break;

		case NSFB_EVENT_RESIZE:
			/* Try to resize framebuffer */
			gui_resize(root,
					event->value.resize.w,
					event->value.resize.h);
			break;

		default:
			break;
		}
	} while (event->type == NSFB_EVENT_MOVE_RELATIVE ||
			event->type == NSFB_EVENT_MOVE_ABSOLUTE);
	return unused;
}

static int keymap[] = {
	/* 0    1    2    3    4    5    6    7    8    9               */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,   8,   9, /*   0 -   9 */
	-1,  -1,  -1,  13,  -1,  -1,  -1,  -1,  -1,  -1, /*  10 -  19 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  27,  -1,  -1, /*  20 -  29 */
	-1,  -1, ' ', '!', '"', '#', '$',  -1, '&','\'', /*  30 -  39 */
	'(', ')', '*', '+', ',', '-', '.', '/', '0', '1', /*  40 -  49 */
	'2', '3', '4', '5', '6', '7', '8', '9', ':', ';', /*  50 -  59 */
	'<', '=', '>', '?', '@',  -1,  -1,  -1,  -1,  -1, /*  60 -  69 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1, /*  70 -  79 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1, /*  80 -  89 */
	-1, '[','\\', ']', '~', '_', '`', 'a', 'b', 'c', /*  90 -  99 */
	'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', /* 100 - 109 */
	'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', /* 110 - 119 */
	'x', 'y', 'z',  -1,  -1,  -1,  -1,  -1,  -1,  -1, /* 120 - 129 */
};

static int sh_keymap[] = {
	/* 0    1    2    3    4    5    6    7    8    9               */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,   8,   9, /*   0 -   9 */
	-1,  -1,  -1,  13,  -1,  -1,  -1,  -1,  -1,  -1, /*  10 -  19 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  27,  -1,  -1, /*  20 -  29 */
	-1,  -1, ' ', '!', '"', '~', '$',  -1, '&', '@', /*  30 -  39 */
	'(', ')', '*', '+', '<', '_', '>', '?', ')', '!', /*  40 -  49 */
	'"', 243, '$', '%', '^', '&', '*', '(', ';', ':', /*  50 -  59 */
	'<', '+', '>', '?', '@',  -1,  -1,  -1,  -1,  -1, /*  60 -  69 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1, /*  70 -  79 */
	-1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1, /*  80 -  89 */
	-1, '{', '|', '}', '~', '_', 254, 'A', 'B', 'C', /*  90 -  99 */
	'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', /* 100 - 109 */
	'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', /* 110 - 119 */
	'X', 'Y', 'Z',  -1,  -1,  -1,  -1,  -1,  -1,  -1, /* 120 - 129 */
};


/* exported function documented in fbtk.h */
int
fbtk_keycode_to_ucs4(int code, fbtk_modifier_type mods)
{
	int ucs4 = -1;

	if (mods & FBTK_MOD_LSHIFT || mods & FBTK_MOD_RSHIFT) {
		if ((code >= 0) && (code < (int) NOF_ELEMENTS(sh_keymap)))
			ucs4 = sh_keymap[code];

	} else if (mods == FBTK_MOD_CLEAR) {
		if ((code >= 0) && (code < (int) NOF_ELEMENTS(keymap)))
			ucs4 = keymap[code];

	} else if (mods & FBTK_MOD_LCTRL || mods & FBTK_MOD_RCTRL) {
		switch (code) {
		case NSFB_KEY_a:
			ucs4 = NS_KEY_SELECT_ALL;
			break;

		case NSFB_KEY_c:
			ucs4 = NS_KEY_COPY_SELECTION;
			break;

		case NSFB_KEY_u:
			ucs4 = NS_KEY_DELETE_LINE;
			break;

		case NSFB_KEY_v:
			ucs4 = NS_KEY_PASTE;
			break;

		case NSFB_KEY_x:
			ucs4 = NS_KEY_CUT_SELECTION;
			break;

		case NSFB_KEY_z:
			ucs4 = NS_KEY_CLEAR_SELECTION;
			break;
		default:
			break;
		}
	}
	return ucs4;
}

/*
 * Local Variables:
 * c-basic-offset:8
 * End:
 */
