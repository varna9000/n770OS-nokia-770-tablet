/*
 * n770-ytplay — Hardware-accelerated FFmpeg + ALSA + Epson HWA742 video/audio player
 * engineered specifically for Nokia 770 (OMAP1710 ARM926EJ-S @ 252 MHz, 64 MB RAM,
 * Epson HWA742 800x480 LCD, TI TLV320AIC23B codec, p54spi Wi-Fi).
 *
 * Key Nokia 770 hardware optimizations:
 *   1. ALSA DMA buffer strictly < 64 KB (57,344 B = 14,336 frames) to avoid the
 *      OMAP1710 16-bit sDMA CSAC wrap bug that causes phantom XRUNs every ~371 ms.
 *   2. Decoupled 3-thread architecture with a 768 KB (~4.45 s) PCM ring buffer:
 *        - Thread 1 (Audio Producer): HTTPS/TLS + aac_fixed decode + burst-then-sleep
 *        - Thread 2 (ALSA Consumer, SCHED_FIFO): zero network/decode, pure DMA feeder
 *        - Thread 3 (Main): H.264 decode + HWA742 hardware YUV422 2x double + input/OSD
 *   3. Epson HWA742 hardware YUV422 -> RGB565 + hardware 2x interpolated scaling
 *      (OMAPFB_COLOR_YUV422 | OMAPFB_FORMAT_FLAG_DOUBLE, no TEARSYNC): 72 KB/frame
 *      for 144p -> 512x288 (~3 ms DMA) and 192 KB/frame for 240p -> 800x480 (~8 ms DMA),
 *      zero CPU YUV->RGB conversion!
 *   4. Compact 5.5 KB L1-friendly software RGB565 fallback (3x/2x/1x) via Fullscreen key.
 *
 * Cross-compile:
 *   arm-buildroot-linux-musleabi-gcc -O3 -mcpu=arm926ej-s -marm -fomit-frame-pointer \
 *       -fno-pie -no-pie -Wall -o n770-ytplay n770_ytplay.c \
 *       -lavformat -lavcodec -lavutil -lswresample -lasound -lpthread -lm
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>

#include <alsa/asoundlib.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>

#define SCR_W 800
#define SCR_H 480

#define OSD_TOP_H 44
#define OSD_BOT_H 54

/* 1.5 MB PCM ring buffer (393,216 stereo S16_LE frames = ~8.9 s @ 44.1 kHz) */
#define PCM_RING_FRAMES 393216U

/* 512 KB / 384-packet compressed H.264 video buffer (~15-40 s of 144p/240p!) */
#define VPKT_Q_CAP      384U
#define VPKT_MAX_BYTES  524288U

/* RGB565 color helpers */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xF8) >> 3)))
#define COL_BG      RGB565(0x0D, 0x11, 0x17)
#define COL_BAR     RGB565(0x16, 0x1E, 0x2B)
#define COL_CARD    RGB565(0x1A, 0x23, 0x32)
#define COL_BORDER  RGB565(0x2B, 0x3A, 0x4E)
#define COL_ACCENT  RGB565(0xEF, 0x44, 0x44)
#define COL_BLUE    RGB565(0x3B, 0x82, 0xF6)
#define COL_TEXT    RGB565(0xF0, 0xF6, 0xFC)
#define COL_MUTED   RGB565(0x8F, 0xA3, 0xB8)
#define COL_GREEN   RGB565(0x22, 0xC5, 0x5E)

/* Minimal crisp 5x7 ASCII font (32..126) */
static const uint8_t font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},{0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40},{0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},{0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00},{0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},{0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},{0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08},
};

/* Compact 5.5 KB L1-friendly BT.601 YUV -> RGB565 LUTs (7-bit pre-shifted, zero loss!) */
static int16_t lut_y[256];
static int16_t lut_vr[256];
static int16_t lut_vg[256];
static int16_t lut_ug[256];
static int16_t lut_ub[256];
static uint16_t clip_r5[512]; /* offset +192 -> (r & 0xF8) << 8 */
static uint16_t clip_g6[512]; /* offset +192 -> (g & 0xFC) << 3 */
static uint16_t clip_b5[512]; /* offset +192 -> (b >> 3) */

static void init_yuv_luts(void)
{
    for (int i = 0; i < 256; i++) {
        int y = i - 16;
        if (y < 0) y = 0;
        lut_y[i]  = (int16_t)(((298 * y + 256) >> 9) + 192);
        int d = i - 128;
        lut_vr[i] = (int16_t)((409 * d) >> 9);
        lut_vg[i] = (int16_t)((-208 * d) >> 9);
        lut_ug[i] = (int16_t)((-100 * d) >> 9);
        lut_ub[i] = (int16_t)((516 * d) >> 9);
    }
    for (int i = 0; i < 512; i++) {
        int v = (i - 192) << 1;
        if (v < 0) v = 0;
        else if (v > 255) v = 255;
        clip_r5[i] = (uint16_t)((v & 0xF8) << 8);
        clip_g6[i] = (uint16_t)((v & 0xFC) << 3);
        clip_b5[i] = (uint16_t)(v >> 3);
    }
}

/* Nokia 770 Epson HWA742 / omapfb hardware ioctls */
struct n770_omapfb_update_window {
    uint32_t x, y;
    uint32_t width, height;
    uint32_t format;
    uint32_t out_x, out_y;
    uint32_t out_width, out_height;
    uint32_t reserved[8];
};

#define N770_OMAPFB_SYNC_GFX        _IO('O', 37)
#define N770_OMAPFB_SET_UPDATE_MODE _IOW('O', 40, int)
#define N770_OMAPFB_GET_UPDATE_MODE _IOW('O', 43, int)
#define N770_OMAPFB_UPDATE_WINDOW   _IOW('O', 54, struct n770_omapfb_update_window)
#define N770_OMAPFB_AUTO_UPDATE     1
#define N770_OMAPFB_MANUAL_UPDATE   2
#define N770_OMAPFB_COLOR_RGB565    0
#define N770_OMAPFB_COLOR_YUV422    1
#define N770_OMAPFB_FLAG_DOUBLE     0x0100
/* NEVER use OMAPFB_FORMAT_FLAG_TEARSYNC on mainline Nokia 770: TE IRQ is unwired and stalls sossi! */

/* Global quit signal */
static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void cond_timedwait_ms(pthread_cond_t *cv, pthread_mutex_t *mu, int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    while (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(cv, mu, &ts);
}

/* Framebuffer context */
struct fb_ctx {
    int fd;
    uint16_t *mem;
    int w, h, stride_px;
    size_t map_len;
    bool manual_mode;
    int orig_update_mode;
};

static void fb_sync(struct fb_ctx *fb)
{
    if (fb->manual_mode && fb->fd >= 0)
        ioctl(fb->fd, N770_OMAPFB_SYNC_GFX);
}

static void fb_flush_fmt(struct fb_ctx *fb, int x, int y, int w, int h, uint32_t fmt)
{
    if (!fb->manual_mode || fb->fd < 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb->w) w = fb->w - x;
    if (y + h > fb->h) h = fb->h - y;
    if (x & 1) { x--; w++; }
    if (w & 1) { if (x + w < fb->w) w++; else w--; }
    if (w <= 0 || h <= 0)
        return;

    struct n770_omapfb_update_window win;
    memset(&win, 0, sizeof(win));
    win.x = (uint32_t)x;
    win.y = (uint32_t)y;
    win.width = (uint32_t)w;
    win.height = (uint32_t)h;
    /* omapfb_main.c ignores update if out_width or out_height is 0 */
    win.out_x = win.x;
    win.out_y = win.y;
    win.out_width = win.width;
    win.out_height = win.height;
    win.format = fmt;
    ioctl(fb->fd, N770_OMAPFB_UPDATE_WINDOW, &win);
}

static void fb_flush_rgb(struct fb_ctx *fb, int x, int y, int w, int h)
{
    fb_flush_fmt(fb, x, y, w, h, N770_OMAPFB_COLOR_RGB565);
}

static void fb_fill_rect(struct fb_ctx *fb, int x, int y, int w, int h, uint16_t col)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb->w) w = fb->w - x;
    if (y + h > fb->h) h = fb->h - y;
    if (w <= 0 || h <= 0) return;

    uint32_t col32 = (uint32_t)col | ((uint32_t)col << 16);
    for (int row = y; row < y + h; row++) {
        uint16_t *dst = fb->mem + row * fb->stride_px + x;
        int n = w;
        if (((uintptr_t)dst & 2) && n > 0) { *dst++ = col; n--; }
        uint32_t *d32 = (uint32_t *)dst;
        while (n >= 2) { *d32++ = col32; n -= 2; }
        if (n > 0) *((uint16_t *)d32) = col;
    }
}

static int fb_open(struct fb_ctx *fb)
{
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;

    fb->manual_mode = false;
    fb->orig_update_mode = N770_OMAPFB_AUTO_UPDATE;
    fb->fd = open("/dev/fb0", O_RDWR);
    if (fb->fd < 0) {
        perror("open /dev/fb0");
        return -1;
    }
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(fb->fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        perror("fb ioctl");
        close(fb->fd);
        return -1;
    }
    fb->w = vinfo.xres ? (int)vinfo.xres : SCR_W;
    fb->h = vinfo.yres ? (int)vinfo.yres : SCR_H;
    fb->stride_px = finfo.line_length / 2;
    fb->map_len = (size_t)finfo.line_length * fb->h;
    fb->mem = mmap(NULL, fb->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mem == MAP_FAILED) {
        perror("mmap fb0");
        close(fb->fd);
        return -1;
    }

    int cur_mode = N770_OMAPFB_AUTO_UPDATE;
    if (ioctl(fb->fd, N770_OMAPFB_GET_UPDATE_MODE, &cur_mode) == 0)
        fb->orig_update_mode = cur_mode;
    int man_mode = N770_OMAPFB_MANUAL_UPDATE;
    if (ioctl(fb->fd, N770_OMAPFB_SET_UPDATE_MODE, &man_mode) == 0) {
        fb->manual_mode = true;
        fprintf(stderr, "n770-ytplay: HWA742 manual mode enabled (YUV422+DOUBLE ready)\n");
    }
    return 0;
}

static void fb_close(struct fb_ctx *fb)
{
    if (fb->manual_mode && fb->fd >= 0) {
        /* Reset HWA742 REG[36h]/REG[2Ah]/REG[2Eh] back to RGB565 non-doubled before exit! */
        fb_sync(fb);
        if (fb->mem && fb->mem != MAP_FAILED) {
            fb_fill_rect(fb, 0, 0, fb->w, fb->h, COL_BG);
            fb_flush_rgb(fb, 0, 0, fb->w, fb->h);
            fb_sync(fb);
        }
        int restore = fb->orig_update_mode ? fb->orig_update_mode : N770_OMAPFB_AUTO_UPDATE;
        ioctl(fb->fd, N770_OMAPFB_SET_UPDATE_MODE, &restore);
        fb->manual_mode = false;
    }
    if (fb->mem && fb->mem != MAP_FAILED)
        munmap(fb->mem, fb->map_len);
    if (fb->fd >= 0)
        close(fb->fd);
}

static void fb_draw_char(struct fb_ctx *fb, int x, int y, char ch, uint16_t col, int scale)
{
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t *glyph = font5x7[ch - 32];
    for (int c = 0; c < 5; c++) {
        uint8_t bits = glyph[c];
        for (int r = 0; r < 7; r++) {
            if (bits & (1 << r))
                fb_fill_rect(fb, x + c * scale, y + r * scale, scale, scale, col);
        }
    }
}

static void fb_draw_text(struct fb_ctx *fb, int x, int y, const char *s, uint16_t col, int scale, int max_chars)
{
    int step = 6 * scale;
    for (int i = 0; s[i] && (max_chars <= 0 || i < max_chars); i++) {
        if (x + 5 * scale > fb->w) break;
        fb_draw_char(fb, x, y, s[i], col, scale);
        x += step;
    }
}

/* Input devices (touchscreen + keypad) */
struct input_ctx {
    int touch_fd;
    int key_fds[4];
    int num_keys;
    int cur_raw_x, cur_raw_y;
    bool touching;
    bool tap_ready;
    int tap_x, tap_y;
};

