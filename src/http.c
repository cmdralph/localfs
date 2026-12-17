/*
 * http.c - request parsing, static file serving and built-in endpoints.
 *
 * Implemented: persistent connections + pipelining, GET/HEAD/OPTIONS,
 * strong ETags with If-None-Match / If-Modified-Since (304), single
 * byte ranges with If-Range (206/416), directory redirects, SPA fallback,
 * custom 404.html, Basic auth, CORS, custom headers, styled directory
 * listings, and Server-Sent-Events live reload with HTML injection.
 *
 * Security: strict percent-decoding (no NUL / control bytes), ".."
 * segments rejected before touching the file system, realpath()
 * containment against the serving root (blocks symlink escapes),
 * O_NONBLOCK opens + fstat() type checks (no FIFO/device hangs), bounded
 * header sizes and read timeouts.
 */
#include "platform.h"
#include "http.h"
#include "config.h"
#include "log.h"
#include "server.h"
#include "watch.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#  include <sys/sendfile.h>
#elif defined(__APPLE__)
#  include <sys/uio.h>
#endif

#define MAX_HEAD_BYTES     (16 * 1024)
#define MAX_TARGET_LEN     8192
#define MAX_HEADERS        100
#define HEAD_TIMEOUT_MS    10000
#define IDLE_TIMEOUT_MS    5000
#define MAX_REQS_PER_CONN  1000
#define MAX_DISCARD_BODY   (1 << 20)
#define INJECT_MAX_SIZE    (16 << 20)
#define COPY_CHUNK         (256 * 1024)
#define SENDFILE_CHUNK     (1 << 20)
#define SSE_PING_MS        15000

typedef struct {
    char *name;
    char *value;
} Hdr;

typedef struct {
    char        method[16];
    char       *target;
    int         minor;
    Hdr         headers[MAX_HEADERS];
    int         nheaders;
    bool        head;
    char        path[PATH_MAX];  /* decoded + normalised */
    bool        trailing_slash;
    const char *query;           /* "" or "?..." */
} Request;

typedef struct {
    int         fd;
    int         site;
    const char *client;
    Config     *cfg;
    char       *buf;
    size_t      len;
    bool        keep_alive;
    bool        broken;
    bool        no_log;
    bool        linger;    /* unread request bytes may still be in flight */
    int         status;
    int64_t     body_bytes;
    int         served;
} Conn;

/* ============================================================ MIME types */

typedef struct {
    const char *ext;
    const char *type;
} Mime;

static const Mime MIME_TYPES[] = {
    { "html", "text/html; charset=utf-8" },       { "htm", "text/html; charset=utf-8" },
    { "css", "text/css; charset=utf-8" },         { "js", "text/javascript; charset=utf-8" },
    { "mjs", "text/javascript; charset=utf-8" },  { "cjs", "text/javascript; charset=utf-8" },
    { "json", "application/json; charset=utf-8" },{ "map", "application/json; charset=utf-8" },
    { "jsonld", "application/ld+json" },          { "webmanifest", "application/manifest+json" },
    { "xml", "application/xml; charset=utf-8" },  { "txt", "text/plain; charset=utf-8" },
    { "md", "text/markdown; charset=utf-8" },     { "csv", "text/csv; charset=utf-8" },
    { "tsv", "text/tab-separated-values; charset=utf-8" },
    { "yaml", "text/yaml; charset=utf-8" },       { "yml", "text/yaml; charset=utf-8" },
    { "toml", "text/plain; charset=utf-8" },      { "ics", "text/calendar; charset=utf-8" },
    { "vtt", "text/vtt; charset=utf-8" },         { "srt", "text/plain; charset=utf-8" },
    { "svg", "image/svg+xml" },                   { "png", "image/png" },
    { "apng", "image/apng" },                     { "jpg", "image/jpeg" },
    { "jpeg", "image/jpeg" },                     { "gif", "image/gif" },
    { "webp", "image/webp" },                     { "avif", "image/avif" },
    { "jxl", "image/jxl" },                       { "heic", "image/heic" },
    { "ico", "image/x-icon" },                    { "bmp", "image/bmp" },
    { "tif", "image/tiff" },                      { "tiff", "image/tiff" },
    { "wasm", "application/wasm" },               { "pdf", "application/pdf" },
    { "zip", "application/zip" },                 { "gz", "application/gzip" },
    { "tgz", "application/gzip" },                { "tar", "application/x-tar" },
    { "7z", "application/x-7z-compressed" },      { "br", "application/octet-stream" },
    { "woff", "font/woff" },                      { "woff2", "font/woff2" },
    { "ttf", "font/ttf" },                        { "otf", "font/otf" },
    { "eot", "application/vnd.ms-fontobject" },   { "mp4", "video/mp4" },
    { "m4v", "video/mp4" },                       { "webm", "video/webm" },
    { "ogv", "video/ogg" },                       { "mov", "video/quicktime" },
    { "mkv", "video/x-matroska" },                { "ts", "video/mp2t" },
    { "m3u8", "application/vnd.apple.mpegurl" },  { "mpd", "application/dash+xml" },
    { "mp3", "audio/mpeg" },                      { "m4a", "audio/mp4" },
    { "aac", "audio/aac" },                       { "ogg", "audio/ogg" },
    { "oga", "audio/ogg" },                       { "opus", "audio/opus" },
    { "wav", "audio/wav" },                       { "flac", "audio/flac" },
    { "weba", "audio/webm" },                     { "mid", "audio/midi" },
    { "glb", "model/gltf-binary" },               { "gltf", "model/gltf+json" },
    { "rss", "application/rss+xml" },             { "atom", "application/atom+xml" },
};

const char *http_mime_type(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) return "application/octet-stream";
    for (size_t i = 0; i < LF_ARRAY_LEN(MIME_TYPES); i++) {
        if (strcasecmp(dot + 1, MIME_TYPES[i].ext) == 0) return MIME_TYPES[i].type;
    }
    return "application/octet-stream";
}

const char *http_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 416: return "Range Not Satisfiable";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default: return "Unknown";
    }
}

/* ============================================================ live reload */

static const char LIVE_RELOAD_SNIPPET[] =
    "<script data-localfs-live-reload>(()=>{if(window.__localfsLR)return;window.__localfsLR=1;"
    "let boot=null;const es=new EventSource('" LOCALFS_EVENTS_PATH "');"
    "es.addEventListener('hello',e=>{if(boot&&boot!==e.data)location.reload();boot=e.data;});"
    "es.addEventListener('reload',e=>{const p=e.data||'';"
    "if(/\\.css$/i.test(p)){const ls=[...document.querySelectorAll('link[rel~=\"stylesheet\"]')];"
    "if(ls.length){ls.forEach(l=>{const u=new URL(l.href,location.href);"
    "u.searchParams.set('_lr',Date.now().toString(36));l.href=u.href;});"
    "console.info('[localfs] stylesheet updated:',p);return;}}"
    "location.reload();});})();</script>\n";

/* ============================================================ I/O */

static bool conn_send(Conn *c, const void *data, size_t n) {
    if (c->broken) return false;
    const char *p = data;
    while (n > 0) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            c->broken = true;
            return false;
        }
        if (w == 0) {
            c->broken = true;
            return false;
        }
        atomic_fetch_add_explicit(&g_stats.bytes_out, (uint_fast64_t)w, memory_order_relaxed);
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static bool send_body(Conn *c, const void *data, size_t n) {
    bool ok = conn_send(c, data, n);
    if (ok) c->body_bytes += (int64_t)n;
    return ok;
}

