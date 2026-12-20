/*
 * n770-ytparse — Ultra-fast, zero-dependency C JSON extractor for YouTube InnerTube
 * responses on Nokia 770 (OMAP1710 ARM926EJ-S @ 252 MHz, 64 MB RAM).
 *
 * Runs in the background shell pipeline right after curl so MicroPython only ever
 * reads a ~2 KB clean JSON file (avoiding O(N^2) UTF-8 string scanning and heap spikes).
 *
 * Usage:
 *   n770-ytparse search <raw_search.json> <out.json> [max_items]
 *   n770-ytparse player <raw_player.json> <144p|240p|audio> <out.json>
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>

static char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 4 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    if (out_len) *out_len = rd;
    return buf;
}

/* Given pointer p pointing to '{' or '[', return pointer right after matching '}' or ']', or NULL */
static const char *find_balanced_end(const char *p, const char *end)
{
    if (!p || p >= end) return NULL;
    char open = *p;
    char close = (open == '{') ? '}' : ((open == '[') ? ']' : 0);
    if (!close) return NULL;

    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (const char *q = p; q < end; q++) {
        char c = *q;
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
        } else {
            if (c == '"') in_str = true;
            else if (c == open) depth++;
            else if (c == close) {
                if (--depth == 0)
                    return q + 1;
            }
        }
    }
    return NULL;
}

/* Parse a JSON string starting at p (pointing at opening '"'), unescaping into out (ASCII-safe if ascii_only).
 * Returns pointer after closing '"', or NULL. */
static const char *parse_json_str(const char *p, const char *end, char *out, size_t out_sz, bool ascii_only)
{
    if (!p || p >= end || *p != '"') return NULL;
    p++;
    size_t j = 0;
    while (p < end && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && p < end) {
            char e = *p++;
            switch (e) {
            case '"':  c = '"'; break;
            case '\\': c = '\\'; break;
            case '/':  c = '/'; break;
            case 'n': case 'r': case 't': c = ' '; break;
            case 'u':
                if (p + 4 <= end) {
                    char hex[5] = { p[0], p[1], p[2], p[3], 0 };
                    unsigned int cp = (unsigned int)strtoul(hex, NULL, 16);
                    p += 4;
                    if (cp >= 32 && cp < 127)
                        c = (unsigned char)cp;
                    else
                        c = ' ';
                } else {
                    c = ' ';
                }
                break;
            default:
                c = (unsigned char)e;
                break;
            }
        }
        if (ascii_only) {
            if (c < 32 || c >= 127) continue;
        }
        if (j + 1 < out_sz)
            out[j++] = (char)c;
    }
    if (out_sz > 0) out[j] = '\0';
    return (p < end && *p == '"') ? (p + 1) : NULL;
}

/* Find substring needle inside [start, end) using fast memchr */
static const char *find_in_range(const char *start, const char *end, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || (size_t)(end - start) < nlen) return NULL;
    const char *p = start;
    const char *lim = end - nlen;
    int c0 = (unsigned char)needle[0];
    while (p <= lim) {
        p = (const char *)memchr(p, c0, (size_t)(lim - p + 1));
        if (!p) return NULL;
        if (memcmp(p, needle, nlen) == 0)
            return p;
        p++;
    }
    return NULL;
}

/* Find `"key":"..."` in [start, end) and extract string value */
static bool extract_str_field(const char *start, const char *end, const char *key,
                              char *out, size_t out_sz, bool ascii_only)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = find_in_range(start, end, pat);
    if (!p) {
        if (out_sz > 0) out[0] = '\0';
        return false;
    }
    p += strlen(pat) - 1; /* point at opening '"' */
    return parse_json_str(p, end, out, out_sz, ascii_only) != NULL;
}

/* Find `"key":1234` in [start, end) and extract integer value */
static bool extract_int_field(const char *start, const char *end, const char *key, int *out_val)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = find_in_range(start, end, pat);
    if (!p) return false;
    p += strlen(pat);
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || (!isdigit((unsigned char)*p) && *p != '-')) return false;
    *out_val = (int)strtol(p, NULL, 10);
    return true;
}

