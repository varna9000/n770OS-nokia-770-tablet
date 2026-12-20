"""
n770OS Standalone YouTube InnerTube API Client + RGB565 Thumbnail Cache
Designed for Nokia 770 (252 MHz ARM926EJ-S, 64 MB RAM, 6 MB MicroPython heap):
- 100% standalone directly against YouTube InnerTube HTTPS endpoints (no proxy / no API key)
- Background shell pipeline runs /usr/bin/curl + /usr/bin/n770-ytparse (C JSON parser),
  discarding the ~500 KB raw YouTube response before MicroPython ever touches it!
- MicroPython only reads a tiny ~2 KB clean JSON file -> zero UI freeze, <10 KB heap!
- Batch thumbnail fetcher (/usr/bin/n770-imgfetch --batch) downloads crisp 128x72 RGB565 thumbs
"""

import gc
import json
import os
import time

TMP_DIR = "/tmp/yt_api"
IMG_DIR = "/tmp/yt_img"
CACHE_PATH = "/tmp/yt_last_results.json"
HISTORY_PATH = "/root/.n770_yt_history.json"
PLAY_ARGS_PATH = "/tmp/yt_play_args.env"
CA_BUNDLE = "/etc/ssl/certs/ca-certificates.crt"

WEB_UA = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36"
IOS_UA = "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)"

WEB_CTX = {
    "client": {
        "clientName": "WEB",
        "clientVersion": "2.20260708.00.00",
        "hl": "en",
        "gl": "US",
    }
}

IOS_CTX = {
    "client": {
        "clientName": "IOS_PRODUCER",
        "clientVersion": "0.147.945",
        "deviceMake": "Apple",
        "deviceModel": "iPhone16,2",
        "osName": "iPhone",
        "osVersion": "18.3.2.22D82",
        "hl": "en",
        "gl": "US",
    }
}

_seq = 0


def _ensure_dirs():
    for d in (TMP_DIR, IMG_DIR):
        try:
            os.mkdir(d)
        except OSError:
            pass


def _safe_rm(path):
    try:
        os.remove(path)
    except OSError:
        pass


def _sh_quote(s):
    return "'" + (s or "").replace("'", "'\\''") + "'"


def _clean_text(s, max_len=80):
    if not s:
        return ""
    out = []
    for ch in s:
        o = ord(ch)
        if 32 <= o < 127:
            out.append(ch)
        elif ch in ("\n", "\r", "\t"):
            out.append(" ")
    res = " ".join("".join(out).split())
    if len(res) > max_len:
        res = res[:max_len - 2] + ".."
    return res


def is_video_id(s):
    s = (s or "").strip()
    if len(s) != 11:
        return False
    for ch in s:
        if not (("a" <= ch <= "z") or ("A" <= ch <= "Z") or ("0" <= ch <= "9") or ch in ("-", "_")):
            return False
    return True


def extract_video_id(query):
    """If user typed a YouTube URL or 11-char video ID, return the videoId; else None."""
    q = (query or "").strip()
    if is_video_id(q):
        return q
    for pat in ("v=", "youtu.be/", "/shorts/", "/embed/"):
        idx = q.find(pat)
        if idx >= 0:
            cand = q[idx + len(pat):idx + len(pat) + 11]
            if is_video_id(cand):
                return cand
    return None


def parse_search_file(path, limit=12):
    """Read tiny ~2 KB pre-parsed JSON produced by /usr/bin/n770-ytparse."""
    try:
        with open(path, "r") as f:
            items = json.load(f)
        if isinstance(items, list):
            return items[:limit]
    except Exception:
        pass
    return []


def parse_player_file(path, quality="144p"):
    """Read tiny ~2 KB pre-parsed player JSON produced by /usr/bin/n770-ytparse."""
    try:
        with open(path, "r") as f:
            d = json.load(f)
    except Exception:
        return None, "Could not parse stream response"
    if not isinstance(d, dict):
        return None, "Invalid stream response"
    if not d.get("ok"):
        return None, d.get("error", "Stream unavailable")
    return d, None


class AsyncCurlJob:
    def __init__(self, endpoint, body_dict, user_agent, parse_cmd, timeout=20, extra_headers=""):
        global _seq
        _ensure_dirs()
        _seq += 1
        base = "%s/req_%d_%d" % (TMP_DIR, _seq, time.ticks_ms() & 0xFFFF)
        self.req_path = base + ".req"
        self.raw_path = base + ".raw"
        self.out_path = base + ".json"
        self.done_path = base + ".done"
        self.start_ms = time.ticks_ms()
        self.timeout_ms = (timeout + 6) * 1000
        self.finished = False
        self.http_code = 0

        with open(self.req_path, "w") as f:
            json.dump(body_dict, f)

        url = "https://www.youtube.com/youtubei/v1/%s?prettyPrint=false" % endpoint
        cmd = (
            "( /usr/bin/n770-timesync >/dev/null 2>&1 || true; "
            "CODE=$(/usr/bin/curl -sS --compressed -m %d --connect-timeout 10 "
            "--cacert %s -A %s -H 'Content-Type: application/json' %s "
            "--data-binary @%s -o %s -w '%%{http_code}' %s 2>/dev/null || echo 000); "
            "if [ \"$CODE\" = 200 ]; then %s %s %s 2>/dev/null || true; fi; "
            "rm -f %s %s; "
            "echo \"$CODE\" > %s.tmp && mv %s.tmp %s ) >/dev/null 2>&1 &"
        ) % (
            timeout,
            _sh_quote(CA_BUNDLE),
            _sh_quote(user_agent),
            extra_headers,
            _sh_quote(self.req_path),
            _sh_quote(self.raw_path),
            _sh_quote(url),
            parse_cmd,
            _sh_quote(self.raw_path),
            _sh_quote(self.out_path),
            _sh_quote(self.raw_path),
            _sh_quote(self.req_path),
            _sh_quote(self.done_path),
            _sh_quote(self.done_path),
            _sh_quote(self.done_path),
        )
        os.system(cmd)

    def poll(self):
        if self.finished:
            return True
        try:
            with open(self.done_path, "r") as f:
                code_s = f.read().strip()
            self.http_code = int(code_s) if code_s.isdigit() else 0
            self.finished = True
            return True
        except OSError:
            pass
        if time.ticks_diff(time.ticks_ms(), self.start_ms) > self.timeout_ms:
            self.http_code = 0
            self.finished = True
            return True
        return False

    def cleanup(self):
        _safe_rm(self.req_path)
        _safe_rm(self.raw_path)
        _safe_rm(self.out_path)
        _safe_rm(self.done_path)