static void input_init(struct input_ctx *in)
{
    memset(in, 0, sizeof(*in));
    in->touch_fd = -1;
    for (int i = 0; i < 4; i++) in->key_fds[i] = -1;

    DIR *d = opendir("/sys/class/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char npath[300], dpath[280], name[128] = {0};
        snprintf(npath, sizeof(npath), "/sys/class/input/%s/device/name", de->d_name);
        FILE *f = fopen(npath, "r");
        if (!f) continue;
        if (!fgets(name, sizeof(name), f)) { fclose(f); continue; }
        fclose(f);
        for (char *p = name; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p += 32;

        snprintf(dpath, sizeof(dpath), "/dev/input/%s", de->d_name);
        if ((strstr(name, "ads7846") || strstr(name, "touch")) && in->touch_fd < 0) {
            int fd = open(dpath, O_RDONLY | O_NONBLOCK);
            if (fd >= 0) {
                ioctl(fd, EVIOCGRAB, 1);
                in->touch_fd = fd;
            }
        } else if ((strstr(name, "keypad") || strstr(name, "pwr") || strstr(name, "power")) && in->num_keys < 4) {
            int fd = open(dpath, O_RDONLY | O_NONBLOCK);
            if (fd >= 0) {
                ioctl(fd, EVIOCGRAB, 1);
                in->key_fds[in->num_keys++] = fd;
            }
        }
    }
    closedir(d);
}

static void input_close(struct input_ctx *in)
{
    if (in->touch_fd >= 0) {
        ioctl(in->touch_fd, EVIOCGRAB, 0);
        close(in->touch_fd);
    }
    for (int i = 0; i < in->num_keys; i++) {
        if (in->key_fds[i] >= 0) {
            ioctl(in->key_fds[i], EVIOCGRAB, 0);
            close(in->key_fds[i]);
        }
    }
}

/* Map ADS7846 raw coordinates using Nokia 770 calibration (3850, 3675 -> 250, 295) */
static int map_touch_x(int raw)
{
    int x = ((3850 - raw) * SCR_W) / (3850 - 250);
    if (x < 0) x = 0;
    if (x >= SCR_W) x = SCR_W - 1;
    return x;
}

static int map_touch_y(int raw)
{
    int y = ((3675 - raw) * SCR_H) / (3675 - 295);
    if (y < 0) y = 0;
    if (y >= SCR_H) y = SCR_H - 1;
    return y;
}

static int input_poll(struct input_ctx *in)
{
    struct input_event ev;
    int key_out = 0;

    for (int i = 0; i < in->num_keys; i++) {
        while (read(in->key_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY && ev.value == 1)
                key_out = ev.code;
        }
    }

    if (in->touch_fd >= 0) {
        while (read(in->touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X) in->cur_raw_x = ev.value;
                else if (ev.code == ABS_Y) in->cur_raw_y = ev.value;
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                if (ev.value == 1) {
                    in->touching = true;
                } else if (ev.value == 0 && in->touching) {
                    in->touching = false;
                    in->tap_x = map_touch_x(in->cur_raw_x);
                    in->tap_y = map_touch_y(in->cur_raw_y);
                    in->tap_ready = true;
                }
            }
        }
    }
    return key_out;
}

/* ALSA Hardware Mixer helper (TLV320AIC23 "Digital" controls LHPOUT/RHPOUT headphones;
 * built-in speaker uses fixed-level LOUT/ROUT so speaker volume is scaled instantaneously in DSP!) */
#define N770_VOL_PATH     "/etc/n770_volume"
#define N770_VOL_TMP_PATH "/etc/n770_volume.tmp"
static volatile int g_vol_pct = 65;
static int g_vol_saved = -1;
static bool g_vol_dirty = false;
static int64_t g_vol_dirty_ts = 0;
static bool g_has_hw_mixer = false;

static int load_persisted_volume(void)
{
    int pct = 65;
    FILE *f = fopen(N770_VOL_PATH, "r");
    if (f) {
        int v = 65;
        if (fscanf(f, "%d", &v) == 1) {
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            pct = v;
        }
        fclose(f);
    }
    g_vol_pct = pct;
    g_vol_saved = pct;
    g_vol_dirty = false;
    return pct;
}

static void save_persisted_volume(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (pct == g_vol_saved) {
        g_vol_dirty = false;
        return;
    }
    FILE *f = fopen(N770_VOL_TMP_PATH, "w");
    if (!f) return;
    int nw = fprintf(f, "%d\n", pct);
    int rc = fclose(f);
    if (nw > 0 && rc == 0 && rename(N770_VOL_TMP_PATH, N770_VOL_PATH) == 0) {
        g_vol_saved = pct;
        g_vol_dirty = false;
        return;
    }
    unlink(N770_VOL_TMP_PATH);
}

static void maybe_flush_persisted_volume(int64_t now)
{
    if (g_vol_dirty && (now - g_vol_dirty_ts) >= 1500000LL)
        save_persisted_volume(g_vol_pct);
}

static bool alsa_headphones_plugged(void)
{
    snd_ctl_t *ctl = NULL;
    if (snd_ctl_open(&ctl, "hw:0", 0) < 0)
        return false;

    snd_ctl_elem_id_t *id;
    snd_ctl_elem_value_t *val;
    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_value_alloca(&val);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
    snd_ctl_elem_id_set_name(id, "Headphone Jack Switch");
    snd_ctl_elem_value_set_id(val, id);

    bool plugged = false;
    if (snd_ctl_elem_read(ctl, val) == 0)
        plugged = snd_ctl_elem_value_get_boolean(val, 0) != 0;

    snd_ctl_close(ctl);
    return plugged;
}

static int alsa_set_volume_mode(int pct, bool hp_plugged)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_vol_pct = pct;
    if (pct != g_vol_saved) {
        g_vol_dirty = true;
        g_vol_dirty_ts = now_us();
    }

    snd_mixer_t *handle = NULL;
    if (snd_mixer_open(&handle, 0) < 0) return -1;
    if (snd_mixer_attach(handle, "default") < 0 ||
        snd_mixer_selem_register(handle, NULL, NULL) < 0 ||
        snd_mixer_load(handle) < 0) {
        snd_mixer_close(handle);
        return -1;
    }

    static const char *names[] = { "Digital", "Master", "PCM", "Headphone", NULL };
    snd_mixer_elem_t *elem = NULL;
    for (int i = 0; names[i] && !elem; i++) {
        snd_mixer_selem_id_t *sid;
        snd_mixer_selem_id_alloca(&sid);
        snd_mixer_selem_id_set_index(sid, 0);
        snd_mixer_selem_id_set_name(sid, names[i]);
        elem = snd_mixer_find_selem(handle, sid);
    }

    if (elem && snd_mixer_selem_has_playback_volume(elem)) {
        long minv = 0, maxv = 127;
        snd_mixer_selem_get_playback_volume_range(elem, &minv, &maxv);
        long val;
        if (!hp_plugged) {
            /* Built-in 16mm speaker: pin codec hardware gain to MAX (127 = +6 dB) to avoid
             * double-attenuation; g_vol_pct scales speaker loudness instantaneously in DSP! */
            val = (pct == 0) ? minv : maxv;
        } else {
            /* 3.5mm headphones: safe hardware headphone amp range 75..121 (-46 dB .. 0 dB) */
            long hp_min = (maxv == 127 && minv == 0) ? 75 : minv;
            long hp_max = (maxv == 127 && minv == 0) ? 121 : maxv;
            val = (pct == 0) ? minv : (hp_min + ((hp_max - hp_min) * pct) / 100);
        }
        snd_mixer_selem_set_playback_volume_all(elem, val);
        g_has_hw_mixer = true;
    }

    snd_mixer_close(handle);
    return 0;
}

/* Decoupled PCM ring buffer between Audio Producer (net+decode) and ALSA Consumer (DMA) */
struct pcm_ring {
    int16_t *data; /* PCM_RING_FRAMES * 2 stereo S16_LE samples */
    uint32_t rpos;
    uint32_t wpos;
    uint32_t count;
    uint32_t prebuf_frames;
    int64_t  head_pts_us;
    bool     pts_valid;
    bool     buffering;
    int      flush_gen;
    pthread_mutex_t mu;
    pthread_cond_t  can_read;
    pthread_cond_t  can_write;
};

/* Decoupled compressed H.264 packet queue between Video Reader (net/TLS) and Video Decoder/Display */
struct vpkt_queue {
    AVPacket *pkts[VPKT_Q_CAP];
    uint32_t  rpos;
    uint32_t  wpos;
    uint32_t  count;
    uint32_t  bytes;
    int       flush_gen;
    bool      inited;
    pthread_mutex_t mu;
    pthread_cond_t  can_read;
    pthread_cond_t  can_write;
};

/* Shared A/V Player Context */
struct player_state {
    const char *video_url;
    const char *audio_url;
    const char *user_agent;
    const char *title;
    bool audio_only;
    bool dual_stream;

    struct fb_ctx fb;
    struct input_ctx input;
    struct pcm_ring ring;
    struct vpkt_queue vq;

    /* Sync & control */
    pthread_mutex_t lock;
    volatile bool startup_hold;
    volatile bool paused;
    volatile bool audio_eof;
    volatile bool video_eof;
    volatile bool has_audio;
    volatile bool audio_started;
    volatile int64_t audio_clock_us;
    volatile int64_t audio_clock_ts;
    volatile int64_t duration_us;
    volatile int64_t seek_target_us;
    volatile int audio_seek_gen;
    volatile int video_seek_gen;
    volatile int seek_gen;

    /* OSD & rendering state */
    int64_t osd_until_us;
    int64_t last_osd_draw_us;
    bool    osd_dirty;
    int     scale_mode; /* 0 = HW-Full (fit 800x480), 1 = HW-Stretch (800x480), 2 = HW-2x, 3 = SW-1x */
    bool    yuv_swap;   /* false = YUYV (S1D13742 Fig 13-5), true = UYVY (KEY_F4 toggles) */
    int     vid_w, vid_h;
    int     lut_sw, lut_hw_w;
    uint16_t sx_lut[400];
    int     fps_disp;
    int     dropped_frames;
    int     alsa_xruns;

    /* Audio context */
    AVFormatContext *afmt;
    AVCodecContext  *actx;
    int astream_idx;
    SwrContext      *swr;
    int swr_in_rate;
    int swr_in_fmt;
    int swr_in_ch;
    snd_pcm_t       *pcm;
    int audio_rate;
    volatile bool    hp_plugged;
    pthread_t        audio_prod_tid;
    pthread_t        audio_cons_tid;
    bool             audio_prod_started;
    bool             audio_cons_started;

    /* Video context */
    AVFormatContext *vfmt;
    AVCodecContext  *vctx;
    int vstream_idx;
    pthread_t        video_read_tid;
    bool             video_read_started;
};

static int interrupt_cb(void *opaque)
{
    (void)opaque;
    return g_quit ? 1 : 0;
}

static AVDictionary *make_http_opts(const char *ua)
{
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "reconnect", "1", 0);
    av_dict_set(&opts, "reconnect_streamed", "1", 0);
    av_dict_set(&opts, "reconnect_delay_max", "3", 0);
    av_dict_set(&opts, "rw_timeout", "12000000", 0);
    av_dict_set(&opts, "tls_verify", "0", 0);
    av_dict_set(&opts, "multiple_requests", "1", 0);
    av_dict_set(&opts, "http_persistent", "1", 0);
    av_dict_set(&opts, "icy", "0", 0);
    av_dict_set(&opts, "buffer_size", "65536", 0);
    if (ua && ua[0])
        av_dict_set(&opts, "user_agent", ua, 0);
    return opts;
}

static void reset_audio_clock(struct player_state *ps, int64_t clk_us)
{
    pthread_mutex_lock(&ps->lock);
    ps->audio_clock_us = clk_us;
    ps->audio_clock_ts = 0;
    pthread_mutex_unlock(&ps->lock);
}

static void update_audio_clock_monotonic(struct player_state *ps, int64_t clk_us, int64_t ts_us)
{
    pthread_mutex_lock(&ps->lock);
    if (ps->audio_clock_ts == 0 || clk_us >= ps->audio_clock_us) {
        ps->audio_clock_us = clk_us;
        ps->audio_clock_ts = ts_us;
    } else {
        /* Never jump backwards; hold clock steady until hardware delay catches up */
        ps->audio_clock_ts = ts_us;
    }
    pthread_mutex_unlock(&ps->lock);
}

static int64_t get_master_clock_us(struct player_state *ps)
{
    int64_t clk, ts;
    pthread_mutex_lock(&ps->lock);
    clk = ps->audio_clock_us;
    ts  = ps->audio_clock_ts;
    pthread_mutex_unlock(&ps->lock);

    if (ps->has_audio && ts > 0) {
        if (ps->paused || ps->ring.buffering)
            return clk;
        int64_t dt = now_us() - ts;
        if (dt < 0) dt = 0;
        if (dt > 250000) dt = 250000;
        return clk + dt;
    }
    return clk;
}

static void wake_audio_threads(struct player_state *ps)
{
    if (ps->has_audio) {
        pthread_mutex_lock(&ps->ring.mu);
        pthread_cond_broadcast(&ps->ring.can_read);
        pthread_cond_broadcast(&ps->ring.can_write);
        pthread_mutex_unlock(&ps->ring.mu);
    }
    if (ps->vq.inited) {
        pthread_mutex_lock(&ps->vq.mu);
        pthread_cond_broadcast(&ps->vq.can_read);
        pthread_cond_broadcast(&ps->vq.can_write);
        pthread_mutex_unlock(&ps->vq.mu);
    }
}

static int vq_init(struct vpkt_queue *q)
{
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->can_read, NULL);
    pthread_cond_init(&q->can_write, NULL);
    q->inited = true;
    return 0;
}

static void vq_flush_locked(struct vpkt_queue *q)
{
    while (q->count > 0) {
        AVPacket *p = q->pkts[q->rpos];
        q->pkts[q->rpos] = NULL;
        if (p) av_packet_free(&p);
        q->rpos = (q->rpos + 1U) % VPKT_Q_CAP;
        q->count--;
    }
    q->rpos = 0;
    q->wpos = 0;
    q->bytes = 0;
    q->flush_gen++;
    pthread_cond_broadcast(&q->can_read);
    pthread_cond_broadcast(&q->can_write);
}