/* Find `"key":{...}` sub-object in [start, end), setting sub_s and sub_e */
static bool extract_obj_field(const char *start, const char *end, const char *key,
                              const char **sub_s, const char **sub_e)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":{", key);
    const char *p = find_in_range(start, end, pat);
    if (!p) return false;
    p += strlen(pat) - 1; /* point at '{' */
    const char *e = find_balanced_end(p, end);
    if (!e) return false;
    *sub_s = p;
    *sub_e = e;
    return true;
}

/* Extract YouTube text object (`{"runs":[{"text":"..."}]}` or `{"simpleText":"..."}`) */
static bool extract_yt_text(const char *start, const char *end, const char *key,
                            char *out, size_t out_sz)
{
    const char *os, *oe;
    if (!extract_obj_field(start, end, key, &os, &oe)) {
        if (out_sz > 0) out[0] = '\0';
        return false;
    }
    if (extract_str_field(os, oe, "text", out, out_sz, true))
        return true;
    if (extract_str_field(os, oe, "simpleText", out, out_sz, true))
        return true;
    if (out_sz > 0) out[0] = '\0';
    return false;
}

static void write_json_escaped(FILE *f, const char *s)
{
    fputc('"', f);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"') fputs("\\\"", f);
        else if (c == '\\') fputs("\\\\", f);
        else if (c < 32) fputc(' ', f);
        else fputc((char)c, f);
    }
    fputc('"', f);
}

static bool is_valid_vid(const char *id)
{
    if (strlen(id) != 11) return false;
    for (int i = 0; i < 11; i++) {
        char c = id[i];
        if (!isalnum((unsigned char)c) && c != '-' && c != '_')
            return false;
    }
    return true;
}

static int cmd_search(const char *in_path, const char *out_path, int max_items)
{
    size_t len = 0;
    char *buf = read_whole_file(in_path, &len);
    if (!buf) return 1;

    FILE *out = fopen(out_path, "wb");
    if (!out) { free(buf); return 1; }

    const char *cur = buf;
    const char *end = buf + len;
    const char *marker = "\"videoRenderer\":{";
    size_t mlen = strlen(marker);

    char seen[32][12];
    int count = 0;

    fputc('[', out);
    while (count < max_items && count < 32) {
        const char *p = find_in_range(cur, end, marker);
        if (!p) break;
        const char *obj_s = p + mlen - 1;
        const char *obj_e = find_balanced_end(obj_s, end);
        if (!obj_e) break;
        cur = obj_e;

        char vid[32] = {0}, title[96] = {0}, chan[48] = {0}, dur[24] = {0}, views[32] = {0};
        if (!extract_str_field(obj_s, obj_e, "videoId", vid, sizeof(vid), true))
            continue;
        if (!is_valid_vid(vid))
            continue;

        bool dup = false;
        for (int i = 0; i < count; i++) {
            if (strcmp(seen[i], vid) == 0) { dup = true; break; }
        }
        if (dup) continue;
        strcpy(seen[count], vid);

        extract_yt_text(obj_s, obj_e, "title", title, sizeof(title));
        if (!title[0]) strcpy(title, vid);

        if (!extract_yt_text(obj_s, obj_e, "ownerText", chan, sizeof(chan)))
            extract_yt_text(obj_s, obj_e, "longBylineText", chan, sizeof(chan));
        if (!chan[0]) strcpy(chan, "YouTube");

        extract_yt_text(obj_s, obj_e, "lengthText", dur, sizeof(dur));
        if (!dur[0]) strcpy(dur, "LIVE");

        extract_yt_text(obj_s, obj_e, "shortViewCountText", views, sizeof(views));

        char thumb[96];
        snprintf(thumb, sizeof(thumb), "https://i.ytimg.com/vi/%s/mqdefault.jpg", vid);

        if (count > 0) fputc(',', out);
        fputs("{\"id\":", out); write_json_escaped(out, vid);
        fputs(",\"title\":", out); write_json_escaped(out, title);
        fputs(",\"channel\":", out); write_json_escaped(out, chan);
        fputs(",\"duration\":", out); write_json_escaped(out, dur);
        fputs(",\"views\":", out); write_json_escaped(out, views);
        fputs(",\"thumb\":", out); write_json_escaped(out, thumb);
        fputc('}', out);
        count++;
    }
    fputs("]\n", out);
    fclose(out);
    free(buf);
    return 0;
}