def start_search(query):
    return AsyncCurlJob(
        "search",
        {"query": query, "context": WEB_CTX},
        WEB_UA,
        "/usr/bin/n770-ytparse search",
        timeout=20,
    )


def start_resolve(video_id, quality="144p"):
    q = quality if quality in ("144p", "240p", "audio") else "144p"
    return AsyncCurlJob(
        "player",
        {"videoId": video_id, "contentCheckOk": True, "racyCheckOk": True, "context": IOS_CTX},
        IOS_UA,
        "/usr/bin/n770-ytparse player %s" % q,
        timeout=20,
        extra_headers="-H 'X-YouTube-Client-Name: 92' -H 'X-YouTube-Client-Version: 0.147.945'",
    )


def write_play_args(stream_info, fallback_title=""):
    title = stream_info.get("title") or fallback_title or "YouTube"
    title = _clean_text(title, 60)
    lines = [
        "YT_VIDEO=" + _sh_quote(stream_info.get("video_url", "")),
        "YT_AUDIO=" + _sh_quote(stream_info.get("audio_url", "")),
        "YT_TITLE=" + _sh_quote(title),
        "YT_UA=" + _sh_quote(IOS_UA),
        "YT_AUDIO_ONLY=" + ("1" if stream_info.get("audio_only") else "0"),
    ]
    tmp = PLAY_ARGS_PATH + ".tmp"
    with open(tmp, "w") as f:
        f.write("\n".join(lines) + "\n")
    os.rename(tmp, PLAY_ARGS_PATH)


def save_last_results(query, videos):
    try:
        tmp = CACHE_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump({"query": query, "videos": videos[:12]}, f)
        os.rename(tmp, CACHE_PATH)
    except Exception:
        pass


def load_last_results():
    try:
        with open(CACHE_PATH, "r") as f:
            d = json.load(f)
        if isinstance(d, dict):
            return d.get("query", ""), d.get("videos", [])
    except Exception:
        pass
    return "", []


def load_history():
    try:
        with open(HISTORY_PATH, "r") as f:
            d = json.load(f)
        if isinstance(d, list):
            return d[:12]
    except Exception:
        pass
    return []


def add_history(video):
    hist = load_history()
    vid = video.get("id", "")
    if not vid:
        return
    hist = [v for v in hist if v.get("id") != vid]
    hist.insert(0, {
        "id": vid,
        "title": video.get("title", vid),
        "channel": video.get("channel", "YouTube"),
        "duration": video.get("duration", ""),
        "views": video.get("views", ""),
        "thumb": video.get("thumb", "https://i.ytimg.com/vi/%s/mqdefault.jpg" % vid),
    })
    hist = hist[:12]
    try:
        tmp = HISTORY_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump(hist, f)
        os.rename(tmp, HISTORY_PATH)
    except Exception:
        pass


class ThumbCache:
    """Reuses /usr/bin/n770-imgfetch --batch to load 128x72 RGB565 YouTube thumbnails."""

    def __init__(self):
        _ensure_dirs()
        self.pending = {}
        self._batch_seq = 0

    def path_for(self, video_id):
        return "%s/%s.565" % (IMG_DIR, video_id)

    def has_thumb(self, video_id):
        try:
            st = os.stat(self.path_for(video_id))
            return st[6] > 8
        except OSError:
            return False

    def fetch_batch(self, videos):
        jobs = []
        for v in videos:
            vid = v.get("id", "")
            url = v.get("thumb", "")
            if not vid or not url or self.has_thumb(vid):
                continue
            out = self.path_for(vid)
            jobs.append("%s\t%s\t128\t72\tcover" % (url, out))
            self.pending[vid] = out
        if not jobs:
            return
        self._batch_seq += 1
        tsv = "%s/batch_%d.tsv" % (TMP_DIR, self._batch_seq)
        try:
            with open(tsv, "w") as f:
                f.write("\n".join(jobs) + "\n")
            os.system("(/usr/bin/n770-imgfetch --batch %s; rm -f %s) >/dev/null 2>&1 &" % (_sh_quote(tsv), _sh_quote(tsv)))
        except Exception:
            pass