static void vq_destroy(struct vpkt_queue *q)
{
    if (!q->inited) return;
    pthread_mutex_lock(&q->mu);
    vq_flush_locked(q);
    pthread_mutex_unlock(&q->mu);
    pthread_cond_destroy(&q->can_read);
    pthread_cond_destroy(&q->can_write);
    pthread_mutex_destroy(&q->mu);
    q->inited = false;
}

/* Thread 3: Dedicated Video Network Reader (decouples SPI Wi-Fi/TLS from H.264 decode & display!) */
static void *video_reader_fn(void *arg)
{
    struct player_state *ps = (struct player_state *)arg;
    struct vpkt_queue *q = &ps->vq;
    AVRational vtb = ps->vfmt->streams[ps->vstream_idx]->time_base;

    const uint32_t hi_pkts  = 280;
    const uint32_t lo_pkts  = 140;
    const uint32_t hi_bytes = (VPKT_MAX_BYTES * 3) / 4; /* 384 KB */
    const uint32_t lo_bytes = VPKT_MAX_BYTES / 2;       /* 256 KB */
    bool pacing_sleep = false;
    bool bg_nice = false;
    int yield_cnt = 0;

    while (!g_quit) {
        /* Handle seek exclusively on the reader thread (sole owner of ps->vfmt) */
        if (ps->video_seek_gen != ps->seek_gen) {
            int64_t target = ps->seek_target_us;
            int64_t ts = av_rescale_q(target, AV_TIME_BASE_Q, vtb);
            av_seek_frame(ps->vfmt, ps->vstream_idx, ts, AVSEEK_FLAG_BACKWARD);
            pthread_mutex_lock(&q->mu);
            vq_flush_locked(q);
            pthread_mutex_unlock(&q->mu);
            ps->video_eof = false;
            ps->video_seek_gen = ps->seek_gen;
            pacing_sleep = false;
        }

        /* Burst-then-sleep pacing so SPI Wi-Fi reads don't collide continuously with audio */
        pthread_mutex_lock(&q->mu);
        if (q->count >= hi_pkts || q->bytes >= hi_bytes)
            pacing_sleep = true;
        while ((pacing_sleep && (q->count > lo_pkts || q->bytes > lo_bytes)) ||
               q->count >= VPKT_Q_CAP || q->bytes >= VPKT_MAX_BYTES) {
            if (g_quit || ps->video_seek_gen != ps->seek_gen)
                break;
            cond_timedwait_ms(&q->can_write, &q->mu, 40);
        }
        if (q->count <= lo_pkts && q->bytes <= lo_bytes)
            pacing_sleep = false;
        uint32_t cur_cnt = q->count;
        pthread_mutex_unlock(&q->mu);

        if (g_quit || ps->video_seek_gen != ps->seek_gen)
            continue;

        /* Adaptive thread priority: full speed when filling/low, background nice +6 when healthy
         * so TLS/Wi-Fi prefetch never steals CPU from active H.264 frame decoding! */
        if (!ps->startup_hold && cur_cnt >= 32 && !bg_nice) {
            setpriority(PRIO_PROCESS, 0, 6);
            bg_nice = true;
        } else if ((ps->startup_hold || cur_cnt < 16) && bg_nice) {
            setpriority(PRIO_PROCESS, 0, 0);
            bg_nice = false;
        }

        /* Yield gently when queue already has >2s cushion so H.264 decoder gets steady CPU */
        if (!ps->startup_hold && cur_cnt > 48 && (++yield_cnt & 3) == 0)
            usleep(2000);

        AVPacket *pkt = av_packet_alloc();
        if (!pkt) {
            usleep(10000);
            continue;
        }
        int r = av_read_frame(ps->vfmt, pkt);
        if (r < 0) {
            av_packet_free(&pkt);
            if (r == AVERROR_EOF) {
                ps->video_eof = true;
                pthread_mutex_lock(&q->mu);
                pthread_cond_broadcast(&q->can_read);
                pthread_mutex_unlock(&q->mu);
                usleep(50000);
                continue;
            }
            usleep(10000);
            continue;
        }

        if (pkt->stream_index != ps->vstream_idx) {
            av_packet_free(&pkt);
            continue;
        }

        pthread_mutex_lock(&q->mu);
        if (g_quit || ps->video_seek_gen != ps->seek_gen || q->count >= VPKT_Q_CAP) {
            av_packet_free(&pkt);
        } else {
            q->pkts[q->wpos] = pkt;
            q->wpos = (q->wpos + 1U) % VPKT_Q_CAP;
            q->count++;
            q->bytes += (pkt->size > 0) ? (uint32_t)pkt->size : 0U;
            pthread_cond_signal(&q->can_read);
        }
        pthread_mutex_unlock(&q->mu);
    }

    return NULL;
}

static int ring_init(struct pcm_ring *r, int rate)
{
    memset(r, 0, sizeof(*r));
    r->data = malloc((size_t)PCM_RING_FRAMES * 2 * sizeof(int16_t));
    if (!r->data) return -1;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->can_read, NULL);
    pthread_cond_init(&r->can_write, NULL);
    r->prebuf_frames = (uint32_t)((rate > 0 ? rate : 44100) * 3 / 2); /* 1.5 s pre-buffer */
    if (r->prebuf_frames > PCM_RING_FRAMES / 2)
        r->prebuf_frames = PCM_RING_FRAMES / 2;
    r->buffering = true;
    return 0;
}

static void ring_destroy(struct pcm_ring *r)
{
    if (r->data) {
        free(r->data);
        r->data = NULL;
    }
    pthread_cond_destroy(&r->can_read);
    pthread_cond_destroy(&r->can_write);
    pthread_mutex_destroy(&r->mu);
}

static int open_alsa_pcm(struct player_state *ps, int rate)
{
    static const char *devs[] = { "hw:0,0", "default", "plughw:0,0", NULL };
    snd_pcm_t *pcm = NULL;
    int err = -1;

    for (int i = 0; devs[i]; i++) {
        err = snd_pcm_open(&pcm, devs[i], SND_PCM_STREAM_PLAYBACK, 0);
        if (err == 0) {
            fprintf(stderr, "n770-ytplay: opened ALSA device '%s'\n", devs[i]);
            break;
        }
    }
    if (err < 0 || !pcm) {
        fprintf(stderr, "n770-ytplay: ALSA open failed (%s), continuing without audio\n",
                snd_strerror(err));
        return -1;
    }

    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, 2);

    unsigned int exact_rate = (rate == 48000 || rate == 32000 || rate == 44100)
                              ? (unsigned int)rate : 44100;
    if (snd_pcm_hw_params_set_rate_near(pcm, hw, &exact_rate, 0) < 0) {
        exact_rate = 44100;
        snd_pcm_hw_params_set_rate_near(pcm, hw, &exact_rate, 0);
    }

    /*
     * CRITICAL NOKIA 770 / OMAP1710 FIX:
     * OMAP1710 sDMA CSAC register is 16-bit (64 KB wrap = 16,384 stereo S16_LE frames).
     * Any hardware buffer >= 65,536 bytes wraps CSAC mid-buffer and triggers phantom
     * ALSA XRUNs every ~371 ms! Cap strictly <= 15,360 frames (61,440 bytes < 64 KB),
     * targeting 14,336 frames (57,344 bytes = 325 ms) with 2,048-frame (46.4 ms) periods.
     */
    snd_pcm_uframes_t max_buf = 15360;
    snd_pcm_hw_params_set_buffer_size_max(pcm, hw, &max_buf);

    snd_pcm_uframes_t per_frames = 2048;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &per_frames, 0);

    snd_pcm_uframes_t buf_frames = 14336;
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf_frames);

    if ((err = snd_pcm_hw_params(pcm, hw)) < 0) {
        fprintf(stderr, "n770-ytplay: snd_pcm_hw_params failed: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return -1;
    }

    snd_pcm_hw_params_get_buffer_size(hw, &buf_frames);
    snd_pcm_hw_params_get_period_size(hw, &per_frames, 0);

    snd_pcm_sw_params_t *sw;
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(pcm, sw) == 0 && buf_frames > 0) {
        snd_pcm_uframes_t start_thr = (buf_frames >= 6144) ? 6144 : (buf_frames / 2);
        snd_pcm_sw_params_set_start_threshold(pcm, sw, start_thr);
        snd_pcm_sw_params_set_avail_min(pcm, sw, per_frames > 0 ? per_frames : 2048);
        snd_pcm_sw_params(pcm, sw);
    }

    ps->pcm = pcm;
    ps->audio_rate = (int)exact_rate;
    fprintf(stderr, "n770-ytplay: ALSA ready: %d Hz stereo S16_LE (buf=%lu frames=%lu B, per=%lu)\n",
            ps->audio_rate, (unsigned long)buf_frames,
            (unsigned long)(buf_frames * 4), (unsigned long)per_frames);
    return 0;
}

/* Fast zero-float packed 32-bit integer audio converter (bypasses libswresample on ARM9!) */
static int fast_convert_audio(const AVFrame *frm, int target_rate, int16_t *out_buf, int max_out)
{
    int in_rate = frm->sample_rate;
    int in_ch   = frm->ch_layout.nb_channels;
    int n       = frm->nb_samples;
    int rep     = (in_rate == target_rate) ? 1 : ((in_rate * 2 == target_rate) ? 2 : 0);
    if (rep == 0 || (in_ch != 1 && in_ch != 2) || n * rep > max_out)
        return -1;

    uint32_t *d32 = (uint32_t *)out_buf;

    if (frm->format == AV_SAMPLE_FMT_S32P) {
        const uint32_t *l = (const uint32_t *)frm->extended_data[0];
        const uint32_t *r = (in_ch == 2) ? (const uint32_t *)frm->extended_data[1] : l;
        if (rep == 1) {
            for (int i = 0; i < n; i++) {
                uint32_t ls = l[i] >> 16;
                uint32_t rs = r[i] & 0xFFFF0000U;
                d32[i] = ls | rs;
            }
        } else {
            for (int i = 0; i < n; i++) {
                uint32_t pack = (l[i] >> 16) | (r[i] & 0xFFFF0000U);
                d32[i * 2]     = pack;
                d32[i * 2 + 1] = pack;
            }
        }
        return n * rep;
    } else if (frm->format == AV_SAMPLE_FMT_S16P) {
        const uint16_t *l = (const uint16_t *)frm->extended_data[0];
        const uint16_t *r = (in_ch == 2) ? (const uint16_t *)frm->extended_data[1] : l;
        if (rep == 1) {
            for (int i = 0; i < n; i++)
                d32[i] = (uint32_t)l[i] | ((uint32_t)r[i] << 16);
        } else {
            for (int i = 0; i < n; i++) {
                uint32_t pack = (uint32_t)l[i] | ((uint32_t)r[i] << 16);
                d32[i * 2]     = pack;
                d32[i * 2 + 1] = pack;
            }
        }
        return n * rep;
    } else if (frm->format == AV_SAMPLE_FMT_S16 && in_ch == 2 && rep == 1) {
        memcpy(out_buf, frm->extended_data[0], (size_t)n * 4);
        return n;
    }
    return -1;
}

/*
 * Nokia 770 (SU-18) built-in 16mm mono speaker DSP pass (verified from SU-18 Schematic Page 9):
 *   - Speaker amp N4140 (TPA2010D1) is wired DIFFERENTIALLY across TLV320AIC23B ROUT (IN+)
 *     and LOUT (IN-), with a 321.5 Hz hardware HPF (3.3 nF x 150 kOhm) and fixed +6 dB gain.
 *   - Therefore N4140 amplifies (ROUT - LOUT)! Driving in-phase mono (L == R) cancels voice
 *     by ~30 dB! Driving ANTI-PHASE differential mono (L = -v, R = +v) gives full 2x BTL drive.
 *   - LOUT/ROUT also bypass TLV320AIC23B headphone volume regs (0x02/0x03), so g_vol_pct scales
 *     speaker loudness instantaneously (~46 ms) here.
 *   - Automatically bypassed when 3.5mm headphones are plugged in (pure stereo + HW amp)!
 */
static void process_mono_speaker(struct player_state *ps, int16_t *pcm, int frames)
{
    (void)ps;
    int pct = g_vol_pct;
    if (pct <= 0) {
        memset(pcm, 0, (size_t)frames * 4);
        return;
    }
    if (pct > 100) pct = 100;

    /* Clean perceptual volume curve (Q8 fixed-point, 256 = 1.0x):
     *   25% -> 0.16x, 50% -> 0.64x, 65% (default) -> 1.08x, 80% -> 1.64x, 100% -> 2.56x (+8 dB)
     * Full differential drive (R=+v, L=-v) already delivers +6 dB BTL into N4140! */
    int32_t gain_q8 = (pct * pct * 655) / 10000;
    if (gain_q8 < 8) gain_q8 = 8;

    for (int i = 0; i < frames; i++) {
        int32_t m = ((int32_t)pcm[i * 2] + (int32_t)pcm[i * 2 + 1]) >> 1;
        int32_t v = (m * gain_q8) >> 8;

        /* Smooth soft-knee limiter above +/-26000 to prevent 16mm speaker buzz on peaks */
        if (v > 26000) {
            v = 26000 + ((v - 26000) >> 2);
            if (v > 32767) v = 32767;
        } else if (v < -26000) {
            v = -26000 + ((v + 26000) >> 2);
            if (v < -32767) v = -32767;
        }

        /* Anti-phase differential mono for N4140 (IN+ = ROUT, IN- = LOUT -> ROUT - LOUT = 2v!) */
        int16_t pos = (int16_t)v;
        int16_t neg = (int16_t)(-v);
        pcm[i * 2]     = neg; /* LOUT -> N4140 IN- */
        pcm[i * 2 + 1] = pos; /* ROUT -> N4140 IN+ */
    }
}