struct yt_fmt {
    int itag;
    int height;
    bool audio_default;
    bool has_audio_track;
    char mime[64];
    char url[4096];
};

static int scan_format_array(const char *sd_s, const char *sd_e, const char *arr_key,
                             struct yt_fmt *fmts, int max_fmts)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":[", arr_key);
    const char *p = find_in_range(sd_s, sd_e, pat);
    if (!p) return 0;
    const char *arr_s = p + strlen(pat) - 1;
    const char *arr_e = find_balanced_end(arr_s, sd_e);
    if (!arr_e) return 0;

    int n = 0;
    const char *cur = arr_s + 1;
    while (cur < arr_e && n < max_fmts) {
        while (cur < arr_e && *cur != '{') cur++;
        if (cur >= arr_e) break;
        const char *oe = find_balanced_end(cur, arr_e);
        if (!oe) break;

        struct yt_fmt *f = &fmts[n];
        memset(f, 0, sizeof(*f));
        if (extract_str_field(cur, oe, "url", f->url, sizeof(f->url), false) && f->url[0]) {
            extract_int_field(cur, oe, "itag", &f->itag);
            extract_int_field(cur, oe, "height", &f->height);
            extract_str_field(cur, oe, "mimeType", f->mime, sizeof(f->mime), true);
            f->has_audio_track = (find_in_range(cur, oe, "\"audioTrack\"") != NULL);
            f->audio_default = (find_in_range(cur, oe, "\"audioIsDefault\":true") != NULL) ||
                               (find_in_range(cur, oe, "\"audioIsDefault\": true") != NULL);
            n++;
        }
        cur = oe;
    }
    return n;
}

static struct yt_fmt *find_by_itag(struct yt_fmt *fmts, int n, int itag)
{
    for (int i = 0; i < n; i++)
        if (fmts[i].itag == itag) return &fmts[i];
    return NULL;
}

static struct yt_fmt *find_audio_by_itag(struct yt_fmt *fmts, int n, int itag)
{
    struct yt_fmt *fallback = NULL;
    for (int i = 0; i < n; i++) {
        if (fmts[i].itag != itag) continue;
        if (fmts[i].audio_default || !fmts[i].has_audio_track)
            return &fmts[i];
        if (!fallback) fallback = &fmts[i];
    }
    return fallback;
}