static bool send_file_pread(Conn *c, int fd, off_t off, off_t len) {
    char *buf = malloc(COPY_CHUNK);
    if (!buf) {
        c->broken = true;
        return false;
    }
    while (len > 0) {
        size_t want = (size_t)LF_MIN((off_t)COPY_CHUNK, len);
        ssize_t r = pread(fd, buf, want, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            c->broken = true; /* truncated underneath us: framing is now wrong */
            break;
        }
        if (!send_body(c, buf, (size_t)r)) break;
        off += r;
        len -= r;
    }
    free(buf);
    return !c->broken;
}

static bool send_file_range(Conn *c, int fd, off_t off, off_t len) {
#if defined(__linux__)
    while (len > 0) {
        size_t want = (size_t)LF_MIN((off_t)SENDFILE_CHUNK, len);
        ssize_t n = sendfile(c->fd, fd, &off, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EINVAL || errno == ENOSYS) return send_file_pread(c, fd, off, len);
            c->broken = true;
            return false;
        }
        if (n == 0) {
            c->broken = true;
            return false;
        }
        atomic_fetch_add_explicit(&g_stats.bytes_out, (uint_fast64_t)n, memory_order_relaxed);
        c->body_bytes += n;
        len -= n;
    }
    return true;
#elif defined(__APPLE__)
    while (len > 0) {
        off_t chunk = LF_MIN((off_t)SENDFILE_CHUNK, len);
        int rc = sendfile(fd, c->fd, off, &chunk, NULL, 0);
        if (chunk > 0) {
            atomic_fetch_add_explicit(&g_stats.bytes_out, (uint_fast64_t)chunk, memory_order_relaxed);
            c->body_bytes += chunk;
            off += chunk;
            len -= chunk;
        }
        if (rc == 0) {
            if (chunk == 0) {
                c->broken = true;
                return false;
            }
            continue;
        }
        if (errno == EINTR || (errno == EAGAIN && chunk > 0)) continue;
        if (errno == ENOTSUP || errno == EOPNOTSUPP || errno == ENOTSOCK) {
            return send_file_pread(c, fd, off, len);
        }
        c->broken = true;
        return false;
    }
    return true;
#else
    return send_file_pread(c, fd, off, len);
#endif
}

/* ============================================================ headers */

static const char *req_header(const Request *r, const char *name) {
    for (int i = 0; i < r->nheaders; i++) {
        if (strcasecmp(r->headers[i].name, name) == 0) return r->headers[i].value;
    }
    return NULL;
}

static bool has_token(const char *list, const char *token) {
    size_t tl = strlen(token);
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *s = p;
        while (*p && *p != ',') p++;
        const char *e = p;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        if ((size_t)(e - s) == tl && strncasecmp(s, token, tl) == 0) return true;
    }
    return false;
}

static void hdr_begin(Conn *c, Buf *h, int status) {
    c->status = status;
    char date[64];
    http_date_format(time(NULL), date, sizeof(date));
    buf_printf(h, "HTTP/1.1 %d %s\r\nDate: %s\r\nServer: %s/%s\r\n", status, http_reason(status), date,
               LOCALFS_NAME, LOCALFS_VERSION);
    if (c->keep_alive) {
        buf_printf(h, "Connection: keep-alive\r\nKeep-Alive: timeout=%d, max=%d\r\n", IDLE_TIMEOUT_MS / 1000,
                   MAX_REQS_PER_CONN - c->served);
    } else {
        buf_puts(h, "Connection: close\r\n");
    }
    buf_puts(h, "X-Content-Type-Options: nosniff\r\n");
    if (c->cfg && c->cfg->cors) {
        buf_puts(h, "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Expose-Headers: Content-Length, Content-Range, Accept-Ranges, ETag\r\n");
    }
    if (c->cfg) {
        for (size_t i = 0; i < c->cfg->nheaders; i++) {
            buf_printf(h, "%s: %s\r\n", c->cfg->headers[i].name, c->cfg->headers[i].value);
        }
    }
}

static const char *cache_control(const Conn *c) {
    return c->cfg && c->cfg->cache ? "public, max-age=3600" : "no-cache";
}

/* Send headers (terminated here) and an optional in-memory body. */
static void send_with_body(Conn *c, Buf *h, const Request *r, const char *body, size_t blen) {
    buf_puts(h, "\r\n");
    if (h->oom) {
        c->broken = true;
        return;
    }
    bool with_body = body && blen && !(r && r->head);
    if (with_body && blen <= 32 * 1024) {
        size_t hl = h->len;
        buf_append(h, body, blen);
        if (h->oom) {
            c->broken = true;
            return;
        }
        if (conn_send(c, h->data, h->len)) c->body_bytes += (int64_t)(h->len - hl);
        return;
    }
    if (!conn_send(c, h->data, h->len)) return;
    if (with_body) send_body(c, body, blen);
}

static void send_error(Conn *c, const Request *r, int status, const char *detail, const char *extra) {
    Buf body, h;
    buf_init(&body);
    buf_init(&h);
    buf_printf(&body,
               "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
               "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
               "<title>%d %s</title><style>"
               ":root{--bg:#f7f7fb;--fg:#1f2330;--mu:#6b7280;--ac:#7c5cff}"
               "@media(prefers-color-scheme:dark){:root{--bg:#11111b;--fg:#cdd6f4;--mu:#9399b2;--ac:#cba6f7}}"
               "body{margin:0;min-height:100vh;display:grid;place-items:center;background:var(--bg);"
               "color:var(--fg);font:15px/1.5 -apple-system,BlinkMacSystemFont,\"Segoe UI\",Roboto,sans-serif}"
               "main{text-align:center;padding:24px}h1{font-size:64px;margin:0;color:var(--ac);"
               "font-weight:700;letter-spacing:-.02em}p{margin:.25rem 0}.d{color:var(--mu)}"
               "footer{margin-top:24px;color:var(--mu);font-size:12px}</style></head><body><main>"
               "<h1>%d</h1><p>%s</p>",
               status, http_reason(status), status, http_reason(status));
    if (detail && *detail) {
        buf_puts(&body, "<p class=\"d\">");
        buf_html_escape(&body, detail);
        buf_puts(&body, "</p>");
    }
    buf_printf(&body, "<footer>%s %s</footer></main></body></html>\n", LOCALFS_NAME, LOCALFS_VERSION);

    hdr_begin(c, &h, status);
    buf_printf(&h, "Content-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n",
               body.len);
    if (extra) buf_puts(&h, extra);
    send_with_body(c, &h, r, body.data, body.len);
    buf_free(&body);
    buf_free(&h);
}

static void send_redirect(Conn *c, const Request *r, const char *location) {
    Buf h;
    buf_init(&h);
    hdr_begin(c, &h, 301);
    buf_printf(&h, "Location: %s\r\nContent-Length: 0\r\nCache-Control: no-cache\r\n", location);
    send_with_body(c, &h, r, NULL, 0);
    buf_free(&h);
}

/* ============================================================ request I/O */