/* Push decoded stereo frames into the 768 KB PCM ring buffer */
static void ring_push(struct player_state *ps, const int16_t *pcm, int frames, int64_t pts_us)
{
    struct pcm_ring *r = &ps->ring;
    int offset = 0;

    pthread_mutex_lock(&r->mu);
    while (offset < frames && !g_quit && ps->audio_seek_gen == ps->seek_gen) {
        uint32_t free_sp = PCM_RING_FRAMES - r->count;
        if (free_sp == 0) {
            cond_timedwait_ms(&r->can_write, &r->mu, 40);
            continue;
        }
        uint32_t chunk = (uint32_t)(frames - offset);
        if (chunk > free_sp) chunk = free_sp;

        /* Establish PTS at head when ring was empty */
        if (!r->pts_valid || r->count == 0) {
            r->head_pts_us = pts_us + (int64_t)offset * 1000000LL / ps->audio_rate;
            r->pts_valid = true;
        } else if (offset == 0) {
            /* Resync if stream had a genuine discontinuity (> 250 ms) */
            int64_t expected_tail = r->head_pts_us + (int64_t)r->count * 1000000LL / ps->audio_rate;
            int64_t drift = pts_us - expected_tail;
            if (drift > 250000 || drift < -250000)
                r->head_pts_us += drift;
        }

        uint32_t first = PCM_RING_FRAMES - r->wpos;
        if (first > chunk) first = chunk;
        memcpy(r->data + r->wpos * 2, pcm + offset * 2, (size_t)first * 4);
        if (chunk > first)
            memcpy(r->data, pcm + (offset + first) * 2, (size_t)(chunk - first) * 4);

        r->wpos = (r->wpos + chunk) % PCM_RING_FRAMES;
        r->count += chunk;
        offset += (int)chunk;

        if (r->buffering && r->count >= r->prebuf_frames)
            r->buffering = false;
        pthread_cond_signal(&r->can_read);
    }
    pthread_mutex_unlock(&r->mu);
}