static int cmd_player(const char *in_path, const char *quality, const char *out_path)
{
    size_t len = 0;
    char *buf = read_whole_file(in_path, &len);
    if (!buf) return 1;

    FILE *out = fopen(out_path, "wb");
    if (!out) { free(buf); return 1; }

    const char *end = buf + len;
    char title[96] = {0}, status[32] = {0}, reason[96] = {0};

    const char *vd_s, *vd_e;
    if (extract_obj_field(buf, end, "videoDetails", &vd_s, &vd_e))
        extract_str_field(vd_s, vd_e, "title", title, sizeof(title), true);

    const char *ps_s, *ps_e;
    if (extract_obj_field(buf, end, "playabilityStatus", &ps_s, &ps_e)) {
        extract_str_field(ps_s, ps_e, "status", status, sizeof(status), true);
        extract_str_field(ps_s, ps_e, "reason", reason, sizeof(reason), true);
    }

    const char *sd_s, *sd_e;
    if (!extract_obj_field(buf, end, "streamingData", &sd_s, &sd_e)) {
        fputs("{\"ok\":false,\"error\":", out);
        write_json_escaped(out, reason[0] ? reason : (status[0] ? status : "No streamingData"));
        fputs("}\n", out);
        fclose(out);
        free(buf);
        return 0;
    }

    struct yt_fmt *afmts = calloc(48, sizeof(struct yt_fmt));
    struct yt_fmt *pfmts = calloc(12, sizeof(struct yt_fmt));
    if (!afmts || !pfmts) {
        free(afmts); free(pfmts); free(buf); fclose(out);
        return 1;
    }

    int na = scan_format_array(sd_s, sd_e, "adaptiveFormats", afmts, 48);
    int np = scan_format_array(sd_s, sd_e, "formats", pfmts, 12);

    /* Prefer itag 140 (plain AAC-LC 44.1kHz, default audio track: 3-4x less CPU on ARM9 than itag 139 HE-AACv1 SBR!) */
    struct yt_fmt *a_sel = find_audio_by_itag(afmts, na, 140);
    if (!a_sel) a_sel = find_audio_by_itag(afmts, na, 139);
    if (!a_sel) {
        for (int i = 0; i < na; i++)
            if (strstr(afmts[i].mime, "audio/mp4")) { a_sel = &afmts[i]; break; }
    }

    struct yt_fmt *v_144 = find_by_itag(afmts, na, 160);
    struct yt_fmt *v_240 = find_by_itag(afmts, na, 133);
    for (int i = 0; i < na; i++) {
        if (strstr(afmts[i].mime, "video/mp4") && strstr(afmts[i].mime, "avc1")) {
            if (!v_144 && afmts[i].height > 0 && afmts[i].height <= 144) v_144 = &afmts[i];
            if (!v_240 && afmts[i].height > 0 && afmts[i].height <= 240) v_240 = &afmts[i];
        }
    }

    const char *v_url = "";
    const char *a_url = a_sel ? a_sel->url : "";
    bool audio_only = (strcmp(quality, "audio") == 0);
    char label[48] = "AAC Audio";

    if (audio_only && a_url[0]) {
        v_url = "";
        snprintf(label, sizeof(label), "AAC Audio (itag %d)", a_sel->itag);
    } else {
        struct yt_fmt *v_sel = (strcmp(quality, "240p") == 0)
                               ? (v_240 ? v_240 : v_144)
                               : (v_144 ? v_144 : v_240);
        if (v_sel && a_url[0]) {
            v_url = v_sel->url;
            snprintf(label, sizeof(label), "%dp H.264+AAC", v_sel->height ? v_sel->height : 144);
        } else if (np > 0) {
            v_url = pfmts[0].url;
            a_url = pfmts[0].url;
            snprintf(label, sizeof(label), "%dp MP4", pfmts[0].height ? pfmts[0].height : 360);
        } else if (a_url[0]) {
            v_url = "";
            audio_only = true;
            snprintf(label, sizeof(label), "AAC Audio");
        }
    }

    if (!v_url[0] && !a_url[0]) {
        fputs("{\"ok\":false,\"error\":", out);
        write_json_escaped(out, reason[0] ? reason : "No playable H.264/AAC stream");
        fputs("}\n", out);
    } else {
        fputs("{\"ok\":true,\"video_url\":", out); write_json_escaped(out, v_url);
        fputs(",\"audio_url\":", out); write_json_escaped(out, a_url);
        fputs(",\"audio_only\":", out); fputs(audio_only ? "true" : "false", out);
        fputs(",\"title\":", out); write_json_escaped(out, title);
        fputs(",\"label\":", out); write_json_escaped(out, label);
        fputs("}\n", out);
    }

    free(afmts);
    free(pfmts);
    free(buf);
    fclose(out);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && strcmp(argv[1], "search") == 0) {
        int max_items = (argc >= 5) ? atoi(argv[4]) : 12;
        if (max_items <= 0 || max_items > 32) max_items = 12;
        return cmd_search(argv[2], argv[3], max_items);
    }
    if (argc >= 5 && strcmp(argv[1], "player") == 0) {
        return cmd_player(argv[3], argv[2], argv[4]);
    }
    fprintf(stderr, "Usage:\n  %s search <in.json> <out.json> [max]\n  %s player <144p|240p|audio> <in.json> <out.json>\n",
            argv[0], argv[0]);
    return 1;
}
