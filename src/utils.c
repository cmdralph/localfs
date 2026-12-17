/*
 * utils.c - shared helpers. Nothing here knows about HTTP or the TUI.
 */
#include "platform.h"
#include "utils.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <unistd.h>

/* ================================================================ memory */

static void oom_abort(void) {
    static const char msg[] = "localfs: out of memory\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    abort();
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) oom_abort();
    return p;
}

void *xcalloc(size_t n, size_t size) {
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) oom_abort();
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) oom_abort();
    return q;
}

char *xstrdup(const char *s) {
    return xstrndup(s, strlen(s));
}

char *xstrndup(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* ================================================================ Buf */

void buf_init(Buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = false;
}

void buf_free(Buf *b) {
    free(b->data);
    buf_init(b);
}

void buf_reset(Buf *b) {
    b->len = 0;
    b->oom = false;
    if (b->data) b->data[0] = '\0';
}

bool buf_reserve(Buf *b, size_t extra) {
    if (b->oom) return false;
    if (extra > SIZE_MAX / 2 - b->len) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return true;

    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) cap *= 2;

    char *p = realloc(b->data, cap);
    if (!p) {
        b->oom = true;
        return false;
    }
    b->data = p;
    b->cap = cap;
    return true;
}

bool buf_append(Buf *b, const void *data, size_t n) {
    if (!buf_reserve(b, n)) return false;
    if (n) memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

bool buf_puts(Buf *b, const char *s) {
    return buf_append(b, s, strlen(s));
}

bool buf_putc(Buf *b, char c) {
    return buf_append(b, &c, 1);
}

bool buf_vprintf(Buf *b, const char *fmt, va_list ap) {
    char stack[512];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(stack, sizeof(stack), fmt, copy);
    va_end(copy);
    if (n < 0) return false;
    if ((size_t)n < sizeof(stack)) return buf_append(b, stack, (size_t)n);

    if (!buf_reserve(b, (size_t)n)) return false;
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
    return true;
}

bool buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    bool ok = buf_vprintf(b, fmt, ap);
    va_end(ap);
    return ok;
}

bool buf_repeat(Buf *b, const char *s, int count) {
    size_t n = strlen(s);
    for (int i = 0; i < count; i++) {
        if (!buf_append(b, s, n)) return false;
    }
    return true;
}

bool buf_html_escape(Buf *b, const char *s) {
    const char *run = s;
    for (; *s; s++) {
        const char *rep = NULL;
        switch (*s) {
            case '&':  rep = "&amp;";  break;
            case '<':  rep = "&lt;";   break;
            case '>':  rep = "&gt;";   break;
            case '"':  rep = "&quot;"; break;
            case '\'': rep = "&#39;";  break;
            default: break;
        }
        if (rep) {
            buf_append(b, run, (size_t)(s - run));
            buf_puts(b, rep);
            run = s + 1;
        }
    }
    buf_append(b, run, (size_t)(s - run));
    return !b->oom;
}

bool buf_url_encode_path(Buf *b, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            buf_putc(b, (char)c);
        } else {
            char esc[3] = { '%', hex[c >> 4], hex[c & 15] };
            buf_append(b, esc, 3);
        }
    }
    return !b->oom;
}

/* ================================================================ strings */

char *str_trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