/* Thread 1: Audio Producer (HTTPS/TLS read + aac_fixed decode -> 768 KB PCM ring buffer) */
static void *audio_producer_fn(void *arg)
{
    struct player_state *ps = (struct player_state *)arg;
    AVPacket *pkt = av_packet_alloc();
    AVFrame  *frm = av_frame_alloc();
    int out_cap_samples = 16384;
    int16_t  *out_buf = malloc((size_t)out_cap_samples * 2 * sizeof(int16_t));

    if (!pkt || !frm || !out_buf) {
        ps->audio_eof = true;
        wake_audio_threads(ps);
        goto cleanup;
    }

    AVRational tb = ps->afmt->streams[ps->astream_idx]->time_base;
    const uint32_t hi_water = (PCM_RING_FRAMES * 85) / 100; /* ~7.6 s */
    const uint32_t lo_water = (PCM_RING_FRAMES * 35) / 100; /* ~3.1 s */
    const uint32_t soft_yield_thr = (uint32_t)(ps->audio_rate * 2); /* 2 s safety cushion */
    const uint32_t nice_hi_thr = (uint32_t)((ps->audio_rate * 5) / 2); /* 2.5 s -> nice +4 */
    const uint32_t nice_lo_thr = (uint32_t)((ps->audio_rate * 3) / 2); /* 1.5 s -> nice 0 */
    bool pacing_sleep = false;
    bool bg_nice = false;
    int yield_cnt = 0;

    while (!g_quit) {
        /* Handle seek */
        if (ps->audio_seek_gen != ps->seek_gen) {
            int64_t target = ps->seek_target_us;
            int64_t ts = av_rescale_q(target, AV_TIME_BASE_Q, tb);
            av_seek_frame(ps->afmt, ps->astream_idx, ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(ps->actx);

            pthread_mutex_lock(&ps->ring.mu);
            ps->ring.rpos = 0;
            ps->ring.wpos = 0;
            ps->ring.count = 0;
            ps->ring.pts_valid = false;
            ps->ring.buffering = true;
            ps->ring.prebuf_frames = (uint32_t)(ps->audio_rate); /* 1.0 s fast re-buffer on seek */
            ps->ring.flush_gen++;
            pthread_cond_broadcast(&ps->ring.can_read);
            pthread_mutex_unlock(&ps->ring.mu);

            reset_audio_clock(ps, target);
            ps->audio_eof = false;
            ps->audio_seek_gen = ps->seek_gen;
            pacing_sleep = false;
        }

        /* Burst-then-sleep pacing so audio & video TLS sockets don't thrash SPI Wi-Fi! */
        pthread_mutex_lock(&ps->ring.mu);
        if (ps->ring.count >= hi_water)
            pacing_sleep = true;
        while (pacing_sleep && ps->ring.count > lo_water &&
               !g_quit && ps->audio_seek_gen == ps->seek_gen) {
            cond_timedwait_ms(&ps->ring.can_write, &ps->ring.mu, 50);
        }
        if (ps->ring.count <= lo_water)
            pacing_sleep = false;
        uint32_t cur_audio_cnt = ps->ring.count;
        pthread_mutex_unlock(&ps->ring.mu);

        if (g_quit || ps->audio_seek_gen != ps->seek_gen)
            continue;

        /* Adaptive thread priority: full speed during startup or if <1.5s buffered,
         * nice +4 once >2.5s buffered so AAC/TLS refills never cause H.264 decode spikes! */
        if (!ps->startup_hold && cur_audio_cnt >= nice_hi_thr && !bg_nice) {
            setpriority(PRIO_PROCESS, 0, 4);
            bg_nice = true;
        } else if ((ps->startup_hold || cur_audio_cnt < nice_lo_thr) && bg_nice) {
            setpriority(PRIO_PROCESS, 0, 0);
            bg_nice = false;
        }

        /* Once >2s audio is buffered, yield briefly every 4 packets so video decode never stutters! */
        if (!ps->startup_hold && cur_audio_cnt > soft_yield_thr && (++yield_cnt & 3) == 0)
            usleep(2000);

        int r = av_read_frame(ps->afmt, pkt);
        if (r < 0) {
            if (r == AVERROR_EOF) {
                ps->audio_eof = true;
                pthread_mutex_lock(&ps->ring.mu);
                ps->ring.buffering = false;
                pthread_cond_broadcast(&ps->ring.can_read);
                pthread_mutex_unlock(&ps->ring.mu);
                usleep(50000);
                continue;
            }
            usleep(10000);
            continue;
        }

        if (pkt->stream_index != ps->astream_idx) {
            av_packet_unref(pkt);
            continue;
        }

        bool pkt_sent = false;
        while (!pkt_sent && !g_quit && ps->audio_seek_gen == ps->seek_gen) {
            int sret = avcodec_send_packet(ps->actx, pkt);
            if (sret == 0) {
                pkt_sent = true;
            } else if (sret != AVERROR(EAGAIN)) {
                break;
            }

            while (!g_quit && ps->audio_seek_gen == ps->seek_gen &&
                   avcodec_receive_frame(ps->actx, frm) == 0) {
                int in_rate = frm->sample_rate > 0 ? frm->sample_rate : ps->audio_rate;
                int in_fmt  = frm->format;
                int in_ch_n = frm->ch_layout.nb_channels > 0 ? frm->ch_layout.nb_channels : 2;

                int64_t pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
                              ? av_rescale_q(frm->best_effort_timestamp, tb, AV_TIME_BASE_Q)
                              : get_master_clock_us(ps);

                int conv = fast_convert_audio(frm, ps->audio_rate, out_buf, out_cap_samples);
                if (conv < 0) {
                    if (!ps->swr || ps->swr_in_rate != in_rate ||
                        ps->swr_in_fmt != in_fmt || ps->swr_in_ch != in_ch_n) {
                        if (ps->swr) swr_free(&ps->swr);
                        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
                        AVChannelLayout in_ch = frm->ch_layout;
                        if (in_ch.nb_channels <= 0)
                            av_channel_layout_default(&in_ch, 2);
                        if (swr_alloc_set_opts2(&ps->swr,
                                                &out_ch, AV_SAMPLE_FMT_S16, ps->audio_rate,
                                                &in_ch, (enum AVSampleFormat)in_fmt, in_rate,
                                                0, NULL) < 0 || swr_init(ps->swr) < 0) {
                            continue;
                        }
                        ps->swr_in_rate = in_rate;
                        ps->swr_in_fmt  = in_fmt;
                        ps->swr_in_ch   = in_ch_n;
                    }

                    int out_samples = (int)av_rescale_rnd(
                        swr_get_delay(ps->swr, in_rate) + frm->nb_samples,
                        ps->audio_rate, in_rate, AV_ROUND_UP);
                    if (out_samples > out_cap_samples) {
                        int16_t *nb = realloc(out_buf, (size_t)out_samples * 2 * sizeof(int16_t));
                        if (nb) { out_buf = nb; out_cap_samples = out_samples; }
                        else out_samples = out_cap_samples;
                    }
                    uint8_t *out_planes[1] = { (uint8_t *)out_buf };
                    conv = swr_convert(ps->swr, out_planes, out_samples,
                                       (const uint8_t **)frm->extended_data, frm->nb_samples);
                }

                if (conv > 0) {
                    ring_push(ps, out_buf, conv, pts);
                }
            }
        }
        av_packet_unref(pkt);
    }

cleanup:
    if (out_buf) free(out_buf);
    if (frm) av_frame_free(&frm);
    if (pkt) av_packet_free(&pkt);
    return NULL;
}

/* Thread 2: Dedicated ALSA Consumer (SCHED_FIFO prio 10 — ZERO network, ZERO decode!) */
static void *audio_consumer_fn(void *arg)
{
    struct player_state *ps = (struct player_state *)arg;
    struct pcm_ring *r = &ps->ring;

    /* Safe to use SCHED_FIFO here because this thread NEVER blocks on network/TLS/decode */
    struct sched_param sp = { .sched_priority = 10 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0)
        fprintf(stderr, "n770-ytplay: ALSA consumer running SCHED_FIFO prio 10\n");

    const uint32_t CHUNK_FRAMES = 2048;
    int16_t *chunk_buf = malloc((size_t)CHUNK_FRAMES * 2 * sizeof(int16_t));
    if (!chunk_buf) return NULL;

    bool was_paused = false;
    bool pcm_stopped = false;
    int seen_flush = 0;

    while (!g_quit) {
        if (ps->paused) {
            if (!was_paused && ps->pcm) {
                snd_pcm_drop(ps->pcm);
                pcm_stopped = true;
            }
            was_paused = true;
            usleep(20000);
            continue;
        } else if (was_paused) {
            if (ps->pcm && pcm_stopped) {
                snd_pcm_prepare(ps->pcm);
                pcm_stopped = false;
            }
            was_paused = false;
        }

        uint32_t got = 0;
        int64_t chunk_pts = 0;

        pthread_mutex_lock(&r->mu);
        if (seen_flush != r->flush_gen) {
            seen_flush = r->flush_gen;
            pthread_mutex_unlock(&r->mu);
            if (ps->pcm) {
                snd_pcm_drop(ps->pcm);
                snd_pcm_prepare(ps->pcm);
                pcm_stopped = false;
            }
            continue;
        }

        while (!g_quit && !ps->paused && seen_flush == r->flush_gen) {
            if (ps->startup_hold) {
                cond_timedwait_ms(&r->can_read, &r->mu, 30);
                continue;
            }
            if (r->buffering) {
                if (ps->audio_eof && r->count > 0) {
                    r->buffering = false;
                    break;
                }
                if (ps->audio_eof && r->count == 0)
                    break;
                cond_timedwait_ms(&r->can_read, &r->mu, 30);
                continue;
            }
            if (r->count == 0) {
                if (ps->audio_eof)
                    break;
                /* Ring genuinely emptied (network stall): cleanly re-buffer 0.8s instead of micro-chopping! */
                r->buffering = true;
                r->prebuf_frames = (uint32_t)((ps->audio_rate * 4) / 5);
                pthread_cond_broadcast(&r->can_write);
                pthread_mutex_unlock(&r->mu);
                if (ps->pcm) {
                    snd_pcm_drop(ps->pcm);
                    snd_pcm_prepare(ps->pcm);
                    pcm_stopped = false;
                }
                fprintf(stderr, "n770-ytplay: audio ring rebuffering...\n");
                pthread_mutex_lock(&r->mu);
                continue;
            }
            break;
        }

        if (g_quit || ps->paused || seen_flush != r->flush_gen) {
            pthread_mutex_unlock(&r->mu);
            continue;
        }

        if (r->count == 0 && ps->audio_eof) {
            pthread_mutex_unlock(&r->mu);
            usleep(40000);
            continue;
        }

        got = r->count < CHUNK_FRAMES ? r->count : CHUNK_FRAMES;
        chunk_pts = r->head_pts_us;

        uint32_t first = PCM_RING_FRAMES - r->rpos;
        if (first > got) first = got;
        memcpy(chunk_buf, r->data + r->rpos * 2, (size_t)first * 4);
        if (got > first)
            memcpy(chunk_buf + first * 2, r->data, (size_t)(got - first) * 4);

        r->rpos = (r->rpos + got) % PCM_RING_FRAMES;
        r->count -= got;
        r->head_pts_us += (int64_t)got * 1000000LL / ps->audio_rate;

        if (r->count <= PCM_RING_FRAMES / 2)
            pthread_cond_signal(&r->can_write);
        pthread_mutex_unlock(&r->mu);

        ps->audio_started = true;

        /* Apply instant (~46ms latency) mono speaker DSP + volume when on built-in speaker */
        if (!ps->hp_plugged) {
            process_mono_speaker(ps, chunk_buf, (int)got);
        } else if (!g_has_hw_mixer && g_vol_pct < 100) {
            int gain = (g_vol_pct * 256) / 100;
            uint32_t total = got * 2;
            for (uint32_t i = 0; i < total; i++)
                chunk_buf[i] = (int16_t)(((int)chunk_buf[i] * gain) >> 8);
        }

        if (ps->pcm) {
            uint32_t written = 0;
            while (written < got && !g_quit && !ps->paused && seen_flush == r->flush_gen) {
                snd_pcm_sframes_t n = snd_pcm_writei(
                    ps->pcm, chunk_buf + written * 2, (snd_pcm_uframes_t)(got - written));
                if (n == -EPIPE) {
                    ps->alsa_xruns++;
                    fprintf(stderr, "n770-ytplay: ALSA xrun #%d\n", ps->alsa_xruns);
                    snd_pcm_prepare(ps->pcm);
                } else if (n < 0) {
                    n = snd_pcm_recover(ps->pcm, (int)n, 1);
                    if (n < 0) break;
                } else {
                    written += (uint32_t)n;
                }
            }

            int64_t end_pts = chunk_pts + (int64_t)got * 1000000LL / ps->audio_rate;
            int64_t clk = end_pts;
            snd_pcm_sframes_t delay = 0;
            if (snd_pcm_delay(ps->pcm, &delay) == 0 && delay > 0) {
                int64_t delay_us = (int64_t)delay * 1000000LL / ps->audio_rate;
                clk = (end_pts > delay_us) ? (end_pts - delay_us) : 0;
            }
            update_audio_clock_monotonic(ps, clk, now_us());
        } else {
            update_audio_clock_monotonic(ps, chunk_pts, now_us());
            usleep((useconds_t)((int64_t)got * 1000000LL / ps->audio_rate));
        }
    }

    free(chunk_buf);
    return NULL;
}

/*
 * Epson HWA742 hardware YUV422 + 2x smooth pixel doubling (with fast YUV-domain pre-scale
 * for 144p -> 800x448 / 800x480 full screen while HWA742 performs 100% of BT.601 YUV->RGB
 * conversion and 2x horizontal+vertical interpolated scaling in hardware!).
 * Max transfer is 400x240x2 = 192 KB (single atomic 32-bit SoSSI DMA burst, ~7-8 ms).
 */
static bool render_hw_yuv422_double(struct player_state *ps, const AVFrame *f, bool osd_vis)
{
    struct fb_ctx *fb = &ps->fb;
    int sw = f->width;
    int sh = f->height;
    if (!fb->manual_mode || sw < 32 || sh < 32 || ps->scale_mode == 3)
        return false;

    int hw_w, hw_h;
    bool direct_1to1 = false;
    int sx_off = 0;

    if (ps->scale_mode == 2) {
        /* Native 2x HW double (e.g. 256x144 -> 512x288, lowest 72 KB DMA) */
        hw_w = (sw > 400) ? 400 : (sw & ~1);
        hw_h = (sh > 240) ? 240 : (sh & ~1);
        if (hw_w <= sw && hw_h <= sh) {
            direct_1to1 = true;
            sx_off = ((sw - hw_w) / 2) & ~1;
        }
    } else if (ps->scale_mode == 1) {
        /* Full-screen edge-to-edge 800x480 (400x240 x HW 2x) */
        hw_w = 400;
        hw_h = 240;
        if (sw >= 400 && sw <= 430 && sh == 240) {
            direct_1to1 = true;
            sx_off = ((sw - hw_w) / 2) & ~1;
        }
    } else {
        /* Default mode 0: Aspect-preserving full-screen fit into 800x480 via HWA742 2x */
        if (sw >= 390 && sw <= 430 && sh == 240) {
            /* 426x240 (240p) -> crop 13px sides to 400x240 -> exact 800x480 HW 2x! */
            hw_w = 400;
            hw_h = 240;
            direct_1to1 = true;
            sx_off = ((sw - hw_w) / 2) & ~1;
        } else if (sw * 240 >= sh * 400) {
            /* Widescreen (e.g. 16:9 256x144 -> 400x224 -> 800x448 full width!) */
            hw_w = 400;
            hw_h = ((sh * 400) / sw) & ~1;
        } else {
            /* 4:3 / taller (e.g. 192x144 -> 320x240 -> 640x480 full height!) */
            hw_h = 240;
            hw_w = ((sw * 240) / sh) & ~1;
        }
        if (hw_w < 32) hw_w = 32;
        if (hw_h < 32) hw_h = 32;
        if (hw_w > 400) hw_w = 400;
        if (hw_h > 240) hw_h = 240;
        if (hw_w == sw && hw_h == sh) {
            direct_1to1 = true;
            sx_off = 0;
        }
    }

    int dw = hw_w * 2;
    int dh = hw_h * 2;
    int ox = ((fb->w - dw) / 2) & ~1;
    int oy = ((fb->h - dh) / 2) & ~1;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;

    /* Avoid overwriting top/bottom RGB565 OSD strips when OSD is visible */
    int ry_start = 0;
    int ry_end = hw_h;
    int out_oy = oy;
    if (osd_vis) {
        if (oy < OSD_TOP_H) {
            ry_start = (OSD_TOP_H - oy + 1) / 2;
            out_oy = oy + ry_start * 2;
        }
        if (oy + dh > fb->h - OSD_BOT_H)
            ry_end = (fb->h - OSD_BOT_H - oy) / 2;
    }
    int out_h = (ry_end - ry_start) & ~1;
    if (out_h <= 0) return true;

    const uint8_t *y_plane = f->data[0];
    const uint8_t *u_plane = f->data[1];
    const uint8_t *v_plane = f->data[2];
    int y_ls = f->linesize[0];
    int u_ls = f->linesize[1];
    int v_ls = f->linesize[2];

    uint32_t row_buf[408 / 2] __attribute__((aligned(8)));
    size_t row_bytes = (size_t)hw_w * 2;
    bool swap = ps->yuv_swap;
    int pairs = hw_w >> 1;

    if (!direct_1to1 && (ps->lut_sw != sw || ps->lut_hw_w != hw_w)) {
        for (int dx = 0; dx < hw_w; dx++) {
            int sx = (dx * sw) / hw_w;
            if (sx >= sw) sx = sw - 1;
            ps->sx_lut[dx] = (uint16_t)sx;
        }
        ps->lut_sw = sw;
        ps->lut_hw_w = hw_w;
    }

    fb_sync(fb);

    if (direct_1to1) {
        for (int i_ry = 0; i_ry < out_h; i_ry++) {
            int sy = ry_start + i_ry;
            const uint8_t *yp = y_plane + sy * y_ls + sx_off;
            const uint8_t *up = u_plane + (sy >> 1) * u_ls + (sx_off >> 1);
            const uint8_t *vp = v_plane + (sy >> 1) * v_ls + (sx_off >> 1);
            uint32_t *d32 = row_buf;

            if (!swap) {
                for (int i = 0; i < pairs; i++) {
                    uint32_t y0 = yp[0];
                    uint32_t y1 = yp[1];
                    *d32++ = y0 | ((uint32_t)up[i] << 8) | (y1 << 16) | ((uint32_t)vp[i] << 24);
                    yp += 2;
                }
            } else {
                for (int i = 0; i < pairs; i++) {
                    uint32_t y0 = yp[0];
                    uint32_t y1 = yp[1];
                    *d32++ = (uint32_t)up[i] | (y0 << 8) | ((uint32_t)vp[i] << 16) | (y1 << 24);
                    yp += 2;
                }
            }
            memcpy(fb->mem + (out_oy + i_ry) * fb->stride_px + ox, row_buf, row_bytes);
        }
    } else {
        const uint16_t *xlut = ps->sx_lut;
        int last_sy = -1;
        for (int i_ry = 0; i_ry < out_h; i_ry++) {
            int ry = ry_start + i_ry;
            int sy = (ry * sh) / hw_h;
            if (sy >= sh) sy = sh - 1;

            if (sy != last_sy) {
                const uint8_t *yp = y_plane + sy * y_ls;
                const uint8_t *up = u_plane + (sy >> 1) * u_ls;
                const uint8_t *vp = v_plane + (sy >> 1) * v_ls;
                uint32_t *d32 = row_buf;

                if (!swap) {
                    for (int dx = 0; dx < hw_w; dx += 2) {
                        int sx0 = xlut[dx];
                        int sx1 = xlut[dx + 1];
                        int cx  = sx0 >> 1;
                        *d32++ = (uint32_t)yp[sx0] | ((uint32_t)up[cx] << 8) |
                                 ((uint32_t)yp[sx1] << 16) | ((uint32_t)vp[cx] << 24);
                    }
                } else {
                    for (int dx = 0; dx < hw_w; dx += 2) {
                        int sx0 = xlut[dx];
                        int sx1 = xlut[dx + 1];
                        int cx  = sx0 >> 1;
                        *d32++ = (uint32_t)up[cx] | ((uint32_t)yp[sx0] << 8) |
                                 ((uint32_t)vp[cx] << 16) | ((uint32_t)yp[sx1] << 24);
                    }
                }
                last_sy = sy;
            }
            /* Reuses cached L1 row_buf on repeated vertical rows with zero re-packing! */
            memcpy(fb->mem + (out_oy + i_ry) * fb->stride_px + ox, row_buf, row_bytes);
        }
    }

    fb_flush_fmt(fb, ox, out_oy, hw_w, out_h,
                 N770_OMAPFB_COLOR_YUV422 | N770_OMAPFB_FLAG_DOUBLE);
    return true;
}

/* Optimized L1-friendly software YUV420p -> RGB565 fallback (SW 3x / SW 2x / SW 1x) */
static void render_sw_rgb565(struct player_state *ps, const AVFrame *f, bool osd_vis,
                             int *out_x, int *out_y, int *out_w, int *out_h)
{
    struct fb_ctx *fb = &ps->fb;
    int sw = f->width;
    int sh = f->height;
    if (sw <= 0 || sh <= 0) return;

    int dw, dh, scale = 1;
    if (ps->scale_mode == 3) {
        scale = 1; dw = sw; dh = sh;
    } else if (ps->scale_mode == 2 && sw * 2 <= fb->w && sh * 2 <= fb->h) {
        scale = 2; dw = sw * 2; dh = sh * 2;
    } else if (sw * 3 <= fb->w && sh * 3 <= fb->h) {
        scale = 3; dw = sw * 3; dh = sh * 3;
    } else if (sw * 2 <= fb->w && sh * 2 <= fb->h) {
        scale = 2; dw = sw * 2; dh = sh * 2;
    } else if (sw <= 430 && sh <= 240) {
        scale = 2; dw = fb->w; dh = sh * 2;
    } else {
        scale = 0;
        if (sw * fb->h >= sh * fb->w) {
            dw = fb->w;
            dh = (sh * fb->w) / sw;
        } else {
            dh = fb->h;
            dw = (sw * fb->h) / sh;
        }
        if (dw > fb->w) dw = fb->w;
        if (dh > fb->h) dh = fb->h;
    }

    int ox = ((fb->w - dw) / 2) & ~1;
    int oy = (fb->h - dh) / 2;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;

    if (out_x) *out_x = ox;
    if (out_y) *out_y = oy;
    if (out_w) *out_w = dw;
    if (out_h) *out_h = dh;

    const uint8_t *y_plane = f->data[0];
    const uint8_t *u_plane = f->data[1];
    const uint8_t *v_plane = f->data[2];
    int y_ls = f->linesize[0];
    int u_ls = f->linesize[1];
    int v_ls = f->linesize[2];

    int y_min = osd_vis ? OSD_TOP_H : 0;
    int y_max = osd_vis ? (fb->h - OSD_BOT_H) : fb->h;

    uint16_t row_buf0[SCR_W + 8] __attribute__((aligned(8)));
    uint16_t row_buf1[SCR_W + 8] __attribute__((aligned(8)));

    fb_sync(fb);

    if (scale == 3) {
        int crop_w = sw & ~1;
        size_t row_bytes = (size_t)crop_w * 3 * 2;
        for (int sy = 0; sy < sh; sy += 2) {
            int dy0 = oy + sy * 3;
            int dy1 = dy0 + 3;
            bool do0 = (dy0 + 2 >= y_min && dy0 < y_max);
            bool do1 = (sy + 1 < sh) && (dy1 + 2 >= y_min && dy1 < y_max);
            if (!do0 && !do1) continue;

            const uint8_t *yp0 = y_plane + sy * y_ls;
            const uint8_t *yp1 = yp0 + y_ls;
            const uint8_t *up  = u_plane + (sy >> 1) * u_ls;
            const uint8_t *vp  = v_plane + (sy >> 1) * v_ls;
            uint16_t *p0 = row_buf0;
            uint16_t *p1 = row_buf1;

            for (int sx = 0; sx < crop_w; sx += 2) {
                int u = up[sx >> 1], v = vp[sx >> 1];
                int vr = lut_vr[v];
                int uvg = lut_ug[u] + lut_vg[v];
                int ub = lut_ub[u];

                if (do0) {
                    int y0 = lut_y[yp0[sx]];
                    uint16_t c0 = clip_r5[y0 + vr] | clip_g6[y0 + uvg] | clip_b5[y0 + ub];
                    p0[0] = c0; p0[1] = c0; p0[2] = c0;
                    int y1 = lut_y[yp0[sx + 1]];
                    uint16_t c1 = clip_r5[y1 + vr] | clip_g6[y1 + uvg] | clip_b5[y1 + ub];
                    p0[3] = c1; p0[4] = c1; p0[5] = c1;
                    p0 += 6;
                }
                if (do1) {
                    int y2 = lut_y[yp1[sx]];
                    uint16_t c2 = clip_r5[y2 + vr] | clip_g6[y2 + uvg] | clip_b5[y2 + ub];
                    p1[0] = c2; p1[1] = c2; p1[2] = c2;
                    int y3 = lut_y[yp1[sx + 1]];
                    uint16_t c3 = clip_r5[y3 + vr] | clip_g6[y3 + uvg] | clip_b5[y3 + ub];
                    p1[3] = c3; p1[4] = c3; p1[5] = c3;
                    p1 += 6;
                }
            }
            if (do0) {
                if (dy0 >= y_min && dy0 < y_max)
                    memcpy(fb->mem + dy0 * fb->stride_px + ox, row_buf0, row_bytes);
                if (dy0 + 1 >= y_min && dy0 + 1 < y_max)
                    memcpy(fb->mem + (dy0 + 1) * fb->stride_px + ox, row_buf0, row_bytes);
                if (dy0 + 2 >= y_min && dy0 + 2 < y_max)
                    memcpy(fb->mem + (dy0 + 2) * fb->stride_px + ox, row_buf0, row_bytes);
            }
            if (do1) {
                if (dy1 >= y_min && dy1 < y_max)
                    memcpy(fb->mem + dy1 * fb->stride_px + ox, row_buf1, row_bytes);
                if (dy1 + 1 >= y_min && dy1 + 1 < y_max)
                    memcpy(fb->mem + (dy1 + 1) * fb->stride_px + ox, row_buf1, row_bytes);
                if (dy1 + 2 >= y_min && dy1 + 2 < y_max)
                    memcpy(fb->mem + (dy1 + 2) * fb->stride_px + ox, row_buf1, row_bytes);
            }
        }
    } else if (scale == 2) {
        int src_w = (dw / 2) & ~1;
        size_t row_bytes = (size_t)src_w * 2 * 2;
        int sx_off = (sw > src_w) ? (((sw - src_w) / 2) & ~1) : 0;
        for (int sy = 0; sy < sh; sy += 2) {
            int dy0 = oy + sy * 2;
            int dy1 = dy0 + 2;
            bool do0 = (dy0 + 1 >= y_min && dy0 < y_max);
            bool do1 = (sy + 1 < sh) && (dy1 + 1 >= y_min && dy1 < y_max);
            if (!do0 && !do1) continue;

            const uint8_t *yp0 = y_plane + sy * y_ls + sx_off;
            const uint8_t *yp1 = yp0 + y_ls;
            const uint8_t *up  = u_plane + (sy >> 1) * u_ls + (sx_off >> 1);
            const uint8_t *vp  = v_plane + (sy >> 1) * v_ls + (sx_off >> 1);
            uint32_t *d0 = (uint32_t *)row_buf0;
            uint32_t *d1 = (uint32_t *)row_buf1;

            for (int sx = 0; sx < src_w; sx += 2) {
                int u = up[sx >> 1], v = vp[sx >> 1];
                int vr = lut_vr[v];
                int uvg = lut_ug[u] + lut_vg[v];
                int ub = lut_ub[u];

                if (do0) {
                    int y0 = lut_y[yp0[sx]];
                    uint32_t c0 = clip_r5[y0 + vr] | clip_g6[y0 + uvg] | clip_b5[y0 + ub];
                    *d0++ = c0 | (c0 << 16);
                    int y1 = lut_y[yp0[sx + 1]];
                    uint32_t c1 = clip_r5[y1 + vr] | clip_g6[y1 + uvg] | clip_b5[y1 + ub];
                    *d0++ = c1 | (c1 << 16);
                }
                if (do1) {
                    int y2 = lut_y[yp1[sx]];
                    uint32_t c2 = clip_r5[y2 + vr] | clip_g6[y2 + uvg] | clip_b5[y2 + ub];
                    *d1++ = c2 | (c2 << 16);
                    int y3 = lut_y[yp1[sx + 1]];
                    uint32_t c3 = clip_r5[y3 + vr] | clip_g6[y3 + uvg] | clip_b5[y3 + ub];
                    *d1++ = c3 | (c3 << 16);
                }
            }
            if (do0) {
                if (dy0 >= y_min && dy0 < y_max)
                    memcpy(fb->mem + dy0 * fb->stride_px + ox, row_buf0, row_bytes);
                if (dy0 + 1 >= y_min && dy0 + 1 < y_max)
                    memcpy(fb->mem + (dy0 + 1) * fb->stride_px + ox, row_buf0, row_bytes);
            }
            if (do1) {
                if (dy1 >= y_min && dy1 < y_max)
                    memcpy(fb->mem + dy1 * fb->stride_px + ox, row_buf1, row_bytes);
                if (dy1 + 1 >= y_min && dy1 + 1 < y_max)
                    memcpy(fb->mem + (dy1 + 1) * fb->stride_px + ox, row_buf1, row_bytes);
            }
        }
    } else if (scale == 1) {
        int cw = (sw > fb->w) ? fb->w : sw;
        int ch = (sh > fb->h) ? fb->h : sh;
        size_t row_bytes = (size_t)cw * 2;
        for (int sy = 0; sy < ch; sy++) {
            int dy = oy + sy;
            if (dy < y_min || dy >= y_max) continue;
            const uint8_t *yp = y_plane + sy * y_ls;
            const uint8_t *up = u_plane + (sy >> 1) * u_ls;
            const uint8_t *vp = v_plane + (sy >> 1) * v_ls;
            for (int sx = 0; sx < cw; sx += 2) {
                int u = up[sx >> 1], v = vp[sx >> 1];
                int vr = lut_vr[v], uvg = lut_ug[u] + lut_vg[v], ub = lut_ub[u];
                int y0 = lut_y[yp[sx]];
                row_buf0[sx] = clip_r5[y0 + vr] | clip_g6[y0 + uvg] | clip_b5[y0 + ub];
                if (sx + 1 < cw) {
                    int y1 = lut_y[yp[sx + 1]];
                    row_buf0[sx + 1] = clip_r5[y1 + vr] | clip_g6[y1 + uvg] | clip_b5[y1 + ub];
                }
            }
            memcpy(fb->mem + dy * fb->stride_px + ox, row_buf0, row_bytes);
        }
    } else {
        int x_step = (sw << 16) / dw;
        int y_step = (sh << 16) / dh;
        size_t row_bytes = (size_t)dw * 2;
        for (int ry = 0; ry < dh; ry++) {
            int dy = oy + ry;
            if (dy < y_min || dy >= y_max) continue;
            int sy = (ry * y_step) >> 16;
            const uint8_t *yp = y_plane + sy * y_ls;
            const uint8_t *up = u_plane + (sy >> 1) * u_ls;
            const uint8_t *vp = v_plane + (sy >> 1) * v_ls;
            int fx = 0;
            for (int rx = 0; rx < dw; rx++) {
                int sx = fx >> 16;
                fx += x_step;
                int u = up[sx >> 1], v = vp[sx >> 1];
                int yv = lut_y[yp[sx]];
                row_buf0[rx] = clip_r5[yv + lut_vr[v]] | clip_g6[yv + lut_ug[u] + lut_vg[v]] | clip_b5[yv + lut_ub[u]];
            }
            memcpy(fb->mem + dy * fb->stride_px + ox, row_buf0, row_bytes);
        }
    }

    int fy = oy < y_min ? y_min : oy;
    int fe = (oy + dh) > y_max ? y_max : (oy + dh);
    if (fe > fy)
        fb_flush_rgb(fb, ox, fy, dw, fe - fy);
}

static void fmt_time(int64_t us, char *buf, size_t sz)
{
    if (us < 0) us = 0;
    int s = (int)(us / 1000000LL);
    int m = s / 60;
    s %= 60;
    if (m >= 60)
        snprintf(buf, sz, "%d:%02d:%02d", m / 60, m % 60, s);
    else
        snprintf(buf, sz, "%02d:%02d", m, s);
}

static const char *mode_label(const struct player_state *ps)
{
    switch (ps->scale_mode) {
    case 0: return ps->yuv_swap ? "HW-F-U" : "HW-Full";
    case 1: return ps->yuv_swap ? "HW-S-U" : "HW-Fill";
    case 2: return ps->yuv_swap ? "HW-2-U" : "HW-2x";
    default: return "SW-1x";
    }
}

static void draw_osd_strips(struct player_state *ps)
{
    struct fb_ctx *fb = &ps->fb;
    int64_t cur = get_master_clock_us(ps);
    int64_t dur = ps->duration_us;
    char t_cur[16], t_dur[16], info[64];

    fmt_time(cur, t_cur, sizeof(t_cur));
    fmt_time(dur, t_dur, sizeof(t_dur));

    fb_sync(fb);

    /* Top bar (44px) */
    fb_fill_rect(fb, 0, 0, fb->w, OSD_TOP_H, COL_BAR);
    fb_fill_rect(fb, 0, OSD_TOP_H - 1, fb->w, 1, COL_BORDER);

    fb_fill_rect(fb, 8, 6, 84, 31, COL_CARD);
    fb_draw_text(fb, 18, 15, "< BACK", COL_TEXT, 2, 6);

    if (ps->title && ps->title[0])
        fb_draw_text(fb, 104, 15, ps->title, COL_TEXT, 2, 33);
    else
        fb_draw_text(fb, 104, 15, "YouTube Player", COL_TEXT, 2, 33);

    int buf_ds = (ps->audio_rate > 0) ? (int)((ps->ring.count * 10U) / (uint32_t)ps->audio_rate) : 0;
    if (ps->audio_only)
        snprintf(info, sizeof(info), "AUDIO B%d.%ds", buf_ds / 10, buf_ds % 10);
    else
        snprintf(info, sizeof(info), "%s %dfps B%d.%ds",
                 mode_label(ps), ps->fps_disp, buf_ds / 10, buf_ds % 10);
    fb_draw_text(fb, fb->w - 244, 15, info, ps->pcm ? COL_GREEN : COL_ACCENT, 2, 20);

    /* Bottom bar (54px) */
    int by = fb->h - OSD_BOT_H;
    fb_fill_rect(fb, 0, by, fb->w, OSD_BOT_H, COL_BAR);
    fb_fill_rect(fb, 0, by, fb->w, 1, COL_BORDER);

    fb_fill_rect(fb, 10, by + 9, 76, 36, ps->paused ? COL_ACCENT : COL_BLUE);
    fb_draw_text(fb, 20, by + 20, ps->paused ? "PLAY" : "PAUSE", COL_TEXT, 2, 5);

    char tbuf[40];
    snprintf(tbuf, sizeof(tbuf), "%s/%s", t_cur, t_dur);
    fb_draw_text(fb, 96, by + 20, tbuf, COL_TEXT, 2, 14);

    int sx = 266, sw = 360, sy = by + 21, sh = 12;
    fb_fill_rect(fb, sx, sy, sw, sh, COL_CARD);
    if (dur > 0) {
        int fill = (int)((cur * sw) / dur);
        if (fill < 0) fill = 0;
        if (fill > sw) fill = sw;
        fb_fill_rect(fb, sx, sy, fill, sh, COL_ACCENT);
        fb_fill_rect(fb, sx + fill - 3, sy - 4, 6, sh + 8, COL_TEXT);
    }

    fb_fill_rect(fb, 640, by + 9, 44, 36, COL_CARD);
    fb_draw_text(fb, 656, by + 20, "-", COL_TEXT, 2, 1);

    char vbuf[12];
    snprintf(vbuf, sizeof(vbuf), "%3d%%", g_vol_pct);
    fb_draw_text(fb, 690, by + 20, vbuf, COL_TEXT, 2, 4);

    fb_fill_rect(fb, 746, by + 9, 44, 36, COL_CARD);
    fb_draw_text(fb, 762, by + 20, "+", COL_TEXT, 2, 1);

    /* Flush ONLY the two small RGB565 OSD strips (156 KB total, never touches YUV422 video!) */
    fb_flush_rgb(fb, 0, 0, fb->w, OSD_TOP_H);
    fb_flush_rgb(fb, 0, by, fb->w, OSD_BOT_H);
}

static void clear_osd_strips(struct player_state *ps)
{
    struct fb_ctx *fb = &ps->fb;
    int by = fb->h - OSD_BOT_H;
    fb_sync(fb);
    fb_fill_rect(fb, 0, 0, fb->w, OSD_TOP_H, COL_BG);
    fb_fill_rect(fb, 0, by, fb->w, OSD_BOT_H, COL_BG);
    fb_flush_rgb(fb, 0, 0, fb->w, OSD_TOP_H);
    fb_flush_rgb(fb, 0, by, fb->w, OSD_BOT_H);
}

static void draw_loading_screen(struct player_state *ps, const char *msg)
{
    fb_sync(&ps->fb);
    fb_fill_rect(&ps->fb, 0, 0, ps->fb.w, ps->fb.h, COL_BG);
    fb_fill_rect(&ps->fb, 140, 150, 520, 180, COL_CARD);
    fb_draw_text(&ps->fb, 170, 180, "n770OS YouTube Player", COL_ACCENT, 2, 30);
    if (ps->title && ps->title[0])
        fb_draw_text(&ps->fb, 170, 218, ps->title, COL_TEXT, 2, 36);
    fb_draw_text(&ps->fb, 170, 260, msg, COL_MUTED, 2, 38);
    fb_draw_text(&ps->fb, 170, 298, "[Back/Home] Cancel", COL_MUTED, 2, 24);
    fb_flush_rgb(&ps->fb, 0, 0, ps->fb.w, ps->fb.h);
}

static void draw_audio_only_screen(struct player_state *ps)
{
    fb_sync(&ps->fb);
    fb_fill_rect(&ps->fb, 0, OSD_TOP_H, ps->fb.w, ps->fb.h - OSD_TOP_H - OSD_BOT_H, COL_BG);
    fb_fill_rect(&ps->fb, 120, 130, 560, 180, COL_CARD);
    fb_draw_text(&ps->fb, 160, 160, "AUDIO STREAMING MODE", COL_ACCENT, 2, 24);
    if (ps->title && ps->title[0])
        fb_draw_text(&ps->fb, 160, 204, ps->title, COL_TEXT, 2, 38);
    char sub[64];
    int buf_ds = (ps->audio_rate > 0) ? (int)((ps->ring.count * 10U) / (uint32_t)ps->audio_rate) : 0;
    snprintf(sub, sizeof(sub), "%d Hz | Buf %d.%ds | %s",
             ps->audio_rate, buf_ds / 10, buf_ds % 10,
             ps->paused ? "PAUSED" : (ps->ring.buffering ? "BUFFERING" : "PLAYING"));
    fb_draw_text(&ps->fb, 160, 248, sub, COL_GREEN, 2, 38);
    fb_draw_text(&ps->fb, 160, 280, "[OK] Play/Pause  [Lt/Rt] Seek  [Zoom] Vol", COL_MUTED, 1, 56);
    fb_flush_rgb(&ps->fb, 0, OSD_TOP_H, ps->fb.w, ps->fb.h - OSD_TOP_H - OSD_BOT_H);
    draw_osd_strips(ps);
}

static void request_seek(struct player_state *ps, int64_t new_us)
{
    if (new_us < 0) new_us = 0;
    if (ps->duration_us > 0 && new_us > ps->duration_us - 1000000LL)
        new_us = ps->duration_us - 1000000LL;
    if (new_us < 0) new_us = 0;
    ps->seek_target_us = new_us;
    ps->seek_gen++;
    ps->osd_until_us = now_us() + 3500000LL;
    ps->osd_dirty = true;
    wake_audio_threads(ps);
}

static void handle_controls(struct player_state *ps)
{
    int key = input_poll(&ps->input);
    if (key > 0) {
        ps->osd_until_us = now_us() + 3500000LL;
        ps->osd_dirty = true;
        switch (key) {
        case KEY_ESC:
        case KEY_F5: /* Home */
            g_quit = 1;
            wake_audio_threads(ps);
            break;
        case KEY_ENTER:
            ps->paused = !ps->paused;
            wake_audio_threads(ps);
            break;
        case KEY_LEFT:
            request_seek(ps, get_master_clock_us(ps) - 10000000LL);
            break;
        case KEY_RIGHT:
            request_seek(ps, get_master_clock_us(ps) + 10000000LL);
            break;
        case KEY_UP:
        case KEY_F7: /* Zoom + */
            alsa_set_volume_mode(g_vol_pct + 8, ps->hp_plugged);
            break;
        case KEY_DOWN:
        case KEY_F8: /* Zoom - */
            alsa_set_volume_mode(g_vol_pct - 8, ps->hp_plugged);
            break;
        case KEY_F6: /* Fullscreen cycles HW2x -> SW3x -> SW2x -> SW1x */
            ps->scale_mode = (ps->scale_mode + 1) % 4;
            fb_sync(&ps->fb);
            fb_fill_rect(&ps->fb, 0, 0, ps->fb.w, ps->fb.h, COL_BG);
            fb_flush_rgb(&ps->fb, 0, 0, ps->fb.w, ps->fb.h);
            break;
        case KEY_F4: /* Menu toggles YUYV vs UYVY byte order in HW YUV422 mode */
            ps->yuv_swap = !ps->yuv_swap;
            fprintf(stderr, "n770-ytplay: YUV422 byte order = %s\n",
                    ps->yuv_swap ? "UYVY" : "YUYV");
            break;
        default:
            break;
        }
    }

    if (ps->input.tap_ready) {
        int tx = ps->input.tap_x;
        int ty = ps->input.tap_y;
        ps->input.tap_ready = false;
        bool was_osd = (now_us() < ps->osd_until_us) || ps->paused || ps->audio_only;
        ps->osd_until_us = now_us() + 3500000LL;
        ps->osd_dirty = true;

        if (!was_osd)
            return;

        if (ty < 48 && tx < 105) {
            g_quit = 1;
            wake_audio_threads(ps);
        } else if (ty >= ps->fb.h - 60) {
            if (tx < 92) {
                ps->paused = !ps->paused;
                wake_audio_threads(ps);
            } else if (tx >= 260 && tx <= 632 && ps->duration_us > 0) {
                int64_t target = ((int64_t)(tx - 266) * ps->duration_us) / 360;
                request_seek(ps, target);
            } else if (tx >= 635 && tx <= 690) {
                alsa_set_volume_mode(g_vol_pct - 10, ps->hp_plugged);
            } else if (tx >= 740) {
                alsa_set_volume_mode(g_vol_pct + 10, ps->hp_plugged);
            }
        } else {
            ps->paused = !ps->paused;
            wake_audio_threads(ps);
        }
    }
}

static int open_audio_stream(struct player_state *ps)
{
    const char *url = ps->audio_url ? ps->audio_url : ps->video_url;
    if (!url) return -1;

    ps->afmt = avformat_alloc_context();
    ps->afmt->interrupt_callback.callback = interrupt_cb;
    ps->afmt->interrupt_callback.opaque = ps;
    ps->afmt->probesize = 65536;
    ps->afmt->max_analyze_duration = 500000;

    AVDictionary *opts = make_http_opts(ps->user_agent);
    int err = avformat_open_input(&ps->afmt, url, NULL, &opts);
    av_dict_free(&opts);
    if (err < 0) {
        fprintf(stderr, "n770-ytplay: audio open failed: %d\n", err);
        return -1;
    }
    if (avformat_find_stream_info(ps->afmt, NULL) < 0) {
        avformat_close_input(&ps->afmt);
        return -1;
    }

    ps->astream_idx = av_find_best_stream(ps->afmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (ps->astream_idx < 0) {
        avformat_close_input(&ps->afmt);
        return -1;
    }

    AVStream *st = ps->afmt->streams[ps->astream_idx];
    const AVCodec *dec = NULL;
    if (st->codecpar->codec_id == AV_CODEC_ID_AAC)
        dec = avcodec_find_decoder_by_name("aac_fixed");
    if (!dec)
        dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        avformat_close_input(&ps->afmt);
        return -1;
    }

    ps->actx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(ps->actx, st->codecpar);
    if (avcodec_open2(ps->actx, dec, NULL) < 0) {
        avcodec_free_context(&ps->actx);
        avformat_close_input(&ps->afmt);
        return -1;
    }

    /* Snap to exact integer multiple of native TLV320AIC23B rates (44.1 / 48 / 32 kHz) */
    int in_sr = ps->actx->sample_rate > 0 ? ps->actx->sample_rate : 44100;
    int target_rate;
    if (in_sr == 48000 || in_sr == 24000) target_rate = 48000;
    else if (in_sr == 32000 || in_sr == 16000) target_rate = 32000;
    else target_rate = 44100;

    if (open_alsa_pcm(ps, target_rate) < 0)
        ps->audio_rate = target_rate;

    if (ring_init(&ps->ring, ps->audio_rate) < 0) {
        avcodec_free_context(&ps->actx);
        avformat_close_input(&ps->afmt);
        return -1;
    }

    if (ps->afmt->duration > 0)
        ps->duration_us = ps->afmt->duration;

    ps->has_audio = true;
    fprintf(stderr, "n770-ytplay: audio codec=%s hdr_rate=%d out_rate=%d ring=%u frames\n",
            dec->name, ps->actx->sample_rate, ps->audio_rate, PCM_RING_FRAMES);
    return 0;
}

static int open_video_stream(struct player_state *ps)
{
    if (!ps->video_url || ps->audio_only) return -1;

    ps->vfmt = avformat_alloc_context();
    ps->vfmt->interrupt_callback.callback = interrupt_cb;
    ps->vfmt->interrupt_callback.opaque = ps;
    ps->vfmt->probesize = 131072;
    ps->vfmt->max_analyze_duration = 1000000;

    AVDictionary *opts = make_http_opts(ps->user_agent);
    int err = avformat_open_input(&ps->vfmt, ps->video_url, NULL, &opts);
    av_dict_free(&opts);
    if (err < 0) {
        fprintf(stderr, "n770-ytplay: video open failed: %d\n", err);
        return -1;
    }
    if (avformat_find_stream_info(ps->vfmt, NULL) < 0) {
        avformat_close_input(&ps->vfmt);
        return -1;
    }

    ps->vstream_idx = av_find_best_stream(ps->vfmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (ps->vstream_idx < 0) {
        avformat_close_input(&ps->vfmt);
        return -1;
    }

    AVStream *st = ps->vfmt->streams[ps->vstream_idx];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        avformat_close_input(&ps->vfmt);
        return -1;
    }

    ps->vctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(ps->vctx, st->codecpar);
    ps->vctx->flags  |= AV_CODEC_FLAG_LOW_DELAY;
    ps->vctx->flags2 |= AV_CODEC_FLAG2_FAST;
    ps->vctx->skip_loop_filter = AVDISCARD_ALL;
    ps->vctx->skip_idct = AVDISCARD_NONREF;
    /* For 240p+ H.264 on 216/252 MHz ARM9, skip non-ref B-frames from frame 1 (2.3x faster, steady cadence) */
    if (ps->vctx->width * ps->vctx->height > 45000)
        ps->vctx->skip_frame = AVDISCARD_NONREF;
    ps->vctx->thread_count = 1;

    if (avcodec_open2(ps->vctx, dec, NULL) < 0) {
        avcodec_free_context(&ps->vctx);
        avformat_close_input(&ps->vfmt);
        return -1;
    }

    ps->vid_w = ps->vctx->width;
    ps->vid_h = ps->vctx->height;
    if (ps->vfmt->duration > 0 && ps->duration_us <= 0)
        ps->duration_us = ps->vfmt->duration;

    fprintf(stderr, "n770-ytplay: video codec=%s %dx%d\n",
            dec->name, ps->vid_w, ps->vid_h);
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "Usage: n770-ytplay [options] [url]\n"
        "  --video <url>    Video stream URL\n"
        "  --audio <url>    Audio stream URL (DASH separate audio)\n"
        "  --title <str>    Display title in OSD\n"
        "  --ua <str>       HTTP User-Agent\n"
        "  --audio-only     Audio-only mode (lowest CPU/battery)\n"
        "  --sw             Start in software RGB565 mode instead of HWA742 HW YUV422\n"
        "  --uyvy           Use UYVY byte order for HWA742 YUV422\n");
}