typedef enum { RH_OK, RH_CLOSED, RH_TIMEOUT, RH_TOO_LARGE } ReadHead;

/* Index just past the blank line ending the head, or 0 when incomplete. */
static size_t find_head_end(const char *buf, size_t len, size_t from) {
    for (size_t i = from; i < len; i++) {
        if (buf[i] != '\n') continue;
        if (i + 1 < len && buf[i + 1] == '\n') return i + 2;
        if (i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n') return i + 3;
    }
    return 0;
}

static ReadHead read_head(Conn *c, size_t *head_len) {
    bool idle = c->served > 0;
    int64_t deadline = time_mono_us() + (int64_t)(idle ? IDLE_TIMEOUT_MS : HEAD_TIMEOUT_MS) * 1000;
    size_t scanned = 0;

    for (;;) {
        /* RFC 9112 §2.2: ignore empty lines preceding the request-line. */
        size_t skip = 0;
        while (skip < c->len && (c->buf[skip] == '\r' || c->buf[skip] == '\n')) skip++;
        if (skip) {
            memmove(c->buf, c->buf + skip, c->len - skip);
            c->len -= skip;
            scanned = 0;
        }

        size_t end = find_head_end(c->buf, c->len, scanned);
        if (end) {
            *head_len = end;
            return RH_OK;
        }
        scanned = c->len > 3 ? c->len - 3 : 0;

        if (c->len >= MAX_HEAD_BYTES) return RH_TOO_LARGE;
        if (server_stopping() && c->len == 0) return RH_CLOSED;

        int64_t rem = (deadline - time_mono_us()) / 1000;
        if (rem <= 0) return c->len ? RH_TIMEOUT : RH_CLOSED;

        struct pollfd pfd = { c->fd, POLLIN, 0 };
        int rc = poll(&pfd, 1, (int)LF_MIN(rem, 1000));
        if (rc < 0) {
            if (errno == EINTR) continue;
            return RH_CLOSED;
        }
        if (rc == 0) continue;

        ssize_t n = recv(c->fd, c->buf + c->len, MAX_HEAD_BYTES - c->len, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return RH_CLOSED;
        }
        if (n == 0) return RH_CLOSED;
        if (c->len == 0 && idle) {
            idle = false;
            deadline = time_mono_us() + (int64_t)HEAD_TIMEOUT_MS * 1000;
        }
        c->len += (size_t)n;
    }
}

static bool is_tchar(unsigned char ch) {
    return isalnum(ch) || strchr("!#$%&'*+-.^_`|~", ch) != NULL;
}

/* Parse the request head in place. Returns 0 or an HTTP error status. */
static int parse_head(char *buf, size_t head_len, Request *r) {
    if (memchr(buf, '\0', head_len)) return 400;

    char *p = buf;
    char *end = buf + head_len;

    char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol) return 400;
    char *line_end = eol > p && eol[-1] == '\r' ? eol - 1 : eol;
    *line_end = '\0';

    /* method */
    char *sp = strchr(p, ' ');
    if (!sp || sp == p || (size_t)(sp - p) >= sizeof(r->method)) return sp ? 501 : 400;
    for (char *q = p; q < sp; q++) {
        if (!is_tchar((unsigned char)*q)) return 400;
    }
    memcpy(r->method, p, (size_t)(sp - p));
    r->method[sp - p] = '\0';

    /* target */
    char *t = sp + 1;
    char *sp2 = strchr(t, ' ');
    if (!sp2 || sp2 == t) return 400;
    if ((size_t)(sp2 - t) > MAX_TARGET_LEN) return 414;
    for (char *q = t; q < sp2; q++) {
        if ((unsigned char)*q <= 0x20 || (unsigned char)*q == 0x7f) return 400;
    }
    *sp2 = '\0';
    r->target = t;

    /* version */
    const char *v = sp2 + 1;
    if (strncmp(v, "HTTP/", 5) != 0 || !isdigit((unsigned char)v[5]) || v[6] != '.' ||
        !isdigit((unsigned char)v[7]) || v[8] != '\0') {
        return 400;
    }
    if (v[5] != '1') return 505;
    r->minor = v[7] - '0';

    /* headers */
    r->nheaders = 0;
    p = eol + 1;
    while (p < end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) break;
        line_end = eol > p && eol[-1] == '\r' ? eol - 1 : eol;
        if (line_end == p) break; /* blank line: end of head */
        *line_end = '\0';

        if (*p == ' ' || *p == '\t') return 400; /* obsolete line folding */
        char *colon = strchr(p, ':');
        if (!colon || colon == p) return 400;
        for (char *q = p; q < colon; q++) {
            if (!is_tchar((unsigned char)*q)) return 400;
        }
        if (r->nheaders >= MAX_HEADERS) return 431;
        *colon = '\0';
        char *val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char *ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t')) *--ve = '\0';
        r->headers[r->nheaders].name = p;
        r->headers[r->nheaders].value = val;
        r->nheaders++;
        p = eol + 1;
    }
    return 0;
}

/* Split target into decoded path + query. Returns 0 or an HTTP status. */
static int parse_target(Request *r) {
    char *t = r->target;
    if (strncasecmp(t, "http://", 7) == 0 || strncasecmp(t, "https://", 8) == 0) {
        char *s = strstr(t, "://") + 3;
        char *slash = strchr(s, '/');
        t = slash ? slash : (char *)"/";
    }
    if (t[0] != '/') return 400;

    size_t plen = strcspn(t, "?#");
    r->query = t[plen] == '?' ? t + plen : "";
    if (url_decode_path(t, plen, r->path, sizeof(r->path)) < 0) return 400;
    if (!path_normalize(r->path, &r->trailing_slash)) return 400;
    return 0;
}

/* ============================================================ helpers */

static void etag_for(const struct stat *st, bool inject, char *out, size_t outsz) {
    snprintf(out, outsz, "\"%llx-%llx-%llx%s\"", (unsigned long long)st->st_ino,
             (unsigned long long)st->st_size,
             (unsigned long long)st->st_mtime * 1000000000ULL + (unsigned long long)LF_ST_MTIME_NSEC(st),
             inject ? "-lr" : "");
}

/* Weak comparison of an If-None-Match list against our ETag. */
static bool etag_list_matches(const char *list, const char *etag) {
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (*p == '*') return true;
        if (p[0] == 'W' && p[1] == '/') p += 2;
        const char *s = p;
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p++;
            if (*p == '"') p++;
        } else {
            while (*p && *p != ',') p++;
        }
        size_t n = (size_t)(p - s);
        if (n == strlen(etag) && strncmp(s, etag, n) == 0) return true;
        while (*p && *p != ',') p++;
    }
    return false;
}

static bool parse_u64(const char **pp, unsigned long long *out) {
    const char *p = *pp;
    if (!isdigit((unsigned char)*p)) return false;
    unsigned long long v = 0;
    while (isdigit((unsigned char)*p)) {
        unsigned d = (unsigned)(*p - '0');
        if (v > (~0ULL - d) / 10) return false;
        v = v * 10 + d;
        p++;
    }
    *pp = p;
    *out = v;
    return true;
}

