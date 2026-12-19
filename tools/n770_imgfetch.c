/*
 * n770-imgfetch — Lightweight HTTP(S) image fetcher + RGB565 downscaler
 * for Nokia 770 (OMAP1710 ARM926EJ-S, 64 MB RAM, LVGL 9 RGB565).
 *
 * Links exclusively against already-installed system libraries:
 *   -lcurl -ljpeg -lpng16 -lz -lm
 *
 * Usage:
 *   n770-imgfetch <url> <out.565> <max_w> <max_h> [fit|cover]
 *   n770-imgfetch --batch <jobs_tsv_file>
 *     (each line: url\tout_path\tmax_w\tmax_h\tmode)
 *
 * Output file format (atomic rename from <out>.tmp):
 *   Bytes 0..3: "N565"
 *   Bytes 4..5: uint16_t width  (LE)
 *   Bytes 6..7: uint16_t height (LE)
 *   Bytes 8.. : width * height * 2 bytes RGB565 (LE)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <setjmp.h>
#include <unistd.h>
#include <sys/stat.h>

#include <curl/curl.h>
#include <jpeglib.h>
#include <png.h>

#define MAX_DL_BYTES   (3 * 1024 * 1024)
#define MAX_IMG_DIM    4096
#define BG_R           0x16
#define BG_G           0x1B
#define BG_B           0x22

struct mem_buf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      overflow;
};

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    struct mem_buf *mb = (struct mem_buf *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (mb->len + n > MAX_DL_BYTES) {
        mb->overflow = 1;
        return 0;
    }
    if (mb->len + n > mb->cap) {
        size_t ncap = mb->cap ? mb->cap * 2 : 65536;
        while (ncap < mb->len + n)
            ncap *= 2;
        if (ncap > MAX_DL_BYTES)
            ncap = MAX_DL_BYTES;
        uint8_t *nb = (uint8_t *)realloc(mb->data, ncap);
        if (!nb) {
            mb->overflow = 1;
            return 0;
        }
        mb->data = nb;
        mb->cap = ncap;
    }
    memcpy(mb->data + mb->len, ptr, n);
    mb->len += n;
    return n;
}

static int fetch_url(CURL *curl, const char *url, struct mem_buf *mb)
{
    mb->len = 0;
    mb->overflow = 0;

    if (strncmp(url, "file://", 7) == 0 || url[0] == '/') {
        const char *path = (url[0] == '/') ? url : url + 7;
        FILE *f = fopen(path, "rb");
        if (!f)
            return -1;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz <= 0 || sz > MAX_DL_BYTES) {
            fclose(f);
            return -1;
        }
        fseek(f, 0, SEEK_SET);
        if ((size_t)sz > mb->cap) {
            uint8_t *nb = (uint8_t *)realloc(mb->data, (size_t)sz);
            if (!nb) {
                fclose(f);
                return -1;
            }
            mb->data = nb;
            mb->cap = (size_t)sz;
        }
        size_t rd = fread(mb->data, 1, (size_t)sz, f);
        fclose(f);
        mb->len = rd;
        return (rd == (size_t)sz) ? 0 : -1;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, mb);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "n770OS-Mastodon/1.0");
    curl_easy_setopt(curl, CURLOPT_CAINFO, "/etc/ssl/certs/ca-certificates.crt");

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK || mb->overflow || mb->len < 16)
        return -1;

    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (code >= 400)
        return -1;
    return 0;
}

/* ---- JPEG Decoder (with DCT hardware-friendly pre-scaling!) ---- */
struct my_jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf jbuf;
};

static void my_jpeg_error_exit(j_common_ptr cinfo)
{
    struct my_jpeg_err *e = (struct my_jpeg_err *)cinfo->err;
    longjmp(e->jbuf, 1);
}

static uint8_t *decode_jpeg_rgb(const uint8_t *buf, size_t len,
                                int max_w, int max_h,
                                int *out_w, int *out_h)
{
    struct jpeg_decompress_struct cinfo;
    struct my_jpeg_err jerr;
    uint8_t * volatile rgb = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_jpeg_error_exit;
    if (setjmp(jerr.jbuf)) {
        free(rgb);
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, buf, (unsigned long)len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    if (cinfo.image_width == 0 || cinfo.image_height == 0 ||
        cinfo.image_width > MAX_IMG_DIM || cinfo.image_height > MAX_IMG_DIM) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    /* Choose largest DCT shrink factor that stays >= target size */
    int target = (max_w > max_h) ? max_w : max_h;
    int denom = 1;
    if ((int)cinfo.image_width >= target * 8 && (int)cinfo.image_height >= target * 8)
        denom = 8;
    else if ((int)cinfo.image_width >= target * 4 && (int)cinfo.image_height >= target * 4)
        denom = 4;
    else if ((int)cinfo.image_width >= target * 2 && (int)cinfo.image_height >= target * 2)
        denom = 2;

    cinfo.scale_num = 1;
    cinfo.scale_denom = (unsigned int)denom;
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;

    jpeg_start_decompress(&cinfo);

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h * 3 > 12 * 1024 * 1024) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    rgb = (uint8_t *)malloc((size_t)w * (size_t)h * 3);
    if (!rgb) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    size_t row_stride = (size_t)w * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *out_w = w;
    *out_h = h;
    return rgb;
}

