"""
n770OS Mastodon REST API client + Async curl runner + RGB565 Image Cache.
Designed for Nokia 770 (252 MHz ARM926EJ-S, 64 MB RAM, MicroPython + LVGL 9):
- Zero UI blocking: every HTTPS call runs via /usr/bin/curl in the background.
- Zero shell-injection bugs: headers & POST JSON are passed via temp files.
- Compact post dicts keep MicroPython heap lean; raw JSON is discarded right away.
- Batch image fetcher (/usr/bin/n770-imgfetch --batch) reuses a single TLS
  connection and outputs native LVGL RGB565 files.
"""

import binascii
import gc
import hashlib
import json
import os
import re
import socket
import struct
import time

CONFIG_PATH = "/root/.n770_mastodon.json"
CACHE_PATH = "/root/.n770_mastodon_cache.json"
IMG_DIR = "/tmp/masto_img"
TMP_DIR = "/tmp/masto_api"
CA_BUNDLE = "/etc/ssl/certs/ca-certificates.crt"
USER_AGENT = "n770OS-Mastodon/1.0"
DEFAULT_INSTANCE = "fosstodon.org"

_req_seq = 0


def _ensure_dirs():
    for d in (IMG_DIR, TMP_DIR):
        try:
            os.mkdir(d)
        except OSError:
            pass


def _safe_remove(path):
    try:
        os.remove(path)
    except OSError:
        pass


def _url_encode(s):
    out = []
    for b in s.encode("utf-8"):
        if (48 <= b <= 57) or (65 <= b <= 90) or (97 <= b <= 122) or b in (45, 46, 95, 126):
            out.append(chr(b))
        else:
            out.append("%%%02X" % b)
    return "".join(out)


def clean_instance(host):
    h = (host or "").strip().lower()
    if h.startswith("https://"):
        h = h[8:]
    elif h.startswith("http://"):
        h = h[7:]
    if "/" in h:
        h = h.split("/", 1)[0]
    return h or DEFAULT_INSTANCE


def load_config():
    cfg = {
        "instance": DEFAULT_INSTANCE,
        "client_id": "",
        "client_secret": "",
        "redirect_uri": "",
        "access_token": "",
        "account_id": "",
        "acct": "",
        "display_name": "",
        "images_enabled": True,
        "font_idx": 1,
    }
    try:
        with open(CONFIG_PATH, "r") as f:
            data = json.load(f)
        if isinstance(data, dict):
            for k in cfg:
                if k in data:
                    cfg[k] = data[k]
    except Exception:
        pass
    cfg["instance"] = clean_instance(cfg.get("instance", DEFAULT_INSTANCE))
    return cfg


def save_config(cfg):
    try:
        tmp = CONFIG_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump(cfg, f)
        os.rename(tmp, CONFIG_PATH)
        return True
    except Exception:
        return False


def load_cached_timeline(key):
    try:
        with open(CACHE_PATH, "r") as f:
            data = json.load(f)
        if isinstance(data, dict) and data.get("key") == key:
            return data.get("posts", [])
    except Exception:
        pass
    return []


def save_cached_timeline(key, posts):
    try:
        tmp = CACHE_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump({"key": key, "posts": posts[:15]}, f)
        os.rename(tmp, CACHE_PATH)
    except Exception:
        pass


# -------------------- HTML -> PLAIN TEXT --------------------
_RE_BR = re.compile(r"<br[^>]*>")
_RE_P_END = re.compile(r"</p>")
_RE_TAG = re.compile(r"<[^>]+>")
_RE_A_HREF = re.compile(r'<a [^>]*href="([^"]+)"[^>]*>')

_ENTITIES = {
    "&amp;": "&",
    "&lt;": "<",
    "&gt;": ">",
    "&quot;": '"',
    "&#39;": "'",
    "&apos;": "'",
    "&nbsp;": " ",
    "&mdash;": "--",
    "&ndash;": "-",
    "&hellip;": "...",
    "&lsquo;": "'",
    "&rsquo;": "'",
    "&ldquo;": '"',
    "&rdquo;": '"',
}