/* 1 = valid single range, 0 = ignore header (serve 200), -1 = 416. */
static int parse_range(const char *spec, off_t size, off_t *start, off_t *len) {
    if (strncasecmp(spec, "bytes=", 6) != 0) return 0;
    const char *p = spec + 6;
    while (*p == ' ') p++;
    if (strchr(p, ',')) return 0; /* multipart ranges: send the whole file */

    unsigned long long a, b;
    if (*p == '-') {
        p++;
        if (!parse_u64(&p, &b)) return 0;
        while (*p == ' ') p++;
        if (*p) return 0;
        if (b == 0 || size == 0) return -1;
        *start = (unsigned long long)size > b ? size - (off_t)b : 0;
        *len = size - *start;
        return 1;
    }
    if (!parse_u64(&p, &a) || *p != '-') return 0;
    p++;
    bool has_b = parse_u64(&p, &b);
    while (*p == ' ') p++;
    if (*p) return 0;
    if (has_b && b < a) return 0;
    if (a >= (unsigned long long)size) return -1;
    off_t last = has_b && b < (unsigned long long)size - 1 ? (off_t)b : size - 1;
    *start = (off_t)a;
    *len = last - (off_t)a + 1;
    return 1;
}

static bool regular_file_inside(const char *root, const char *dir, const char *name, char *out, size_t outsz) {
    char joined[PATH_MAX];
    struct stat st;
    if (!path_join(joined, sizeof(joined), dir, name)) return false;
    if (!realpath(joined, out)) return false;
    (void)outsz;
    return path_is_inside(root, out) && stat(out, &st) == 0 && S_ISREG(st.st_mode);
}

/* ============================================================ file serving */