/* ---- PNG Decoder (blends alpha onto dark card BG_R/BG_G/BG_B) ---- */
struct png_mem_reader {
    const uint8_t *data;
    size_t len;
    size_t pos;
};

static void png_read_mem_cb(png_structp png_ptr, png_bytep out, png_size_t count)
{
    struct png_mem_reader *r = (struct png_mem_reader *)png_get_io_ptr(png_ptr);
    if (r->pos + count > r->len)
        png_error(png_ptr, "EOF");
    memcpy(out, r->data + r->pos, count);
    r->pos += count;
}

static uint8_t *decode_png_rgb(const uint8_t *buf, size_t len,
                               int *out_w, int *out_h)
{
    if (len < 8 || png_sig_cmp(buf, 0, 8) != 0)
        return NULL;

    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr)
        return NULL;
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        return NULL;
    }

    uint8_t * volatile rgb = NULL;
    png_bytep * volatile rows = NULL;

    if (setjmp(png_jmpbuf(png_ptr))) {
        free(rows);
        free(rgb);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    struct png_mem_reader reader = { buf, len, 0 };
    png_set_read_fn(png_ptr, &reader, png_read_mem_cb);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    int bit_depth = png_get_bit_depth(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);

    if (w == 0 || h == 0 || w > MAX_IMG_DIM || h > MAX_IMG_DIM ||
        (size_t)w * (size_t)h * 3 > 12 * 1024 * 1024) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    if (bit_depth == 16)
        png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png_ptr);

    png_color_16 bg = { 0, BG_R, BG_G, BG_B, 0 };
    png_set_background(png_ptr, &bg, PNG_BACKGROUND_GAMMA_SCREEN, 0, 1.0);
    png_read_update_info(png_ptr, info_ptr);

    int channels = png_get_channels(png_ptr, info_ptr);
    if (channels != 3) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    rgb = (uint8_t *)malloc((size_t)w * (size_t)h * 3);
    rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!rgb || !rows) {
        free(rows);
        free(rgb);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    for (png_uint_32 y = 0; y < h; y++)
        rows[y] = rgb + (size_t)y * (size_t)w * 3;

    png_read_image(png_ptr, rows);
    png_read_end(png_ptr, NULL);
    free(rows);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);

    *out_w = (int)w;
    *out_h = (int)h;
    return rgb;
}