bool str_parse_bool(const char *s, bool *out) {
    if (!s) return false;
    if (str_ieq(s, "true") || str_ieq(s, "yes") || str_ieq(s, "on") || strcmp(s, "1") == 0) {
        *out = true;
        return true;
    }
    if (str_ieq(s, "false") || str_ieq(s, "no") || str_ieq(s, "off") || strcmp(s, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

bool str_parse_long(const char *s, long min, long max, long *out) {
    if (!s || !*s) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno || !end || *end != '\0' || v < min || v > max) return false;
    *out = v;
    return true;
}

bool str_parse_port(const char *s, int *out) {
    long v;
    if (!str_parse_long(s, 0, 65535, &v)) return false;
    *out = (int)v;
    return true;
}

bool str_ieq(const char *a, const char *b) {
    return strcasecmp(a, b) == 0;
}

bool str_starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool str_ends_with_ci(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcasecmp(s + n - m, suffix) == 0;
}

const char *mem_rfind_ci(const char *hay, size_t hlen, const char *needle) {
    size_t m = strlen(needle);
    if (m == 0 || m > hlen) return NULL;
    for (size_t i = hlen - m + 1; i-- > 0;) {
        if (strncasecmp(hay + i, needle, m) == 0) return hay + i;
    }
    return NULL;
}

void str_sanitize(const char *src, char *dst, size_t dstsz) {
    if (dstsz == 0) return;
    size_t i = 0;
    for (; src && src[i] && i + 1 < dstsz; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    dst[i] = '\0';
}

void str_copy(char *dst, size_t dstsz, const char *src) {
    if (dstsz == 0) return;
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

size_t utf8_width(const char *s) {
    size_t w = 0;
    for (; *s; s++) {
        if (((unsigned char)*s & 0xC0) != 0x80) w++;
    }
    return w;
}

size_t utf8_prefix_bytes(const char *s, size_t cells) {
    size_t i = 0, w = 0;
    while (s[i]) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) {
            if (w == cells) break;
            w++;
        }
        i++;
    }
    return i;
}

/* ================================================================ URL / path */

static int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

long url_decode_path(const char *src, size_t srclen, char *dst, size_t dstsz) {
    size_t di = 0;
    for (size_t si = 0; si < srclen; si++) {
        if (di + 1 >= dstsz) return -1;
        unsigned char c = (unsigned char)src[si];
        if (c == '%') {
            if (si + 2 >= srclen) return -1;
            int hi = hex_val((unsigned char)src[si + 1]);
            int lo = hex_val((unsigned char)src[si + 2]);
            if (hi < 0 || lo < 0) return -1;
            c = (unsigned char)((hi << 4) | lo);
            si += 2;
        }
        if (c == 0 || c < 0x20 || c == 0x7f) return -1;
        dst[di++] = (char)c;
    }
    dst[di] = '\0';
    return (long)di;
}

bool path_normalize(char *path, bool *trailing_slash) {
    size_t n = strlen(path);
    if (trailing_slash) *trailing_slash = n > 0 && path[n - 1] == '/';

    char *out = path;
    size_t o = 0;
    const char *p = path;

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - seg);

        if (len == 1 && seg[0] == '.') continue;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') return false;

        out[o++] = '/';
        memmove(out + o, seg, len);
        o += len;
    }
    if (o == 0) out[o++] = '/';
    out[o] = '\0';
    return true;
}

bool path_is_inside(const char *root, const char *path) {
    if (strcmp(root, "/") == 0) return path[0] == '/';
    size_t n = strlen(root);
    if (strncmp(root, path, n) != 0) return false;
    return path[n] == '\0' || path[n] == '/';
}

bool path_join(char *out, size_t outsz, const char *a, const char *b) {
    while (*b == '/') b++;
    int w;
    if (!*b) {
        w = snprintf(out, outsz, "%s", a);
    } else {
        size_t al = strlen(a);
        bool slash = al > 0 && a[al - 1] == '/';
        w = snprintf(out, outsz, "%s%s%s", a, slash ? "" : "/", b);
    }
    return w >= 0 && (size_t)w < outsz;
}

void path_display(const char *path, char *out, size_t outsz) {
    const char *home = getenv("HOME");
    if (home && *home && strcmp(home, "/") != 0 && path_is_inside(home, path)) {
        snprintf(out, outsz, "~%s", path + strlen(home));
    } else {
        str_copy(out, outsz, path);
    }
}

/* ================================================================ time */