static void serve_file(Conn *c, const Request *r, const char *path, int status) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        send_error(c, r, errno == EACCES ? 403 : 404, errno == EACCES ? "Permission denied." : NULL, NULL);
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        send_error(c, r, 403, "Not a regular file.", NULL);
        return;
    }

    const char *ctype = http_mime_type(path);
    bool is_html = strncmp(ctype, "text/html", 9) == 0;
    bool inject = c->cfg->watch && is_html && st.st_size <= INJECT_MAX_SIZE;

    char etag[96], lastmod[64];
    etag_for(&st, inject, etag, sizeof(etag));
    http_date_format(st.st_mtime, lastmod, sizeof(lastmod));

    Buf h;
    buf_init(&h);

    if (status == 200) {
        const char *inm = req_header(r, "If-None-Match");
        const char *ims = req_header(r, "If-Modified-Since");
        time_t t;
        bool not_modified = inm ? etag_list_matches(inm, etag)
                                : (ims && http_date_parse(ims, &t) && st.st_mtime <= t);
        if (not_modified) {
            hdr_begin(c, &h, 304);
            buf_printf(&h, "ETag: %s\r\nLast-Modified: %s\r\nCache-Control: %s\r\n", etag, lastmod,
                       cache_control(c));
            send_with_body(c, &h, r, NULL, 0);
            buf_free(&h);
            close(fd);
            return;
        }
    }

    off_t start = 0, len = st.st_size;
    int code = status;
    const char *range = status == 200 && !inject ? req_header(r, "Range") : NULL;
    if (range) {
        bool use = true;
        const char *ir = req_header(r, "If-Range");
        if (ir) {
            time_t t;
            if (ir[0] == '"' || (ir[0] == 'W' && ir[1] == '/')) use = strcmp(ir, etag) == 0;
            else use = http_date_parse(ir, &t) && t == st.st_mtime;
        }
        if (use) {
            int rc = parse_range(range, st.st_size, &start, &len);
            if (rc < 0) {
                char extra[64];
                snprintf(extra, sizeof(extra), "Content-Range: bytes */%lld\r\n", (long long)st.st_size);
                close(fd);
                buf_free(&h);
                send_error(c, r, 416, "The requested range is outside the file.", extra);
                return;
            }
            if (rc > 0) code = 206;
        }
    }

    hdr_begin(c, &h, code);
    buf_printf(&h, "Content-Type: %s\r\n", ctype);
    if (status == 200) {
        buf_printf(&h, "ETag: %s\r\nLast-Modified: %s\r\nCache-Control: %s\r\nAccept-Ranges: %s\r\n", etag,
                   lastmod, cache_control(c), inject ? "none" : "bytes");
    } else {
        buf_puts(&h, "Cache-Control: no-store\r\n");
    }
    if (code == 206) {
        buf_printf(&h, "Content-Range: bytes %lld-%lld/%lld\r\n", (long long)start, (long long)(start + len - 1),
                   (long long)st.st_size);
    }

    if (inject) {
        size_t size = (size_t)st.st_size;
        size_t snip = sizeof(LIVE_RELOAD_SNIPPET) - 1;
        char *body = malloc(size + snip + 1);
        if (!body) {
            close(fd);
            buf_free(&h);
            send_error(c, r, 500, "Out of memory.", NULL);
            return;
        }
        size_t got = 0;
        while (got < size) {
            ssize_t n = pread(fd, body + got, size - got, (off_t)got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
        const char *at = mem_rfind_ci(body, got, "</body>");
        size_t pos = at ? (size_t)(at - body) : got;
        memmove(body + pos + snip, body + pos, got - pos);
        memcpy(body + pos, LIVE_RELOAD_SNIPPET, snip);
        size_t total = got + snip;
        buf_printf(&h, "Content-Length: %zu\r\n", total);
        send_with_body(c, &h, r, body, total);
        free(body);
        buf_free(&h);
        return;
    }

    buf_printf(&h, "Content-Length: %lld\r\n\r\n", (long long)len);
    if (h.oom || !conn_send(c, h.data, h.len) || r->head || len == 0) {
        buf_free(&h);
        close(fd);
        return;
    }
    buf_free(&h);
    send_file_range(c, fd, start, len);
    close(fd);
}

/* ============================================================ dir listing */

typedef struct {
    char   *name;
    bool    is_dir;
    bool    hidden;
    int64_t size;
    time_t  mtime;
} Entry;

static int entry_cmp(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static const char *icon_for(const Entry *e) {
    if (e->is_dir) return "dir";
    static const struct { const char *kind; const char *exts; } kinds[] = {
        { "img", ".png.jpg.jpeg.gif.webp.avif.svg.ico.bmp.tif.tiff.heic.jxl.apng." },
        { "code", ".js.mjs.cjs.ts.tsx.jsx.css.scss.sass.less.html.htm.json.wasm.map.xml.py.rb.go.rs.c.h."
                  "cpp.hpp.sh.vue.svelte.php.java.kt.swift.lua.toml.yaml.yml." },
        { "audio", ".mp3.wav.flac.ogg.oga.m4a.aac.opus.weba.mid." },
        { "video", ".mp4.webm.mov.mkv.m4v.avi.ogv.ts.m3u8." },
        { "zip", ".zip.gz.tgz.tar.7z.rar.bz2.xz.zst.br." },
        { "doc", ".md.txt.pdf.csv.tsv.log.rtf.doc.docx.xls.xlsx.ppt.pptx.ics.vtt.srt." },
        { "font", ".woff.woff2.ttf.otf.eot." },
    };
    const char *dot = strrchr(e->name, '.');
    if (!dot || dot == e->name || strlen(dot) > 12) return "file";
    char key[16];
    snprintf(key, sizeof(key), "%s.", dot);
    for (char *k = key; *k; k++) *k = (char)tolower((unsigned char)*k);
    for (size_t i = 0; i < LF_ARRAY_LEN(kinds); i++) {
        if (strstr(kinds[i].exts, key)) return kinds[i].kind;
    }
    return "file";
}

static const char DIR_STYLE[] =
    ":root{--bg:#f6f6fa;--card:#fff;--fg:#1f2330;--mu:#6b7280;--ln:#e7e7ef;--ac:#7c5cff;--hv:#f3f1ff;"
    "--dir:#d99a06;--img:#16a34a;--code:#2563eb;--audio:#db2777;--video:#dc2626;--zip:#9333ea;"
    "--doc:#0891b2;--font:#ea580c;--file:#64748b}"
    "@media(prefers-color-scheme:dark){:root{--bg:#11111b;--card:#1e1e2e;--fg:#cdd6f4;--mu:#9399b2;"
    "--ln:#313244;--ac:#cba6f7;--hv:#262637;--dir:#f9e2af;--img:#a6e3a1;--code:#89b4fa;--audio:#f5c2e7;"
    "--video:#f38ba8;--zip:#cba6f7;--doc:#94e2d5;--font:#fab387;--file:#a6adc8}}"
    "*{box-sizing:border-box}html{-webkit-text-size-adjust:100%}"
    "body{margin:0;background:var(--bg);color:var(--fg);"
    "font:14px/1.5 -apple-system,BlinkMacSystemFont,\"SF Pro Text\",\"Segoe UI\",Roboto,sans-serif}"
    "main{max-width:1000px;margin:0 auto;padding:32px 16px 48px}"
    "header{display:flex;flex-wrap:wrap;gap:12px;align-items:center;justify-content:space-between;margin:0 0 16px}"
    "h1{font-size:17px;font-weight:600;margin:0;display:flex;flex-wrap:wrap;align-items:center;gap:2px;"
    "word-break:break-all}h1 a{color:var(--fg);text-decoration:none;padding:2px 6px;border-radius:6px}"
    "h1 a:hover{background:var(--hv);color:var(--ac)}h1 .sep{color:var(--mu)}"
    "h1 .home{display:inline-flex;align-items:center;gap:6px;color:var(--ac)}"
    "input{font:inherit;color:inherit;background:var(--card);border:1px solid var(--ln);border-radius:10px;"
    "padding:8px 12px;width:min(260px,100%);outline:none}input:focus{border-color:var(--ac);"
    "box-shadow:0 0 0 3px color-mix(in srgb,var(--ac) 22%,transparent)}"
    ".card{background:var(--card);border:1px solid var(--ln);border-radius:14px;overflow:hidden;"
    "box-shadow:0 1px 2px rgba(0,0,0,.04)}"
    "table{width:100%;border-collapse:collapse;table-layout:fixed}"
    "th{font-weight:600;text-align:left;color:var(--mu);font-size:11px;text-transform:uppercase;"
    "letter-spacing:.06em;padding:10px 16px;border-bottom:1px solid var(--ln);cursor:pointer;"
    "user-select:none;white-space:nowrap}th:hover{color:var(--fg)}"
    "th[aria-sort=ascending]::after{content:\" ↑\"}th[aria-sort=descending]::after{content:\" ↓\"}"
    "td{padding:8px 16px;border-bottom:1px solid var(--ln);vertical-align:middle}"
    "tbody tr:last-child td{border-bottom:0}tbody tr:hover{background:var(--hv)}"
    "td.n a{display:flex;gap:10px;align-items:center;color:inherit;text-decoration:none;"
    "overflow-wrap:anywhere}td.n a:focus-visible{outline:2px solid var(--ac);border-radius:4px}"
    "tr.h td.n a{opacity:.6}"
    "svg.i{width:18px;height:18px;flex:none;fill:none;stroke:currentColor;stroke-width:1.8;"
    "stroke-linecap:round;stroke-linejoin:round}"
    ".k-dir{color:var(--dir)}.k-img{color:var(--img)}.k-code{color:var(--code)}.k-audio{color:var(--audio)}"
    ".k-video{color:var(--video)}.k-zip{color:var(--zip)}.k-doc{color:var(--doc)}.k-font{color:var(--font)}"
    ".k-file,.k-up{color:var(--file)}"
    "th.s,td.s{text-align:right;width:110px}th.m,td.m{width:170px}"
    "td.s,td.m{color:var(--mu);white-space:nowrap;font-variant-numeric:tabular-nums}"
    ".empty{padding:40px 16px;text-align:center;color:var(--mu)}"
    "footer{margin-top:14px;color:var(--mu);font-size:12px;display:flex;justify-content:space-between;"
    "gap:12px;flex-wrap:wrap}kbd{font:11px ui-monospace,SFMono-Regular,Menlo,monospace;"
    "border:1px solid var(--ln);border-bottom-width:2px;border-radius:4px;padding:0 4px}"
    "@media(max-width:640px){th.m,td.m{display:none}th.s,td.s{width:84px}main{padding-top:20px}}";

static const char DIR_ICONS[] =
    "<svg width=\"0\" height=\"0\" style=\"position:absolute\" aria-hidden=\"true\">"
    "<symbol id=\"i-dir\" viewBox=\"0 0 24 24\"><path d=\"M3 7.5A2.5 2.5 0 0 1 5.5 5H9l2 2.5h7.5A2.5 2.5 0 0 1 "
    "21 10v7.5a2.5 2.5 0 0 1-2.5 2.5h-13A2.5 2.5 0 0 1 3 17.5z\" fill=\"currentColor\" fill-opacity=\".18\"/>"
    "</symbol>"
    "<symbol id=\"i-file\" viewBox=\"0 0 24 24\"><path d=\"M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 "
    "2-2V8z\"/><path d=\"M14 3v5h5\"/></symbol>"
    "<symbol id=\"i-img\" viewBox=\"0 0 24 24\"><rect x=\"3\" y=\"4\" width=\"18\" height=\"16\" rx=\"2.5\"/>"
    "<circle cx=\"9\" cy=\"10\" r=\"1.8\"/><path d=\"m21 16-5-5-8 9\"/></symbol>"
    "<symbol id=\"i-code\" viewBox=\"0 0 24 24\"><path d=\"m8 8-4.5 4L8 16M16 8l4.5 4-4.5 4M13.5 5l-3 14\"/>"
    "</symbol>"
    "<symbol id=\"i-audio\" viewBox=\"0 0 24 24\"><path d=\"M9 18V5l11-2v13\"/><circle cx=\"6\" cy=\"18\" "
    "r=\"3\"/><circle cx=\"17\" cy=\"16\" r=\"3\"/></symbol>"
    "<symbol id=\"i-video\" viewBox=\"0 0 24 24\"><rect x=\"3\" y=\"5\" width=\"14\" height=\"14\" rx=\"2.5\"/>"
    "<path d=\"m17 10 4-2.5v9L17 14\"/></symbol>"
    "<symbol id=\"i-zip\" viewBox=\"0 0 24 24\"><path d=\"M21 8v11a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8\"/>"
    "<path d=\"M1.5 4h21v4h-21zM10 12h4\"/></symbol>"
    "<symbol id=\"i-doc\" viewBox=\"0 0 24 24\"><path d=\"M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 "
    "2-2V8z\"/><path d=\"M14 3v5h5M9 13h6M9 17h6\"/></symbol>"
    "<symbol id=\"i-font\" viewBox=\"0 0 24 24\"><path d=\"M5 20 11 4h2l6 16M7.5 14h9\"/></symbol>"
    "<symbol id=\"i-up\" viewBox=\"0 0 24 24\"><path d=\"M12 19V5M5 12l7-7 7 7\"/></symbol>"
    "<symbol id=\"i-home\" viewBox=\"0 0 24 24\"><path d=\"m3 11 9-7 9 7v8.5a1.5 1.5 0 0 1-1.5 1.5H15v-6H9v6"
    "H4.5A1.5 1.5 0 0 1 3 19.5z\"/></symbol>"
    "</svg>";

static const char DIR_SCRIPT[] =
    "<script>(()=>{const tb=document.querySelector('tbody'),q=document.getElementById('q');"
    "const rows=[...tb.querySelectorAll('tr[data-name]')];let key='name',dir=1;"
    "const nat=(a,b)=>a.localeCompare(b,undefined,{numeric:true,sensitivity:'base'});"
    "const cmp=(a,b)=>{const da=a.dataset.dir?0:1,db=b.dataset.dir?0:1;if(da!==db)return da-db;"
    "if(key==='name')return nat(a.dataset.name,b.dataset.name)*dir;"
    "return((+a.dataset[key])-(+b.dataset[key]))*dir||nat(a.dataset.name,b.dataset.name);};"
    "document.querySelectorAll('th[data-k]').forEach(th=>th.addEventListener('click',()=>{"
    "const k=th.dataset.k;dir=key===k?-dir:1;key=k;"
    "document.querySelectorAll('th').forEach(t=>t.removeAttribute('aria-sort'));"
    "th.setAttribute('aria-sort',dir>0?'ascending':'descending');rows.sort(cmp).forEach(r=>tb.appendChild(r));}));"
    "q&&q.addEventListener('input',()=>{const v=q.value.trim().toLowerCase();"
    "rows.forEach(r=>{r.hidden=!!v&&!r.dataset.name.toLowerCase().includes(v);});});"
    "document.addEventListener('keydown',e=>{if(e.key==='/'&&document.activeElement!==q){e.preventDefault();"
    "q.focus();}else if(e.key==='Escape'&&document.activeElement===q){q.value='';q.dispatchEvent(new Event('input'));"
    "q.blur();}});})();</script>";

static void send_dir_listing(Conn *c, const Request *r, const char *dirpath) {
    DIR *d = opendir(dirpath);
    if (!d) {
        send_error(c, r, 403, "Directory cannot be read.", NULL);
        return;
    }

    Entry *ents = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    char child[PATH_MAX];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            Entry *ne = realloc(ents, cap * sizeof(Entry));
            if (!ne) break;
            ents = ne;
        }
        Entry *e = &ents[n];
        e->name = strdup(de->d_name);
        if (!e->name) break;
        e->is_dir = false;
        e->hidden = de->d_name[0] == '.';
        e->size = 0;
        e->mtime = 0;
        struct stat st;
        if (path_join(child, sizeof(child), dirpath, de->d_name) && stat(child, &st) == 0) {
            e->is_dir = S_ISDIR(st.st_mode);
            e->size = (int64_t)st.st_size;
            e->mtime = st.st_mtime;
        }
        n++;
    }
    closedir(d);
    if (n) qsort(ents, n, sizeof(Entry), entry_cmp);

    Buf b;
    buf_init(&b);
    buf_puts(&b, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                 "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                 "<meta name=\"color-scheme\" content=\"light dark\"><title>Index of ");
    buf_html_escape(&b, r->path);
    buf_puts(&b, "</title><style>");
    buf_puts(&b, DIR_STYLE);
    buf_puts(&b, "</style></head><body>");
    buf_puts(&b, DIR_ICONS);
    buf_puts(&b, "<main><header><h1><a class=\"home\" href=\"/\" title=\"Root\">"
                 "<svg class=\"i\"><use href=\"#i-home\"/></svg></a>");

    /* Breadcrumbs */
    {
        Buf acc;
        buf_init(&acc);
        buf_putc(&acc, '/');
        const char *p = r->path;
        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;
            const char *s = p;
            while (*p && *p != '/') p++;
            char seg[PATH_MAX];
            size_t sl = LF_MIN((size_t)(p - s), sizeof(seg) - 1);
            memcpy(seg, s, sl);
            seg[sl] = '\0';
            buf_puts(&acc, seg);
            buf_putc(&acc, '/');
            buf_puts(&b, "<span class=\"sep\">/</span><a href=\"");
            Buf enc;
            buf_init(&enc);
            buf_url_encode_path(&enc, acc.data);
            buf_html_escape(&b, enc.data ? enc.data : "/");
            buf_free(&enc);
            buf_puts(&b, "\">");
            buf_html_escape(&b, seg);
            buf_puts(&b, "</a>");
        }
        buf_free(&acc);
    }
    buf_puts(&b, "</h1><input id=\"q\" type=\"search\" placeholder=\"Filter  /\" aria-label=\"Filter files\" "
                 "autocomplete=\"off\" spellcheck=\"false\"></header><div class=\"card\"><table><thead><tr>"
                 "<th data-k=\"name\" aria-sort=\"ascending\">Name</th><th class=\"s\" data-k=\"size\">Size</th>"
                 "<th class=\"m\" data-k=\"mtime\">Modified</th></tr></thead><tbody>");

    if (strcmp(r->path, "/") != 0) {
        buf_puts(&b, "<tr class=\"up\"><td class=\"n\"><a href=\"../\"><svg class=\"i k-up\">"
                     "<use href=\"#i-up\"/></svg>Parent directory</a></td><td class=\"s\"></td>"
                     "<td class=\"m\"></td></tr>");
    }

    size_t ndirs = 0, nfiles = 0;
    int64_t total = 0;
    for (size_t i = 0; i < n && !b.oom; i++) {
        Entry *e = &ents[i];
        const char *kind = icon_for(e);
        char size[32] = "—", when[32] = "";
        if (e->is_dir) {
            ndirs++;
        } else {
            nfiles++;
            total += e->size;
            fmt_bytes(e->size, size, sizeof(size));
        }
        if (e->mtime) {
            struct tm tm;
            localtime_r(&e->mtime, &tm);
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
        }
        buf_printf(&b, "<tr%s data-name=\"", e->hidden ? " class=\"h\"" : "");
        buf_html_escape(&b, e->name);
        buf_printf(&b, "\" data-size=\"%lld\" data-mtime=\"%lld\"%s><td class=\"n\"><a href=\"",
                   e->is_dir ? -1LL : (long long)e->size, (long long)e->mtime, e->is_dir ? " data-dir=\"1\"" : "");
        Buf enc;
        buf_init(&enc);
        buf_url_encode_path(&enc, e->name);
        if (e->is_dir) buf_putc(&enc, '/');
        buf_html_escape(&b, enc.data ? enc.data : "");
        buf_free(&enc);
        buf_printf(&b, "\"><svg class=\"i k-%s\"><use href=\"#i-%s\"/></svg>", kind, kind);
        buf_html_escape(&b, e->name);
        if (e->is_dir) buf_putc(&b, '/');
        buf_printf(&b, "</a></td><td class=\"s\">%s</td><td class=\"m\">%s</td></tr>", size, when);
    }
    if (n == 0) buf_puts(&b, "<tr><td class=\"empty\" colspan=\"3\">This folder is empty.</td></tr>");

    char total_s[32];
    fmt_bytes(total, total_s, sizeof(total_s));
    buf_printf(&b, "</tbody></table></div><footer><span>%zu folder%s · %zu file%s · %s</span>"
                   "<span>Press <kbd>/</kbd> to filter · %s %s</span></footer></main>",
               ndirs, ndirs == 1 ? "" : "s", nfiles, nfiles == 1 ? "" : "s", total_s, LOCALFS_NAME,
               LOCALFS_VERSION);
    buf_puts(&b, DIR_SCRIPT);
    if (c->cfg->watch) buf_puts(&b, LIVE_RELOAD_SNIPPET);
    buf_puts(&b, "</body></html>\n");

    for (size_t i = 0; i < n; i++) free(ents[i].name);
    free(ents);

    if (b.oom) {
        buf_free(&b);
        send_error(c, r, 500, "Directory listing too large.", NULL);
        return;
    }
    Buf h;
    buf_init(&h);
    hdr_begin(c, &h, 200);
    buf_printf(&h, "Content-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\n",
               b.len);
    send_with_body(c, &h, r, b.data, b.len);
    buf_free(&h);
    buf_free(&b);
}