def _decode_entities(s):
    if "&" not in s:
        return s
    for k, v in _ENTITIES.items():
        if k in s:
            s = s.replace(k, v)
    # Numeric entities &#123; or &#x1f600;
    out = []
    i = 0
    n = len(s)
    while i < n:
        j = s.find("&#", i)
        if j < 0:
            out.append(s[i:])
            break
        out.append(s[i:j])
        semi = s.find(";", j + 2)
        if semi < 0 or semi - j > 10:
            out.append("&#")
            i = j + 2
            continue
        code_str = s[j + 2:semi]
        try:
            cp = int(code_str[1:], 16) if code_str.startswith(("x", "X")) else int(code_str)
            if 32 <= cp <= 0x10FFFF:
                out.append(chr(cp))
        except Exception:
            pass
        i = semi + 1
    return "".join(out)


def html_to_text(html):
    if not html:
        return ""
    s = _RE_BR.sub("\n", html)
    s = _RE_P_END.sub("\n\n", s)
    s = _RE_TAG.sub("", s)
    s = _decode_entities(s)
    while "\n\n\n" in s:
        s = s.replace("\n\n\n", "\n\n")
    return s.strip()


def extract_first_external_url(html, fallback_url=""):
    if not html:
        return fallback_url
    pos = 0
    while True:
        m = _RE_A_HREF.search(html[pos:])
        if not m:
            break
        tag = m.group(0)
        href = _decode_entities(m.group(1))
        pos += len(tag) + html[pos:].find(tag)
        if 'class="mention' in tag or 'rel="tag"' in tag or "/tags/" in href:
            continue
        if href.startswith("http://") or href.startswith("https://"):
            return href
    return fallback_url