int main(int argc, char **argv)
{
    struct player_state ps;
    memset(&ps, 0, sizeof(ps));
    ps.fb.fd = -1;
    ps.astream_idx = -1;
    ps.vstream_idx = -1;
    ps.scale_mode = 0; /* Default: Epson HWA742 hardware YUV422 + 2x smooth pixel doubling! */
    ps.user_agent = "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    pthread_mutex_init(&ps.lock, NULL);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--video") == 0 && i + 1 < argc)
            ps.video_url = argv[++i];
        else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc)
            ps.audio_url = argv[++i];
        else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc)
            ps.title = argv[++i];
        else if (strcmp(argv[i], "--ua") == 0 && i + 1 < argc)
            ps.user_agent = argv[++i];
        else if (strcmp(argv[i], "--audio-only") == 0)
            ps.audio_only = true;
        else if (strcmp(argv[i], "--sw") == 0)
            ps.scale_mode = 2;
        else if (strcmp(argv[i], "--uyvy") == 0)
            ps.yuv_swap = true;
        else if (argv[i][0] != '-' && !ps.video_url)
            ps.video_url = argv[i];
        else {
            usage();
            return 1;
        }
    }

    if (!ps.video_url && !ps.audio_url) {
        usage();
        return 1;
    }
    if (!ps.audio_url) ps.audio_url = ps.video_url;
    ps.dual_stream = (ps.video_url && ps.audio_url && strcmp(ps.video_url, ps.audio_url) != 0);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
    init_yuv_luts();

    if (fb_open(&ps.fb) < 0)
        return 1;
    input_init(&ps.input);
    load_persisted_volume();
    ps.hp_plugged = alsa_headphones_plugged();
    alsa_set_volume_mode(g_vol_pct, ps.hp_plugged);
    fprintf(stderr, "n770-ytplay: output=%s vol=%d%%\n",
            ps.hp_plugged ? "stereo-headphones" : "mono-speaker+voice-boost", g_vol_pct);

    draw_loading_screen(&ps, "Connecting to audio stream...");
    open_audio_stream(&ps);
    /* Re-apply mixer volume after PCM open (codec is now powered ON) */
    if (ps.has_audio)
        alsa_set_volume_mode(g_vol_pct, ps.hp_plugged);
    handle_controls(&ps);
    if (g_quit) goto done;

    /* Start audio producer + ALSA consumer immediately so audio pre-buffers while video opens!
     * Keep startup_hold=true until BOTH audio and video pre-buffers are ready so audio doesn't
     * race ahead of video during startup and cause an opening catch-up stutter. */
    ps.startup_hold = true;
    if (ps.has_audio) {
        reset_audio_clock(&ps, 0);
        if (pthread_create(&ps.audio_prod_tid, NULL, audio_producer_fn, &ps) == 0)
            ps.audio_prod_started = true;
        if (pthread_create(&ps.audio_cons_tid, NULL, audio_consumer_fn, &ps) == 0)
            ps.audio_cons_started = true;
    }

    if (!ps.audio_only && ps.video_url) {
        draw_loading_screen(&ps, "Connecting to video stream...");
        if (open_video_stream(&ps) < 0) {
            if (ps.has_audio)
                ps.audio_only = true;
            else {
                draw_loading_screen(&ps, "Failed to open media stream");
                usleep(1500000);
                goto done;
            }
        } else {
            vq_init(&ps.vq);
            if (pthread_create(&ps.video_read_tid, NULL, video_reader_fn, &ps) == 0)
                ps.video_read_started = true;
        }
    }
    handle_controls(&ps);
    if (g_quit) goto done;

    if (!ps.has_audio && !ps.vctx) {
        draw_loading_screen(&ps, "No playable streams found");
        usleep(1500000);
        goto done;
    }

    /* Pre-buffer both audio (1.5s PCM) and video (>=24 compressed packets) before starting playback */
    if ((ps.has_audio && ps.ring.buffering) || (ps.video_read_started && ps.vq.count < 24)) {
        draw_loading_screen(&ps, "Buffering stream...");
        int64_t wait_end = now_us() + 4500000LL;
        while (!g_quit && now_us() < wait_end) {
            bool a_ready = !ps.has_audio || !ps.ring.buffering || ps.audio_eof;
            bool v_ready = !ps.video_read_started || ps.vq.count >= 24 || ps.video_eof;
            if (a_ready && v_ready)
                break;
            handle_controls(&ps);
            usleep(25000);
        }
        if (g_quit) goto done;
    }

    /* Release startup hold so audio & video launch together at t = 0.000 s! */
    ps.startup_hold = false;
    wake_audio_threads(&ps);

    /* Clear screen once and show brief OSD */
    fb_sync(&ps.fb);
    fb_fill_rect(&ps.fb, 0, 0, ps.fb.w, ps.fb.h, COL_BG);
    fb_flush_rgb(&ps.fb, 0, 0, ps.fb.w, ps.fb.h);
    ps.osd_until_us = now_us() + 3500000LL;
    ps.osd_dirty = true;

    if (ps.audio_only || !ps.vctx) {
        int64_t last_hp_poll = now_us();
        while (!g_quit && !ps.audio_eof) {
            handle_controls(&ps);
            int64_t tnow = now_us();
            maybe_flush_persisted_volume(tnow);
            if (tnow - last_hp_poll >= 1500000LL) {
                bool hp = alsa_headphones_plugged();
                if (hp != ps.hp_plugged) {
                    ps.hp_plugged = hp;
                    alsa_set_volume_mode(g_vol_pct, hp);
                }
                last_hp_poll = tnow;
            }
            draw_audio_only_screen(&ps);
            usleep(150000);
        }
    } else {
        AVFrame  *frm = av_frame_alloc();
        AVRational vtb = ps.vfmt->streams[ps.vstream_idx]->time_base;
        int64_t wall_start = now_us();
        int64_t fps_ts = wall_start;
        int64_t last_hp_poll = wall_start;
        int64_t last_render_us = 0;
        int64_t nonref_until_us = 0;
        bool hd_240p = (ps.vid_w * ps.vid_h > 45000);
        int seen_vflush = 0;
        int fps_cnt = 0;
        bool prev_osd = false;

        while (!g_quit) {
            handle_controls(&ps);
            if (g_quit) break;
            int64_t loop_now = now_us();
            maybe_flush_persisted_volume(loop_now);
            if (loop_now - last_hp_poll >= 2500000LL) {
                bool hp = alsa_headphones_plugged();
                if (hp != ps.hp_plugged) {
                    ps.hp_plugged = hp;
                    alsa_set_volume_mode(g_vol_pct, hp);
                }
                last_hp_poll = loop_now;
            }

            if (ps.paused) {
                int64_t tnow = now_us();
                if (ps.osd_dirty || (tnow - ps.last_osd_draw_us) >= 500000LL) {
                    draw_osd_strips(&ps);
                    ps.last_osd_draw_us = tnow;
                    ps.osd_dirty = false;
                    prev_osd = true;
                }
                usleep(40000);
                wall_start += 40000;
                continue;
            }

            /* Pop pre-buffered compressed H.264 packet from RAM queue (ZERO network wait!) */
            AVPacket *pkt = NULL;
            pthread_mutex_lock(&ps.vq.mu);
            if (seen_vflush != ps.vq.flush_gen) {
                seen_vflush = ps.vq.flush_gen;
                pthread_mutex_unlock(&ps.vq.mu);
                avcodec_flush_buffers(ps.vctx);
                ps.vctx->skip_frame = hd_240p ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
                wall_start = now_us() - ps.seek_target_us;
                continue;
            }
            if (ps.vq.count == 0) {
                if (ps.video_eof) {
                    pthread_mutex_unlock(&ps.vq.mu);
                    if (!ps.has_audio || ps.audio_eof)
                        break;
                    usleep(40000);
                    continue;
                }
                cond_timedwait_ms(&ps.vq.can_read, &ps.vq.mu, 25);
                pthread_mutex_unlock(&ps.vq.mu);
                continue;
            }
            pkt = ps.vq.pkts[ps.vq.rpos];
            ps.vq.pkts[ps.vq.rpos] = NULL;
            ps.vq.rpos = (ps.vq.rpos + 1U) % VPKT_Q_CAP;
            ps.vq.count--;
            uint32_t psz = (pkt && pkt->size > 0) ? (uint32_t)pkt->size : 0U;
            ps.vq.bytes = (ps.vq.bytes > psz) ? (ps.vq.bytes - psz) : 0U;
            if (ps.vq.count <= 140 && ps.vq.bytes <= VPKT_MAX_BYTES / 2)
                pthread_cond_signal(&ps.vq.can_write);
            pthread_mutex_unlock(&ps.vq.mu);

            if (!pkt) continue;

            bool pkt_sent = false;
            while (!pkt_sent && !g_quit && seen_vflush == ps.vq.flush_gen) {
                int sret = avcodec_send_packet(ps.vctx, pkt);
                if (sret == 0) {
                    pkt_sent = true;
                } else if (sret != AVERROR(EAGAIN)) {
                    break;
                }

                while (!g_quit && seen_vflush == ps.vq.flush_gen &&
                       avcodec_receive_frame(ps.vctx, frm) == 0) {
                    int64_t vpts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
                                   ? av_rescale_q(frm->best_effort_timestamp, vtb, AV_TIME_BASE_Q)
                                   : (now_us() - wall_start);
                    if (!ps.has_audio)
                        update_audio_clock_monotonic(&ps, vpts, 0);

                    int64_t mclk = ps.has_audio ? get_master_clock_us(&ps) : (now_us() - wall_start);
                    int64_t diff = vpts - mclk;
                    int64_t cur_us = now_us();
                    bool must_show = (last_render_us == 0) || ((cur_us - last_render_us) >= 150000);

                    /* Skip B-frames BEFORE decoding when behind; never wastefully trash an already-decoded
                     * frame unless truly >180 ms late (HWA742 blit costs only ~2 ms CPU!) */
                    if (!must_show && diff < -2500000) {
                        ps.vctx->skip_frame = AVDISCARD_NONKEY;
                        nonref_until_us = cur_us + 2500000LL;
                        ps.dropped_frames++;
                        continue;
                    } else if (!must_show && diff < -180000) {
                        ps.vctx->skip_frame = AVDISCARD_NONREF;
                        nonref_until_us = cur_us + 2000000LL;
                        ps.dropped_frames++;
                        continue;
                    } else if (diff < -140000) {
                        ps.vctx->skip_frame = AVDISCARD_NONREF;
                        nonref_until_us = cur_us + 2000000LL;
                    } else if (diff > -40000) {
                        if (hd_240p) {
                            ps.vctx->skip_frame = AVDISCARD_NONREF;
                        } else if (cur_us >= nonref_until_us) {
                            ps.vctx->skip_frame = AVDISCARD_DEFAULT;
                        }
                    }

                    /* Tighter, smoother frame pacing (6 ms threshold reduces 3:2 display judder) */
                    while (diff > 6000 && !g_quit && !ps.paused &&
                           seen_vflush == ps.vq.flush_gen) {
                        int64_t slp = (diff > 14000) ? 10000 : (diff - 2000);
                        if (slp < 1000) slp = 1000;
                        usleep((useconds_t)slp);
                        handle_controls(&ps);
                        mclk = ps.has_audio ? get_master_clock_us(&ps) : (now_us() - wall_start);
                        diff = vpts - mclk;
                    }

                    if (g_quit || ps.paused || seen_vflush != ps.vq.flush_gen)
                        break;

                    int64_t tnow = now_us();
                    bool osd_now = (tnow < ps.osd_until_us) || ps.paused;
                    bool osd_cleared = (prev_osd && !osd_now);

                    if (osd_cleared)
                        clear_osd_strips(&ps);

                    if (frm->format == AV_PIX_FMT_YUV420P || frm->format == AV_PIX_FMT_YUVJ420P) {
                        bool hw_done = false;
                        if (ps.scale_mode < 3)
                            hw_done = render_hw_yuv422_double(&ps, frm, osd_now);
                        if (!hw_done) {
                            int vx = 0, vy = 0, vw = ps.fb.w, vh = ps.fb.h;
                            render_sw_rgb565(&ps, frm, osd_now, &vx, &vy, &vw, &vh);
                        }
                    }

                    /* Throttle OSD redraw/flush to 1 Hz (or immediately on input/state change!) */
                    if (osd_now && (ps.osd_dirty || !prev_osd || (tnow - ps.last_osd_draw_us) >= 1000000LL)) {
                        draw_osd_strips(&ps);
                        ps.last_osd_draw_us = tnow;
                        ps.osd_dirty = false;
                    }

                    last_render_us = now_us();
                    prev_osd = osd_now;

                    fps_cnt++;
                    if (last_render_us - fps_ts >= 1000000LL) {
                        ps.fps_disp = fps_cnt;
                        fps_cnt = 0;
                        fps_ts = last_render_us;
                    }
                }
            }
            av_packet_free(&pkt);
        }

        av_frame_free(&frm);
    }