/* ============================================================ routing */

static void not_found(Conn *c, const Request *r) {
    const Site *site = &c->cfg->sites[c->site];
    char real[PATH_MAX];

    if (c->cfg->spa) {
        const char *base = strrchr(r->path, '/');
        base = base ? base + 1 : r->path;
        if (!strchr(base, '.') && regular_file_inside(site->root_real, site->root_real, "index.html", real,
                                                      sizeof(real))) {
            serve_file(c, r, real, 200);
            return;
        }
    }
    if (regular_file_inside(site->root_real, site->root_real, "404.html", real, sizeof(real))) {
        serve_file(c, r, real, 404);
        return;
    }
    send_error(c, r, 404, "The requested resource was not found on this server.", NULL);
}

static void serve_static(Conn *c, const Request *r) {
    const Site *site = &c->cfg->sites[c->site];
    const char *root = site->root_real;
    const char *rel = r->path;
    size_t best = 0;

    for (size_t i = 0; i < site->nroutes; i++) {
        const Route *rt = &site->routes[i];
        size_t ml = strlen(rt->mount);
        bool is_root = strcmp(rt->mount, "/") == 0;
        bool match = is_root || (strncmp(r->path, rt->mount, ml) == 0 &&
                                 (r->path[ml] == '/' || r->path[ml] == '\0'));
        if (match && (ml > best || (is_root && best == 0))) {
            best = ml;
            root = rt->source_real;
            rel = is_root ? r->path : r->path + ml;
        }
    }

    char phys[PATH_MAX], real[PATH_MAX];
    if (!path_join(phys, sizeof(phys), root, rel)) {
        send_error(c, r, 414, "Path too long.", NULL);
        return;
    }
    if (!realpath(phys, real)) {
        if (errno == EACCES) send_error(c, r, 403, "Permission denied.", NULL);
        else not_found(c, r);
        return;
    }
    if (!path_is_inside(root, real)) {
        send_error(c, r, 403, "This path resolves outside of the served folder.", NULL);
        return;
    }

    struct stat st;
    if (stat(real, &st) != 0) {
        not_found(c, r);
        return;
    }

    if (S_ISDIR(st.st_mode)) {
        if (!r->trailing_slash && strcmp(r->path, "/") != 0) {
            Buf loc;
            buf_init(&loc);
            buf_url_encode_path(&loc, r->path);
            buf_putc(&loc, '/');
            buf_puts(&loc, r->query);
            if (!loc.oom) send_redirect(c, r, loc.data);
            else send_error(c, r, 500, NULL, NULL);
            buf_free(&loc);
            return;
        }
        char index[PATH_MAX];
        if (regular_file_inside(root, real, "index.html", index, sizeof(index))) {
            serve_file(c, r, index, 200);
            return;
        }
        if (c->cfg->dir_list) {
            send_dir_listing(c, r, real);
            return;
        }
        not_found(c, r);
        return;
    }

    if (!S_ISREG(st.st_mode)) {
        send_error(c, r, 403, "Not a regular file.", NULL);
        return;
    }
    if (r->trailing_slash) {
        not_found(c, r);
        return;
    }
    serve_file(c, r, real, 200);
}