def format_created_at(iso_str):
    """Turn '2026-12-19T17:24:11.000Z' into compact relative time or HH:MM."""
    if not iso_str or len(iso_str) < 16:
        return ""
    try:
        yr = int(iso_str[0:4])
        mo = int(iso_str[5:7])
        dy = int(iso_str[8:10])
        hh = int(iso_str[11:13])
        mm = int(iso_str[14:16])
        ss = int(iso_str[17:19]) if len(iso_str) >= 19 else 0
        now_t = time.time()
        lt = time.localtime(now_t)
        if lt[0] >= 2025:
            post_t = time.mktime((yr, mo, dy, hh, mm, ss, 0, 0))
            diff = int(now_t - post_t)
            if diff < -300:
                return "%02d:%02d" % (hh, mm)
            if diff < 60:
                return "now"
            if diff < 3600:
                return "%dm" % (diff // 60)
            if diff < 86400:
                return "%dh" % (diff // 3600)
            if diff < 86400 * 30:
                return "%dd" % (diff // 86400)
            return "%02d/%02d" % (mo, dy)
        return "%02d:%02d" % (hh, mm)
    except Exception:
        return iso_str[11:16] if len(iso_str) >= 16 else ""


_LATIN_MAP = {
    "\u00e0": "a", "\u00e1": "a", "\u00e2": "a", "\u00e3": "a", "\u00e4": "a", "\u00e5": "a",
    "\u00c0": "A", "\u00c1": "A", "\u00c2": "A", "\u00c3": "A", "\u00c4": "A", "\u00c5": "A",
    "\u00e7": "c", "\u00c7": "C",
    "\u00e8": "e", "\u00e9": "e", "\u00ea": "e", "\u00eb": "e",
    "\u00c8": "E", "\u00c9": "E", "\u00ca": "E", "\u00cb": "E",
    "\u00ec": "i", "\u00ed": "i", "\u00ee": "i", "\u00ef": "i",
    "\u00cc": "I", "\u00cd": "I", "\u00ce": "I", "\u00cf": "I",
    "\u00f1": "n", "\u00d1": "N",
    "\u00f2": "o", "\u00f3": "o", "\u00f4": "o", "\u00f5": "o", "\u00f6": "o", "\u00f8": "o",
    "\u00d2": "O", "\u00d3": "O", "\u00d4": "O", "\u00d5": "O", "\u00d6": "O", "\u00d8": "O",
    "\u00f9": "u", "\u00fa": "u", "\u00fb": "u", "\u00fc": "u",
    "\u00d9": "U", "\u00da": "U", "\u00db": "U", "\u00dc": "U",
    "\u00fd": "y", "\u00ff": "y", "\u00df": "ss",
    "\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"',
    "\u2013": "-", "\u2014": "--", "\u2026": "...", "\u00a0": " ", "\u2022": "*",
}


def _sanitize_text(s):
    """Transliterate accented Latin/smart quotes so ASCII+NF fonts never show missing-glyph boxes."""
    if not s:
        return ""
    s = s.replace("\r", "")
    out = []
    for ch in s:
        o = ord(ch)
        if o < 128:
            out.append(ch)
        elif ch in _LATIN_MAP:
            out.append(_LATIN_MAP[ch])
    return "".join(out)


def normalize_status(raw, notif_label=""):
    """Extract compact UI dict from a Mastodon Status JSON object."""
    if not isinstance(raw, dict):
        return None
    reblogged_by = ""
    st = raw
    rb = raw.get("reblog")
    if isinstance(rb, dict) and rb.get("id"):
        racc = raw.get("account") or {}
        reblogged_by = racc.get("display_name") or racc.get("acct") or ""
        st = rb

    acc = st.get("account") or {}
    acct = acc.get("acct") or acc.get("username") or "unknown"
    dname = (acc.get("display_name") or "").strip() or acct.split("@")[0]
    # Strip :shortcode: custom emoji from display names for crisp rendering
    if ":" in dname:
        dname = re.sub(r":[A-Za-z0-9_+-]+:", "", dname).strip() or acct.split("@")[0]

    html = st.get("content") or ""
    text = _sanitize_text(html_to_text(html))
    url = st.get("url") or ""
    ext_url = extract_first_external_url(html, url)

    media = []
    for m in (st.get("media_attachments") or [])[:4]:
        if not isinstance(m, dict):
            continue
        mtype = m.get("type") or ""
        prev = m.get("preview_url") or m.get("url") or ""
        full = m.get("url") or prev
        if prev and mtype in ("image", "gifv", "video", "unknown"):
            media.append({
                "id": str(m.get("id") or ""),
                "type": mtype,
                "preview": prev,
                "full": full,
                "desc": (m.get("description") or "")[:120],
            })

    return {
        "id": str(st.get("id") or ""),
        "url": url,
        "ext_url": ext_url,
        "time": format_created_at(st.get("created_at") or ""),
        "vis": st.get("visibility") or "public",
        "name": _sanitize_text(dname)[:36],
        "acct": "@" + acct if not acct.startswith("@") else acct,
        "avatar": acc.get("avatar_static") or acc.get("avatar") or "",
        "cw": _sanitize_text((st.get("spoiler_text") or "").strip()),
        "text": text[:1600],
        "reblogged_by": reblogged_by[:28],
        "notif": notif_label,
        "replies": int(st.get("replies_count") or 0),
        "reblogs": int(st.get("reblogs_count") or 0),
        "favs": int(st.get("favourites_count") or 0),
        "reblogged": bool(st.get("reblogged")),
        "favourited": bool(st.get("favourited")),
        "media": media,
    }


def normalize_notifications(raw_list):
    out = []
    if not isinstance(raw_list, list):
        return out
    labels = {
        "mention": "Mentioned you",
        "favourite": "Favorited your post",
        "reblog": "Boosted your post",
        "follow": "Followed you",
        "poll": "Poll ended",
        "status": "New post",
    }
    for n in raw_list:
        if not isinstance(n, dict):
            continue
        ntype = n.get("type") or ""
        acc = n.get("account") or {}
        who = (acc.get("display_name") or acc.get("acct") or "Someone").strip()
        lbl = "%s · %s" % (who[:22], labels.get(ntype, ntype))
        st = n.get("status")
        if isinstance(st, dict) and st.get("id"):
            item = normalize_status(st, notif_label=lbl)
            if item:
                out.append(item)
        else:
            out.append({
                "id": "notif_" + str(n.get("id") or ""),
                "url": acc.get("url") or "",
                "ext_url": acc.get("url") or "",
                "time": format_created_at(n.get("created_at") or ""),
                "vis": "public",
                "name": who[:36],
                "acct": "@" + (acc.get("acct") or ""),
                "avatar": acc.get("avatar_static") or acc.get("avatar") or "",
                "cw": "",
                "text": labels.get(ntype, ntype),
                "reblogged_by": "",
                "notif": lbl,
                "replies": 0,
                "reblogs": 0,
                "favs": 0,
                "reblogged": False,
                "favourited": False,
                "media": [],
            })
    return out


# -------------------- NON-BLOCKING CURL API JOB --------------------
class CurlJob:
    """Runs a single HTTPS REST request in the background via /usr/bin/curl."""

    def __init__(self, tag, url, method="GET", token="", json_body=None, form_body=None, timeout=25):
        global _req_seq
        _ensure_dirs()
        _req_seq += 1
        self.id = _req_seq
        self.tag = tag
        self.url = url
        self.started_ms = time.ticks_ms()
        self.timeout_ms = (timeout + 5) * 1000
        self.done = False
        self.ok = False
        self.http_code = 0
        self.error = ""
        self.data = None

        base = "%s/r%d_%d" % (TMP_DIR, self.id, self.started_ms & 0xFFFFF)
        self._body = base + ".body"
        self._meta = base + ".meta"
        self._done = base + ".done"
        self._cfg = base + ".cfg"
        self._post = base + ".post"
        self.cleanup()

        # Build curl config file so URLs, tokens, and payloads never touch shell quoting
        lines = [
            'url = "%s"' % url.replace("\\", "\\\\").replace('"', '\\"'),
            'request = "%s"' % method,
            'output = "%s"' % self._body,
            'cacert = "%s"' % CA_BUNDLE,
            'user-agent = "%s"' % USER_AGENT,
            "silent",
            "show-error",
            "location",
            "connect-timeout = 12",
            "max-time = %d" % timeout,
            'write-out = "%{http_code}"',
            'header = "Accept: application/json"',
        ]
        if token:
            lines.append('header = "Authorization: Bearer %s"' % token.replace('"', ""))
        if json_body is not None:
            with open(self._post, "w") as pf:
                json.dump(json_body, pf)
            lines.append('header = "Content-Type: application/json"')
            lines.append('data-binary = "@%s"' % self._post)
        elif form_body is not None:
            pairs = ["%s=%s" % (_url_encode(str(k)), _url_encode(str(v))) for k, v in form_body.items()]
            with open(self._post, "w") as pf:
                pf.write("&".join(pairs))
            lines.append('header = "Content-Type: application/x-www-form-urlencoded"')
            lines.append('data-binary = "@%s"' % self._post)

        with open(self._cfg, "w") as cf:
            cf.write("\n".join(lines) + "\n")

        # Sync clock opportunistically if year < 2025 so TLS succeeds
        sync_cmd = ""
        try:
            if time.localtime()[0] < 2025:
                sync_cmd = "/usr/bin/n770-timesync >/dev/null 2>&1; "
        except Exception:
            pass

        cmd = (
            "( %s"
            "HTTP=$(/usr/bin/curl -K %s 2>%s.err); RC=$?; "
            "printf '%%s\\n%%s\\n' \"$HTTP\" \"$RC\" >%s.tmp && mv %s.tmp %s"
            " ) >/dev/null 2>&1 &"
        ) % (sync_cmd, self._cfg, self._meta, self._meta, self._meta, self._done)
        os.system(cmd)

    def poll(self):
        if self.done:
            return True
        try:
            os.stat(self._done)
        except OSError:
            if time.ticks_diff(time.ticks_ms(), self.started_ms) > self.timeout_ms:
                self.done = True
                self.ok = False
                self.error = "Request timed out"
                self.cleanup()
                return True
            return False

        self.done = True
        curl_rc = -1
        try:
            with open(self._done, "r") as f:
                lines = f.read().splitlines()
            if len(lines) >= 1 and lines[0].isdigit():
                self.http_code = int(lines[0])
            if len(lines) >= 2 and lines[1].isdigit():
                curl_rc = int(lines[1])
        except Exception:
            pass

        err_txt = ""
        try:
            with open(self._meta + ".err", "r") as f:
                err_txt = f.read().strip()
        except OSError:
            pass

        raw_txt = ""
        try:
            with open(self._body, "r") as f:
                raw_txt = f.read()
        except OSError:
            pass

        self.cleanup()

        if curl_rc != 0:
            self.ok = False
            self.error = (err_txt or ("Network error (curl %d)" % curl_rc))[:90]
            return True

        parsed = None
        if raw_txt:
            try:
                parsed = json.loads(raw_txt)
            except Exception as e:
                self.ok = False
                self.error = "Invalid JSON: %s" % str(e)[:60]
                return True
        raw_txt = None
        gc.collect()

        if 200 <= self.http_code < 300:
            self.ok = True
            self.data = parsed
        else:
            self.ok = False
            if isinstance(parsed, dict) and parsed.get("error"):
                self.error = "HTTP %d: %s" % (self.http_code, str(parsed["error"])[:70])
            else:
                self.error = "HTTP %d" % self.http_code
        return True

    def cleanup(self):
        for p in (self._body, self._meta, self._meta + ".err", self._meta + ".tmp",
                  self._done, self._cfg, self._post):
            _safe_remove(p)


# -------------------- HIGH-LEVEL API HELPERS --------------------
def start_timeline(instance, feed, token="", max_id="", limit=12):
    inst = clean_instance(instance)
    q = "limit=%d" % limit
    if max_id:
        q += "&max_id=" + _url_encode(max_id)

    if feed == "home":
        url = "https://%s/api/v1/timelines/home?%s" % (inst, q)
    elif feed == "local":
        url = "https://%s/api/v1/timelines/public?local=true&%s" % (inst, q)
    elif feed == "public":
        url = "https://%s/api/v1/timelines/public?%s" % (inst, q)
    elif feed == "trends":
        url = "https://%s/api/v1/trends/statuses?limit=%d" % (inst, limit)
    elif feed == "notifs":
        url = "https://%s/api/v1/notifications?%s" % (inst, q)
    else:
        url = "https://%s/api/v1/timelines/public?local=true&%s" % (inst, q)
    return CurlJob("timeline:" + feed, url, "GET", token=token)


def start_context(instance, status_id, token=""):
    url = "https://%s/api/v1/statuses/%s/context" % (clean_instance(instance), status_id)
    return CurlJob("context:" + status_id, url, "GET", token=token)


def start_action(instance, status_id, action, token):
    # action: favourite | unfavourite | reblog | unreblog
    url = "https://%s/api/v1/statuses/%s/%s" % (clean_instance(instance), status_id, action)
    return CurlJob("action:%s:%s" % (action, status_id), url, "POST", token=token)


def start_post_status(instance, text, token, reply_to_id="", visibility="public", spoiler=""):
    url = "https://%s/api/v1/statuses" % clean_instance(instance)
    body = {"status": text, "visibility": visibility}
    if reply_to_id:
        body["in_reply_to_id"] = reply_to_id
    if spoiler:
        body["spoiler_text"] = spoiler
    return CurlJob("post", url, "POST", token=token, json_body=body)


def start_register_app(instance, cb_uri=""):
    url = "https://%s/api/v1/apps" % clean_instance(instance)
    redirs = "urn:ietf:wg:oauth:2.0:oob"
    if cb_uri:
        redirs = cb_uri + "\n" + redirs
    form = {
        "client_name": "n770OS Mastodon",
        "redirect_uris": redirs,
        "scopes": "read write follow",
        "website": "https://github.com",
    }
    return CurlJob("register", url, "POST", form_body=form)


def build_oauth_url(instance, client_id, redirect_uri="urn:ietf:wg:oauth:2.0:oob"):
    return (
        "https://%s/oauth/authorize?client_id=%s"
        "&scope=read+write+follow"
        "&redirect_uri=%s"
        "&response_type=code"
    ) % (clean_instance(instance), _url_encode(client_id), _url_encode(redirect_uri))


def start_exchange_code(instance, client_id, client_secret, code, redirect_uri="urn:ietf:wg:oauth:2.0:oob"):
    url = "https://%s/oauth/token" % clean_instance(instance)
    form = {
        "client_id": client_id,
        "client_secret": client_secret,
        "redirect_uri": redirect_uri,
        "grant_type": "authorization_code",
        "code": code.strip(),
        "scope": "read write follow",
    }
    return CurlJob("oauth_token", url, "POST", form_body=form)


def _url_decode(s):
    s = s.replace("+", " ")
    out = bytearray()
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "%" and i + 2 < n:
            try:
                out.append(int(s[i + 1:i + 3], 16))
                i += 3
                continue
            except ValueError:
                pass
        out.extend(s[i].encode("utf-8"))
        i += 1
    try:
        return out.decode("utf-8")
    except Exception:
        return ""


def _parse_qs(qs):
    res = {}
    for pair in qs.split("&"):
        if "=" in pair:
            k, v = pair.split("=", 1)
            res[_url_decode(k)] = _url_decode(v)
    return res


class OAuthCallbackServer:
    """Tiny non-blocking HTTP server (port 8770) for zero-typing Mastodon OAuth2 login.
    - GET /cb?code=...    : Automatic Mastodon OAuth2 redirect callback (phone on Wi-Fi or Mac browser!)
    - GET /               : Sleek 1-Click Authorize + Paste Code page
    - GET /paste?code=... : Receive pasted OAuth code or access token
    """

    def __init__(self, port=8770):
        self.port = port
        self.sock = None
        self.instance = DEFAULT_INSTANCE
        self.cb_auth_url = ""
        self.last_error = ""

    def start(self):
        if self.sock is not None:
            return True
        try:
            s = socket.socket()
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            addr = socket.getaddrinfo("0.0.0.0", self.port)[0][-1]
            s.bind(addr)
            s.listen(5)
            s.setblocking(False)
            self.sock = s
            self.last_error = ""
            return True
        except Exception as e:
            self.sock = None
            self.last_error = str(e)
            return False

    def stop(self):
        if self.sock is not None:
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None

    def set_auth_target(self, instance, cb_auth_url):
        self.instance = instance
        self.cb_auth_url = cb_auth_url

    def _send_all(self, conn, data):
        mv = memoryview(data)
        total = len(data)
        sent = 0
        while sent < total:
            n = conn.send(mv[sent:])
            if not n:
                break
            sent += n

    def _send_html(self, conn, title, body_html):
        html = (
            "<!doctype html><html><head><meta charset=utf-8>"
            "<meta name=viewport content='width=device-width,initial-scale=1'>"
            "<title>%s</title>"
            "<style>body{margin:0;padding:24px;background:#0d1117;color:#f0f6fc;"
            "font-family:-apple-system,system-ui,sans-serif;max-width:480px;margin:0 auto}"
            ".card{background:#161b22;border:1px solid #30363d;border-radius:12px;padding:20px;margin-top:16px}"
            "a.btn,button{display:block;width:100%%;box-sizing:border-box;text-align:center;"
            "padding:14px;border-radius:8px;border:0;font-size:16px;font-weight:600;"
            "text-decoration:none;cursor:pointer;margin-top:12px}"
            ".masto{background:#6364ff;color:#fff}.green{background:#16a34a;color:#fff}"
            "input{width:100%%;box-sizing:border-box;padding:12px;border-radius:8px;"
            "border:1px solid #30363d;background:#090d12;color:#f0f6fc;font-size:15px;margin-top:8px}"
            "p{color:#8fa3b8;line-height:1.5}</style></head><body>"
            "<h1>n770OS Mastodon</h1>%s</body></html>"
        ) % (title, body_html)
        raw = html.encode("utf-8")
        hdr = (
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n\r\n"
        ) % len(raw)
        try:
            self._send_all(conn, hdr.encode("ascii"))
            self._send_all(conn, raw)
        except Exception:
            pass

    def poll(self):
        """Return None, ('cb', code), or ('paste', code). Handles up to 4 queued connections."""
        if self.sock is None:
            return None
        result = None
        for _ in range(4):
            try:
                conn, _addr = self.sock.accept()
            except OSError:
                break

            try:
                conn.settimeout(0.15)
                req = conn.recv(2048)
                if not req:
                    continue
                line = req.split(b"\r\n", 1)[0].decode("ascii", "ignore")
                parts = line.split(" ")
                path = parts[1] if len(parts) >= 2 else "/"

                if path == "/favicon.ico":
                    self._send_all(conn, b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                elif path.startswith("/cb?"):
                    qs = _parse_qs(path.split("?", 1)[1])
                    code = qs.get("code", "").strip()
                    if code:
                        self._send_html(
                            conn, "Authorized!",
                            "<div class=card><h2>Authorized!</h2>"
                            "<p>Code sent automatically to your Nokia 770. "
                            "Signing in now — you can close this tab.</p></div>"
                        )
                        result = ("cb", code)
                    else:
                        err = qs.get("error_description") or qs.get("error") or "Authorization cancelled"
                        self._send_html(conn, "Error", "<div class=card><h2>Error</h2><p>%s</p></div>" % err)
                elif path.startswith("/paste?"):
                    qs = _parse_qs(path.split("?", 1)[1])
                    code = qs.get("code", "").strip()
                    if code:
                        self._send_html(
                            conn, "Code Sent!",
                            "<div class=card><h2>Code Sent to Nokia 770!</h2>"
                            "<p>Check your tablet screen — signing in now.</p></div>"
                        )
                        result = ("paste", code)
                    else:
                        self._send_html(conn, "Empty", "<div class=card><p>No code provided.</p></div>")
                else:
                    if self.cb_auth_url:
                        btn = (
                            "<div class=card><h2>1-Click Automatic Sign-In</h2>"
                            "<p>Server: <b>%s</b></p>"
                            "<a class='btn masto' href='%s'>Authorize on %s</a></div>"
                        ) % (self.instance, self.cb_auth_url, self.instance)
                    else:
                        btn = "<div class=card><p>Waiting for Nokia 770 to finish registering app... Refresh in 3s.</p></div>"
                    paste_form = (
                        "<div class=card><h2>Or Paste Code / Token</h2>"
                        "<p>Already copied an OAuth code or Access Token? Paste it here:</p>"
                        "<form action=/paste method=get>"
                        "<input name=code placeholder='Paste OAuth code or token...' autofocus />"
                        "<button class=green type=submit>Send to Nokia 770</button>"
                        "</form></div>"
                    )
                    self._send_html(conn, "n770OS Mastodon Sign-In", btn + paste_form)
            except Exception:
                pass
            finally:
                try:
                    conn.close()
                except Exception:
                    pass
            if result is not None:
                break
        return result


def start_verify_credentials(instance, token):
    url = "https://%s/api/v1/accounts/verify_credentials" % clean_instance(instance)
    return CurlJob("verify", url, "GET", token=token)


def start_followed_tags(instance, token):
    url = "https://%s/api/v1/followed_tags?limit=30" % clean_instance(instance)
    return CurlJob("followed_tags", url, "GET", token=token)


def start_tag_timeline(instance, tag, token="", max_id="", limit=10):
    q = "limit=%d" % limit
    if max_id:
        q += "&max_id=" + _url_encode(max_id)
    url = "https://%s/api/v1/timelines/tag/%s?%s" % (clean_instance(instance), _url_encode(tag), q)
    return CurlJob("tag_timeline:" + tag, url, "GET", token=token)


def start_account_statuses(instance, account_id, token, only_media=False, max_id="", limit=10):
    q = "limit=%d" % limit
    if only_media:
        q += "&only_media=true"
    if max_id:
        q += "&max_id=" + _url_encode(max_id)
    url = "https://%s/api/v1/accounts/%s/statuses?%s" % (clean_instance(instance), account_id, q)
    return CurlJob("profile_statuses", url, "GET", token=token)


def start_bookmarks(instance, token, max_id="", limit=10):
    q = "limit=%d" % limit
    if max_id:
        q += "&max_id=" + _url_encode(max_id)
    url = "https://%s/api/v1/bookmarks?%s" % (clean_instance(instance), q)
    return CurlJob("bookmarks", url, "GET", token=token)


def normalize_profile(raw):
    if not isinstance(raw, dict):
        return None
    acct = raw.get("acct") or raw.get("username") or ""
    dname = _sanitize_text((raw.get("display_name") or "").strip()) or acct
    bio = _sanitize_text(html_to_text(raw.get("note") or "")).replace("\n", " ")
    while "  " in bio:
        bio = bio.replace("  ", " ")
    return {
        "id": str(raw.get("id") or ""),
        "name": dname[:36],
        "acct": "@" + acct if acct and not acct.startswith("@") else acct,
        "avatar": raw.get("avatar_static") or raw.get("avatar") or "",
        "bio": bio[:140],
        "posts": int(raw.get("statuses_count") or 0),
        "following": int(raw.get("following_count") or 0),
        "followers": int(raw.get("followers_count") or 0),
    }


# -------------------- BATCH RGB565 IMAGE CACHE --------------------
class ImageCache:
    """Async batch RGB565 thumbnail & avatar fetcher backed by /usr/bin/n770-imgfetch."""

    def __init__(self):
        _ensure_dirs()
        self._pending = []  # list of (url, path, w, h, mode)
        self._queued_paths = set()
        self._running_done = ""
        self._batch_seq = 0
        self._last_start = 0

    def cache_path(self, url, w, h, mode="fit"):
        if not url:
            return ""
        digest = binascii.hexlify(hashlib.sha256(url.encode("utf-8")).digest()).decode("ascii")[:16]
        return "%s/%s_%dx%d_%s.565" % (IMG_DIR, digest, w, h, mode)

    def is_ready(self, path):
        if not path:
            return False
        try:
            return os.stat(path)[6] > 8
        except OSError:
            return False

    def has_error(self, path):
        if not path:
            return False
        try:
            os.stat(path + ".err")
            return True
        except OSError:
            return False

    def request(self, url, w, h, mode="fit", priority=False):
        if not url:
            return ""
        path = self.cache_path(url, w, h, mode)
        if self.is_ready(path) or self.has_error(path):
            return path
        if path not in self._queued_paths:
            self._queued_paths.add(path)
            item = (url, path, w, h, mode)
            if priority:
                self._pending.insert(0, item)
            else:
                self._pending.append(item)
        return path

    def clear_pending(self):
        self._pending = []
        self._queued_paths = set()

    def prune_disk_cache(self, max_files=64):
        try:
            files = []
            for fn in os.listdir(IMG_DIR):
                if fn.endswith(".565"):
                    p = IMG_DIR + "/" + fn
                    try:
                        st = os.stat(p)
                        files.append((st[8], p))
                    except OSError:
                        pass
            if len(files) > max_files:
                files.sort()
                for _mt, p in files[:len(files) - max_files]:
                    _safe_remove(p)
        except OSError:
            pass

    def tick(self):
        """Launch next background n770-imgfetch batch if idle and items are pending."""
        if self._running_done:
            try:
                os.stat(self._running_done)
                _safe_remove(self._running_done)
                self._running_done = ""
            except OSError:
                if time.ticks_diff(time.ticks_ms(), self._last_start) > 45000:
                    self._running_done = ""
                else:
                    return False

        if not self._pending:
            return False

        self.prune_disk_cache(64)
        batch = self._pending[:4]
        self._pending = self._pending[4:]
        for _u, p, _w, _h, _m in batch:
            self._queued_paths.discard(p)

        self._batch_seq += 1
        jfile = "%s/img_%d.tsv" % (TMP_DIR, self._batch_seq)
        dfile = "%s/img_%d.done" % (TMP_DIR, self._batch_seq)
        try:
            with open(jfile, "w") as f:
                for url, path, w, h, mode in batch:
                    f.write("%s\t%s\t%d\t%d\t%s\n" % (url, path, w, h, mode))
        except OSError:
            return False

        self._running_done = dfile
        self._last_start = time.ticks_ms()
        os.system(
            "( nice -n 15 /usr/bin/n770-imgfetch --batch %s; rm -f %s; touch %s ) >/dev/null 2>&1 &"
            % (jfile, jfile, dfile)
        )
        return True


def load_rgb565_dsc(lv_mod, path):
    """Load an N565 file into (w, h, raw_bytes, lv.image_dsc_t) or None.
    Caller MUST keep a reference to both raw_bytes and dsc while lv.image displays it!
    """
    try:
        with open(path, "rb") as f:
            hdr = f.read(8)
            if len(hdr) != 8 or hdr[:4] != b"N565":
                return None
            w, h = struct.unpack("<HH", hdr[4:8])
            px = f.read()
        expected = w * h * 2
        if w <= 0 or h <= 0 or len(px) != expected:
            return None
        dsc = lv_mod.image_dsc_t({
            "header": {
                "magic": lv_mod.IMAGE_HEADER_MAGIC,
                "cf": lv_mod.COLOR_FORMAT.RGB565,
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