int64_t time_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int64_t time_wall_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static const char *const MONTHS[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char *const WDAYS[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

void http_date_format(time_t t, char *out, size_t outsz) {
    struct tm tm;
    gmtime_r(&t, &tm);
    /* Locale-independent IMF-fixdate. */
    snprintf(out, outsz, "%s, %02d %s %04d %02d:%02d:%02d GMT",
             WDAYS[tm.tm_wday % 7], tm.tm_mday, MONTHS[tm.tm_mon % 12],
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

bool http_date_parse(const char *s, time_t *out) {
    char wday[4], mon[4];
    int day, year, hh, mm, ss;
    if (sscanf(s, "%3s, %2d %3s %4d %2d:%2d:%2d GMT", wday, &day, mon, &year, &hh, &mm, &ss) != 7) {
        return false;
    }
    int m = -1;
    for (int i = 0; i < 12; i++) {
        if (strcmp(mon, MONTHS[i]) == 0) { m = i; break; }
    }
    if (m < 0 || day < 1 || day > 31 || hh > 23 || mm > 59 || ss > 60 || year < 1970) return false;

    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = m;
    tm.tm_mday = day;
    tm.tm_hour = hh;
    tm.tm_min = mm;
    tm.tm_sec = ss;
    time_t t = timegm(&tm);
    if (t == (time_t)-1) return false;
    *out = t;
    return true;
}

void fmt_bytes(int64_t n, char *out, size_t outsz) {
    static const char *const units[] = { "B", "KB", "MB", "GB", "TB" };
    if (n < 0) n = 0;
    if (n < 1024) {
        snprintf(out, outsz, "%lld B", (long long)n);
        return;
    }
    double v = (double)n;
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        u++;
    }
    snprintf(out, outsz, v < 10.0 ? "%.2f %s" : v < 100.0 ? "%.1f %s" : "%.0f %s", v, units[u]);
}

void fmt_latency(int64_t us, char *out, size_t outsz) {
    if (us < 0) us = 0;
    if (us < 1000) snprintf(out, outsz, "%lld µs", (long long)us);
    else if (us < 10000) snprintf(out, outsz, "%.2f ms", (double)us / 1000.0);
    else if (us < 1000000) snprintf(out, outsz, "%.1f ms", (double)us / 1000.0);
    else snprintf(out, outsz, "%.2f s", (double)us / 1e6);
}

void fmt_uptime(int64_t secs, char *out, size_t outsz) {
    if (secs < 0) secs = 0;
    long long d = secs / 86400, h = (secs / 3600) % 24, m = (secs / 60) % 60, s = secs % 60;
    if (d > 0) snprintf(out, outsz, "%lldd %02lld:%02lld:%02lld", d, h, m, s);
    else snprintf(out, outsz, "%02lld:%02lld:%02lld", h, m, s);
}

void fmt_thousands(uint64_t n, char *out, size_t outsz) {
    char tmp[32];
    int len = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)n);
    size_t o = 0;
    for (int i = 0; i < len && o + 1 < outsz; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 2 < outsz) out[o++] = ',';
        out[o++] = tmp[i];
    }
    if (outsz) out[o < outsz ? o : outsz - 1] = '\0';
}

void fmt_clock_ms(int64_t wall_ms, char *out, size_t outsz) {
    time_t t = (time_t)(wall_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, outsz, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec,
             (int)(wall_ms % 1000));
}

/* ================================================================ encoding */

size_t base64_encode(const unsigned char *in, size_t n, char *out, size_t outsz) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((n + 2) / 3) * 4;
    if (outsz < need + 1) {
        if (outsz) out[0] = '\0';
        return 0;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? tbl[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

bool const_time_eq(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    size_t n = LF_MAX(la, lb);
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

/* ================================================================ fds */

bool fd_write_all(int fd, const void *data, size_t n) {
    const char *p = data;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

bool fd_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

bool fd_set_nonblock(int fd, bool on) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return false;
    flags = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, flags) == 0;
}

int pipe_nb(int fds[2]) {
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        fd_set_cloexec(fds[i]);
        fd_set_nonblock(fds[i], true);
    }
    return 0;
}

void pipe_drain(int fd) {
    char tmp[256];
    while (read(fd, tmp, sizeof(tmp)) > 0) {
    }
}

/* ================================================================ condvars */

void lf_cond_init(pthread_cond_t *cond) {
#if defined(__APPLE__)
    pthread_cond_init(cond, NULL);
#else
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
#endif
}

int lf_cond_timedwait_ms(pthread_cond_t *cond, pthread_mutex_t *mutex, int ms) {
    if (ms < 0) ms = 0;
#if defined(__APPLE__)
    struct timespec rel = { ms / 1000, (long)(ms % 1000) * 1000000L };
    return pthread_cond_timedwait_relative_np(cond, mutex, &rel);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(cond, mutex, &ts);
#endif
}