/* ============================================================ live reload */

static void serve_events(Conn *c, const Request *r) {
    if (!c->cfg->watch) {
        send_error(c, r, 404, "Live reload is not enabled (start with --watch).", NULL);
        return;
    }
    c->keep_alive = false;
    c->no_log = !c->cfg->verbose;

    Buf h;
    buf_init(&h);
    hdr_begin(c, &h, 200);
    buf_puts(&h, "Content-Type: text/event-stream; charset=utf-8\r\n"
                 "Cache-Control: no-cache, no-transform\r\nX-Accel-Buffering: no\r\n\r\n");
    if (r->head) {
        conn_send(c, h.data, h.len);
        buf_free(&h);
        return;
    }
    buf_printf(&h, "retry: 1000\n\nevent: hello\ndata: %s\n\n", server_boot_id());
    bool ok = !h.oom && conn_send(c, h.data, h.len);
    buf_free(&h);
    if (!ok) return;

    hub_client_enter();
    uint64_t seen = hub_generation(c->site);
    int64_t last_send = time_mono_us();
    char path[256], msg[320];

    while (!server_stopping()) {
        int rc = hub_wait(c->site, &seen, 1000, path, sizeof(path));
        if (rc < 0) break;
        if (rc > 0) {
            char clean[256];
            str_sanitize(path, clean, sizeof(clean));
            int m = snprintf(msg, sizeof(msg), "event: reload\ndata: %s\n\n", clean);
            if (!send_body(c, msg, (size_t)m)) break;
            last_send = time_mono_us();
        }

        /* Detect a closed peer promptly so dead tabs don't linger. */
        struct pollfd pfd = { c->fd, POLLIN, 0 };
        if (poll(&pfd, 1, 0) > 0) {
            char tmp[64];
            ssize_t n = recv(c->fd, tmp, sizeof(tmp), MSG_DONTWAIT);
            if (n <= 0 && !(n < 0 && (errno == EAGAIN || errno == EINTR))) break;
        }
        if (time_mono_us() - last_send >= (int64_t)SSE_PING_MS * 1000) {
            if (!send_body(c, ": ping\n\n", 8)) break;
            last_send = time_mono_us();
        }
    }
    hub_client_leave();
}

/* ============================================================ dispatch */

static void handle_options(Conn *c, const Request *r) {
    Buf h;
    buf_init(&h);
    hdr_begin(c, &h, 204);
    buf_puts(&h, "Allow: GET, HEAD, OPTIONS\r\n");
    if (c->cfg->cors) {
        const char *rh = req_header(r, "Access-Control-Request-Headers");
        buf_puts(&h, "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n");
        if (rh) {
            char clean[512];
            str_sanitize(rh, clean, sizeof(clean));
            buf_printf(&h, "Access-Control-Allow-Headers: %s\r\n", clean);
        }
        buf_puts(&h, "Access-Control-Max-Age: 86400\r\n");
        if (c->cfg->auth) buf_puts(&h, "Vary: Origin\r\n");
    }
    buf_puts(&h, "Content-Length: 0\r\n");
    send_with_body(c, &h, r, NULL, 0);
    buf_free(&h);
}