done:
    if (g_vol_dirty)
        save_persisted_volume(g_vol_pct);
    g_quit = 1;
    wake_audio_threads(&ps);
    if (ps.video_read_started)
        pthread_join(ps.video_read_tid, NULL);
    if (ps.audio_prod_started)
        pthread_join(ps.audio_prod_tid, NULL);
    if (ps.audio_cons_started)
        pthread_join(ps.audio_cons_tid, NULL);

    if (ps.pcm) {
        snd_pcm_drop(ps.pcm);
        snd_pcm_close(ps.pcm);
    }
    if (ps.vq.inited)
        vq_destroy(&ps.vq);
    if (ps.has_audio)
        ring_destroy(&ps.ring);
    if (ps.swr) swr_free(&ps.swr);
    if (ps.actx) avcodec_free_context(&ps.actx);
    if (ps.afmt) avformat_close_input(&ps.afmt);
    if (ps.vctx) avcodec_free_context(&ps.vctx);
    if (ps.vfmt) avformat_close_input(&ps.vfmt);

    fprintf(stderr, "n770-ytplay: exit (dropped=%d, alsa_xruns=%d)\n",
            ps.dropped_frames, ps.alsa_xruns);

    input_close(&ps.input);
    fb_close(&ps.fb);
    avformat_network_deinit();
    pthread_mutex_destroy(&ps.lock);
    return 0;
}