/* ---- Integer Area-Average Box Resize + RGB565 Conversion ---- */
static int write_resized_rgb565(const uint8_t *src, int sw, int sh,
                                int max_w, int max_h, int cover,
                                const char *out_path)
{
    int sx0 = 0, sy0 = 0, cw = sw, ch = sh;
    int dw = max_w, dh = max_h;

    if (cover) {
        /* Center-crop source to match max_w:max_h aspect ratio */
        if ((int64_t)sw * max_h > (int64_t)sh * max_w) {
            cw = (int)(((int64_t)sh * max_w) / max_h);
            if (cw < 1) cw = 1;
            sx0 = (sw - cw) / 2;
        } else {
            ch = (int)(((int64_t)sw * max_h) / max_w);
            if (ch < 1) ch = 1;
            sy0 = (sh - ch) / 2;
        }
        dw = max_w;
        dh = max_h;
    } else {
        /* Fit inside max_w x max_h preserving aspect ratio (no upscaling small images) */
        if (sw <= max_w && sh <= max_h) {
            dw = sw;
            dh = sh;
        } else if ((int64_t)sw * max_h >= (int64_t)sh * max_w) {
            dw = max_w;
            dh = (int)(((int64_t)sh * max_w + sw / 2) / sw);
        } else {
            dh = max_h;
            dw = (int)(((int64_t)sw * max_h + sh / 2) / sh);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }

    uint16_t *dst = (uint16_t *)malloc((size_t)dw * (size_t)dh * sizeof(uint16_t));
    if (!dst)
        return -1;

    for (int dy = 0; dy < dh; dy++) {
        int y0 = sy0 + (dy * ch) / dh;
        int y1 = sy0 + ((dy + 1) * ch) / dh;
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;

        for (int dx = 0; dx < dw; dx++) {
            int x0 = sx0 + (dx * cw) / dw;
            int x1 = sx0 + ((dx + 1) * cw) / dw;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;

            uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = y0; y < y1; y++) {
                const uint8_t *row = src + ((size_t)y * (size_t)sw + (size_t)x0) * 3;
                for (int x = x0; x < x1; x++) {
                    sr += row[0];
                    sg += row[1];
                    sb += row[2];
                    row += 3;
                    cnt++;
                }
            }
            uint32_t r = sr / cnt;
            uint32_t g = sg / cnt;
            uint32_t b = sb / cnt;
            dst[(size_t)dy * (size_t)dw + (size_t)dx] =
                (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
        }
    }

    /* Bake subtle 4px rounded corners into RGB565 (blended to card #161B22)
     * so LVGL can blit directly with clip_corner=False at full speed! */
    if (dw >= 16 && dh >= 16) {
        const uint16_t bg565 = (uint16_t)(((BG_R & 0xF8u) << 8) | ((BG_G & 0xFCu) << 3) | (BG_B >> 3));
        static const uint8_t cut_len[4] = { 3, 2, 1, 1 };
        for (int r = 0; r < 4; r++) {
            int n = cut_len[r];
            for (int c = 0; c < n; c++) {
                dst[(size_t)r * dw + c] = bg565;
                dst[(size_t)r * dw + (dw - 1 - c)] = bg565;
                dst[(size_t)(dh - 1 - r) * dw + c] = bg565;
                dst[(size_t)(dh - 1 - r) * dw + (dw - 1 - c)] = bg565;
            }
        }
    }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", out_path, (int)getpid());
    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        free(dst);
        return -1;
    }

    uint8_t hdr[8];
    hdr[0] = 'N'; hdr[1] = '5'; hdr[2] = '6'; hdr[3] = '5';
    hdr[4] = (uint8_t)(dw & 0xFF);
    hdr[5] = (uint8_t)((dw >> 8) & 0xFF);
    hdr[6] = (uint8_t)(dh & 0xFF);
    hdr[7] = (uint8_t)((dh >> 8) & 0xFF);

    int ok = (fwrite(hdr, 1, 8, f) == 8) &&
             (fwrite(dst, 2, (size_t)dw * (size_t)dh, f) == (size_t)dw * (size_t)dh);
    fclose(f);
    free(dst);

    if (!ok || rename(tmp_path, out_path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static int process_one(CURL *curl, struct mem_buf *mb,
                       const char *url, const char *out_path,
                       int max_w, int max_h, int cover)
{
    struct stat st;
    if (stat(out_path, &st) == 0 && st.st_size > 8)
        return 0; /* Already cached */

    if (max_w < 8 || max_h < 8 || max_w > 800 || max_h > 480)
        return -1;

    if (fetch_url(curl, url, mb) != 0)
        return -1;

    int sw = 0, sh = 0;
    uint8_t *rgb = NULL;

    /* Detect format by magic bytes */
    if (mb->len >= 3 && mb->data[0] == 0xFF && mb->data[1] == 0xD8 && mb->data[2] == 0xFF) {
        rgb = decode_jpeg_rgb(mb->data, mb->len, max_w, max_h, &sw, &sh);
    } else if (mb->len >= 8 && png_sig_cmp(mb->data, 0, 8) == 0) {
        rgb = decode_png_rgb(mb->data, mb->len, &sw, &sh);
    } else {
        return -2; /* Unsupported format (e.g. WebP/GIF) */
    }

    if (!rgb)
        return -1;

    int rc = write_resized_rgb565(rgb, sw, sh, max_w, max_h, cover, out_path);
    free(rgb);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage:\n  %s <url> <out.565> <max_w> <max_h> [fit|cover]\n  %s --batch <jobfile>\n",
                argv[0], argv[0]);
        return 2;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    CURL *curl = curl_easy_init();
    if (!curl)
        return 1;

    struct mem_buf mb = { NULL, 0, 0, 0 };
    int ret = 0;

    if (strcmp(argv[1], "--batch") == 0) {
        FILE *jf = fopen(argv[2], "r");
        if (!jf) {
            ret = 1;
        } else {
            char line[1536];
            while (fgets(line, sizeof(line), jf)) {
                size_t l = strlen(line);
                while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
                    line[--l] = '\0';
                if (l == 0)
                    continue;
                char *url = line;
                char *p1 = strchr(url, '\t');
                if (!p1) continue;
                *p1++ = '\0';
                char *out = p1;
                char *p2 = strchr(out, '\t');
                if (!p2) continue;
                *p2++ = '\0';
                char *ws = p2;
                char *p3 = strchr(ws, '\t');
                if (!p3) continue;
                *p3++ = '\0';
                char *hs = p3;
                char *p4 = strchr(hs, '\t');
                int cover = 0;
                if (p4) {
                    *p4++ = '\0';
                    cover = (strcmp(p4, "cover") == 0);
                }
                int mw = atoi(ws);
                int mh = atoi(hs);
                int rc = process_one(curl, &mb, url, out, mw, mh, cover);
    if (rc != 0) {
        char epath[540];
        snprintf(epath, sizeof(epath), "%s.err", out);
        FILE *ef = fopen(epath, "wb");
        if (ef) fclose(ef);
    }
            }
            fclose(jf);
        }
    } else {
        if (argc < 5) {
            ret = 2;
        } else {
            int mw = atoi(argv[3]);
            int mh = atoi(argv[4]);
            int cover = (argc >= 6 && strcmp(argv[5], "cover") == 0);
            ret = (process_one(curl, &mb, argv[1], argv[2], mw, mh, cover) == 0) ? 0 : 1;
        }
    }

    free(mb.data);
    curl_easy_cleanup(curl);
    curl_global_cleanup();
    return ret;
}