static bool authorized(const Conn *c, const Request *r) {
    if (!c->cfg->auth_expected) return true;
    const char *a = req_header(r, "Authorization");
    if (!a || strncasecmp(a, "Basic ", 6) != 0) return false;
    const char *cred = a + 6;
    while (*cred == ' ') cred++;
    return const_time_eq(cred, c->cfg->auth_expected);
}

static void handle_request(Conn *c, Request *r, int parse_status, int64_t *body_len) {
    *body_len = 0;
    if (parse_status) {
        c->keep_alive = false;
        c->linger = true;
        send_error(c, r, parse_status, "The request could not be understood.", NULL);
        return;
    }

    const char *conn = req_header(r, "Connection");
    c->keep_alive = r->minor >= 1 ? !(conn && has_token(conn, "close")) : (conn && has_token(conn, "keep-alive"));
    if (server_stopping() || c->served + 1 >= MAX_REQS_PER_CONN) c->keep_alive = false;

    /* Request body framing (we never need bodies, but must skip them). */
    if (req_header(r, "Transfer-Encoding")) {
        c->keep_alive = false;
        c->linger = true;
    }
    const char *cl = req_header(r, "Content-Length");
    if (cl) {
        const char *p = cl;
        unsigned long long v;
        if (!parse_u64(&p, &v) || *p) {
            c->keep_alive = false;
            c->linger = true;
            send_error(c, r, 400, "Invalid Content-Length.", NULL);
            return;
        }
        if (v > MAX_DISCARD_BODY) {
            c->keep_alive = false;
            c->linger = true;
        } else {
            *body_len = (int64_t)v;
        }
    }

    if (r->minor >= 1 && !req_header(r, "Host")) {
        c->keep_alive = false;
        send_error(c, r, 400, "HTTP/1.1 requests must include a Host header.", NULL);
        return;
    }

    bool is_get = strcmp(r->method, "GET") == 0;
    r->head = strcmp(r->method, "HEAD") == 0;
    bool is_options = strcmp(r->method, "OPTIONS") == 0;

    if (is_options && strcmp(r->target, "*") == 0) {
        handle_options(c, r);
        return;
    }

    int ts = parse_target(r);
    if (ts) {
        send_error(c, r, ts, "Malformed or unsafe request path.", NULL);
        return;
    }

    if (is_options && c->cfg->cors) {
        handle_options(c, r);
        return;
    }

    if (!authorized(c, r)) {
        send_error(c, r, 401, "Authentication required.",
                   "WWW-Authenticate: Basic realm=\"" LOCALFS_NAME "\", charset=\"UTF-8\"\r\n");
        return;
    }

    if (is_options) {
        handle_options(c, r);
        return;
    }
    if (!is_get && !r->head) {
        if (*body_len) {
            c->keep_alive = false;
            c->linger = true;
        }
        send_error(c, r, 405, "Only GET, HEAD and OPTIONS are supported.", "Allow: GET, HEAD, OPTIONS\r\n");
        return;
    }

    if (strcmp(r->path, LOCALFS_EVENTS_PATH) == 0) {
        serve_events(c, r);
        return;
    }
    if (str_starts_with(r->path, "/__localfs/") || strcmp(r->path, "/__localfs") == 0) {
        send_error(c, r, 404, NULL, NULL);
        return;
    }
    serve_static(c, r);
}

/* Drop `n` request-body bytes after the head. Returns false on failure. */
static bool discard_body(Conn *c, size_t head_len, int64_t n) {
    size_t avail = c->len - head_len;
    if ((int64_t)avail >= n) {
        size_t consumed = head_len + (size_t)n;
        memmove(c->buf, c->buf + consumed, c->len - consumed);
        c->len -= consumed;
        return true;
    }
    n -= (int64_t)avail;
    c->len = 0;
    char tmp[4096];
    while (n > 0) {
        struct pollfd pfd = { c->fd, POLLIN, 0 };
        if (poll(&pfd, 1, HEAD_TIMEOUT_MS) <= 0) return false;
        ssize_t got = recv(c->fd, tmp, (size_t)LF_MIN((int64_t)sizeof(tmp), n), 0);
        if (got <= 0) return false;
        n -= got;
    }
    return true;
}

/*
 * Lingering close: when we answer and hang up while the client may still
 * be sending (oversized headers, unread bodies), closing immediately makes
 * the kernel send RST, which can destroy the response before the client
 * reads it. Half-close our side, then drain input briefly before close().
 */
static void lingering_close(int fd) {
    shutdown(fd, SHUT_WR);
    int64_t deadline = time_mono_us() + 2000000;
    size_t drained = 0;
    char tmp[4096];
    while (drained < (1u << 20) && !server_stopping()) {
        int64_t rem = (deadline - time_mono_us()) / 1000;
        if (rem <= 0) break;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int rc = poll(&pfd, 1, (int)LF_MIN(rem, 250));
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) break;
        if (rc == 0) continue;
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        drained += (size_t)n;
    }
}

void http_handle_connection(int fd, int site, const char *client_ip) {
    Conn c;
    memset(&c, 0, sizeof(c));
    c.fd = fd;
    c.site = site;
    c.client = client_ip;
    c.buf = malloc(MAX_HEAD_BYTES + 1);
    if (!c.buf) return;

    for (;;) {
        size_t head_len = 0;
        ReadHead rh = read_head(&c, &head_len);
        if (rh == RH_CLOSED) break;

        int64_t t0 = time_mono_us();
        c.cfg = server_acquire_config();
        if (!c.cfg || (size_t)site >= c.cfg->nsites) {
            config_release(c.cfg);
            break;
        }
        c.status = 0;
        c.body_bytes = 0;
        c.broken = false;
        c.no_log = false;
        c.linger = false;
        c.keep_alive = false;

        Request req;
        memset(&req, 0, sizeof(req));
        req.query = "";
        int64_t body_len = 0;

        if (rh == RH_TIMEOUT) {
            send_error(&c, NULL, 408, "Timed out waiting for the request.", NULL);
            str_copy(req.method, sizeof(req.method), "-");
        } else if (rh == RH_TOO_LARGE) {
            c.linger = true;
            send_error(&c, NULL, 431, "Request headers are too large.", NULL);
            str_copy(req.method, sizeof(req.method), "-");
        } else {
            int ps = parse_head(c.buf, head_len, &req);
            if (ps && !req.method[0]) str_copy(req.method, sizeof(req.method), "-");
            handle_request(&c, &req, ps, &body_len);
        }

        if (!c.no_log) {
            log_request(site, c.status, req.method, req.target ? req.target : "-", c.body_bytes,
                        time_mono_us() - t0, c.client);
        }
        config_release(c.cfg);
        c.cfg = NULL;
        c.served++;

        if (rh != RH_OK || c.broken || !c.keep_alive) {
            if (c.linger && !c.broken) lingering_close(fd);
            break;
        }
        if (!discard_body(&c, head_len, body_len)) break;
    }
    free(c.buf);
}
