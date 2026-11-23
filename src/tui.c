/*
 * tui.c - interactive dashboard.
 *
 *  ┌ title bar ─ version · status · uptime · theme ─────────────────────┐
 *  │ ➜ site URLs (local + LAN) · folder                                │
 *  │ ⇄ bound interfaces · feature tags                                 │
 *  │ ▲ bandwidth · connections · requests · bytes · status classes     │
 *  ├ column header ────────────────────────────────────────────────────┤
 *  │ request stream (scrollable)                      │ QR panel (opt) │
 *  └ footer ─ hotkeys / toast · LIVE|PAUSED|SCROLL pill ───────────────┘
 */
#include "platform.h"
#include "tui.h"
#include "log.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define MIN_COLS 50
#define MIN_ROWS 12

static const char ENTER_SEQ[] = "\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[H";
static const char LEAVE_SEQ[] = "\x1b[0m\x1b[?7h\x1b[?25h\x1b[?1049l";

static struct {
    bool           active;
    struct termios orig;
    bool           have_orig;
    int            rows, cols;

    Buf           *lines;      /* current frame, one per row */
    char         **prev;       /* previous frame */
    int            nlines;
    bool           full_redraw;
    Buf            out;

    bool           paused;
    bool           anchored;
    uint64_t       anchor;
    int            scroll;
    uint64_t       clear_seq;
    bool           help;
    int            qr_site;

    char           toast[200];
    Role           toast_role;
    int64_t        toast_until;

    uint64_t       last_bytes;
    int64_t        last_sample;
    double         rate;

    LogEvent      *evbuf;
    size_t         evcap;
} T = { .qr_site = -1 };

/* ================================================================ terminal */

static void query_size(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        T.cols = ws.ws_col;
        T.rows = ws.ws_row;
    } else {
        T.cols = 80;
        T.rows = 24;
    }
}

static bool raw_mode(void) {
    struct termios raw = T.orig;
    raw.c_iflag &= (tcflag_t) ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_lflag &= (tcflag_t) ~(ECHO | ICANON | IEXTEN); /* keep ISIG: ^C / ^Z still work */
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    return tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0;
}

bool tui_enter(void) {
    if (T.active) return true;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;
    if (tcgetattr(STDIN_FILENO, &T.orig) != 0) return false;
    T.have_orig = true;
    if (!raw_mode()) return false;
    fd_write_all(STDOUT_FILENO, ENTER_SEQ, sizeof(ENTER_SEQ) - 1);
    T.active = true;
    buf_init(&T.out);
    query_size();
    T.full_redraw = true;
    T.last_sample = time_mono_us();
    T.last_bytes = atomic_load(&g_stats.bytes_out);
    return true;
}

void tui_leave(void) {
    if (!T.active) return;
    fd_write_all(STDOUT_FILENO, LEAVE_SEQ, sizeof(LEAVE_SEQ) - 1);
    if (T.have_orig) tcsetattr(STDIN_FILENO, TCSAFLUSH, &T.orig);
    T.active = false;
    for (int i = 0; i < T.nlines; i++) {
        buf_free(&T.lines[i]);
        free(T.prev[i]);
    }
    free(T.lines);
    free(T.prev);
    T.lines = NULL;
    T.prev = NULL;
    T.nlines = 0;
    buf_free(&T.out);
    free(T.evbuf);
    T.evbuf = NULL;
    T.evcap = 0;
}

void tui_restore_signal_safe(void) {
    if (!T.active) return;
    ssize_t w = write(STDOUT_FILENO, LEAVE_SEQ, sizeof(LEAVE_SEQ) - 1);
    (void)w;
    if (T.have_orig) tcsetattr(STDIN_FILENO, TCSAFLUSH, &T.orig);
}

void tui_resume(void) {
    if (!T.active) return;
    raw_mode();
    fd_write_all(STDOUT_FILENO, ENTER_SEQ, sizeof(ENTER_SEQ) - 1);
    query_size();
    T.full_redraw = true;
}

bool tui_active(void) {
    return T.active;
}

void tui_on_resize(void) {
    query_size();
    T.full_redraw = true;
}

void tui_invalidate(void) {
    T.full_redraw = true;
}

void tui_toast(Role role, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(T.toast, sizeof(T.toast), fmt, ap);
    va_end(ap);
    for (char *p = T.toast; *p; p++) {
        if ((unsigned char)*p < 0x20) *p = ' ';
    }
    T.toast_role = role;
    T.toast_until = time_mono_us() + 3500000;
}

void tui_show_qr(int site) {
    T.qr_site = site;
    T.full_redraw = true;
}

/* ================================================================ line builder */

typedef struct {
    Buf *b;
    int  col;
    int  width;
} Ln;

static void ln_sty(Ln *l, const char *s) {
    if (*s) buf_puts(l->b, s);
}

/* Append visible text, truncating at the line width. */
static void ln_txt(Ln *l, const char *s) {
    int room = l->width - l->col;
    if (room <= 0) return;
    size_t w = utf8_width(s);
    if ((int)w <= room) {
        buf_puts(l->b, s);
        l->col += (int)w;
        return;
    }
    size_t bytes = utf8_prefix_bytes(s, (size_t)room);
    buf_append(l->b, s, bytes);
    l->col += room;
}

static void ln_pad(Ln *l, int n) {
    if (n > l->width - l->col) n = l->width - l->col;
    for (int i = 0; i < n; i++) buf_putc(l->b, ' ');
    if (n > 0) l->col += n;
}

/* Exactly `w` cells: truncate with an ellipsis, or pad (left/right). */
static void ln_fit(Ln *l, const char *s, int w, bool right) {
    if (w <= 0) return;
    int len = (int)utf8_width(s);
    if (len > w) {
        if (w == 1) {
            ln_txt(l, "…");
            return;
        }
        size_t bytes = utf8_prefix_bytes(s, (size_t)(w - 1));
        char tmp[1024];
        size_t n = LF_MIN(bytes, sizeof(tmp) - 4);
        memcpy(tmp, s, n);
        memcpy(tmp + n, "…", 4);
        ln_txt(l, tmp);
        return;
    }
    if (right) ln_pad(l, w - len);
    ln_txt(l, s);
    if (!right) ln_pad(l, w - len);
}

/* Truncate from the left (keeps the end of long paths visible). */
static void ln_fit_left(Ln *l, const char *s, int w) {
    int len = (int)utf8_width(s);
    if (len <= w) {
        ln_fit(l, s, w, false);
        return;
    }
    if (w <= 1) {
        ln_fit(l, "…", w, false);
        return;
    }
    size_t skip = utf8_prefix_bytes(s, (size_t)(len - (w - 1)));
    ln_txt(l, "…");
    ln_txt(l, s + skip);
}

static void ln_fill(Ln *l) {
    ln_pad(l, l->width - l->col);
}

/* ================================================================ styles */

static char g_base[64], g_bar[64];

static void build_styles(void) {
    snprintf(g_base, sizeof(g_base), "\x1b[0m%s%s", th_bg(R_BG), th_fg(R_TEXT));
    snprintf(g_bar, sizeof(g_bar), "\x1b[0m%s%s", th_bg(R_SURFACE), th_fg(R_TEXT));
    if (!theme_styled()) {
        g_base[0] = '\0';
        g_bar[0] = '\0';
    } else if (theme_is_mono()) {
        snprintf(g_bar, sizeof(g_bar), "\x1b[0m\x1b[7m");
    }
}

static const char *fg(Role r) {
    return th_fg(r);
}

static const char *bold(void) {
    return th_bold();
}

static const char *nobold(void) {
    return theme_styled() ? "\x1b[22m" : "";
}

/* A coloured "pill": dark text on a role background (reverse in mono). */
static void ln_pill(Ln *l, Role role, const char *text, const char *restore) {
    if (theme_is_mono()) {
        ln_sty(l, th_reverse());
        ln_sty(l, bold());
        ln_txt(l, text);
        ln_sty(l, "\x1b[27m");
        ln_sty(l, nobold());
    } else {
        ln_sty(l, th_bg(role));
        ln_sty(l, th_fg(R_BG));
        ln_sty(l, bold());
        ln_txt(l, text);
        ln_sty(l, restore);
    }
}

static Role status_role(int status) {
    if (status >= 500) return R_RED;
    if (status >= 400) return R_YELLOW;
    if (status >= 300) return R_CYAN;
    if (status >= 200) return R_GREEN;
    return R_MUTED;
}

static Role method_role(const char *m) {
    if (strcmp(m, "GET") == 0) return R_BLUE;
    if (strcmp(m, "HEAD") == 0) return R_CYAN;
    if (strcmp(m, "OPTIONS") == 0) return R_MUTED;
    return R_MAGENTA;
}

/* ================================================================ frame */

static void ensure_lines(void) {
    if (T.nlines == T.rows) return;
    for (int i = 0; i < T.nlines; i++) {
        buf_free(&T.lines[i]);
        free(T.prev[i]);
    }
    free(T.lines);
    free(T.prev);
    T.nlines = T.rows;
    T.lines = xcalloc((size_t)T.nlines, sizeof(Buf));
    T.prev = xcalloc((size_t)T.nlines, sizeof(char *));
    for (int i = 0; i < T.nlines; i++) buf_init(&T.lines[i]);
    T.full_redraw = true;
}

static Ln line_at(int row, const char *style) {
    Buf *b = &T.lines[row];
    buf_reset(b);
    buf_puts(b, style);
    Ln l = { b, 0, T.cols };
    return l;
}

static void line_end(Ln *l) {
    ln_fill(l);
    if (theme_styled()) buf_puts(l->b, "\x1b[0m");
}

static void flush_frame(void) {
    buf_reset(&T.out);
    buf_puts(&T.out, "\x1b[?2026h");
    if (T.full_redraw) {
        buf_puts(&T.out, g_base);
        buf_puts(&T.out, "\x1b[2J");
    }
    for (int y = 0; y < T.nlines; y++) {
        const char *cur = T.lines[y].data ? T.lines[y].data : "";
        if (!T.full_redraw && T.prev[y] && strcmp(T.prev[y], cur) == 0) continue;
        buf_printf(&T.out, "\x1b[%d;1H", y + 1);
        buf_puts(&T.out, cur);
        free(T.prev[y]);
        T.prev[y] = xstrdup(cur);
    }
    buf_puts(&T.out, "\x1b[?2026l");
    if (!T.out.oom) fd_write_all(STDOUT_FILENO, T.out.data, T.out.len);
    T.full_redraw = false;
}

/* ================================================================ sections */

static void render_title(int row, const AppView *v) {
    Ln l = line_at(row, g_bar);
    char up[32];
    fmt_uptime((time_mono_us() - v->start_us) / 1000000, up, sizeof(up));

    ln_sty(&l, fg(R_ACCENT));
    ln_sty(&l, bold());
    ln_txt(&l, " ◆ ");
    ln_sty(&l, fg(R_TEXT));
    ln_txt(&l, LOCALFS_NAME);
    ln_sty(&l, nobold());
    ln_sty(&l, fg(R_MUTED));
    ln_txt(&l, " v" LOCALFS_VERSION "   ");
    ln_sty(&l, fg(R_GREEN));
    ln_txt(&l, "● ");
    ln_sty(&l, fg(R_SUBTEXT));
    char status[64];
    snprintf(status, sizeof(status), "serving %zu site%s", v->nsites, v->nsites == 1 ? "" : "s");
    ln_txt(&l, status);

    char right[128];
    snprintf(right, sizeof(right), "uptime %s   theme %s ", up, theme_active_name());
    int rw = (int)utf8_width(right);
    if (l.col + rw + 2 <= l.width) {
        ln_pad(&l, l.width - l.col - rw);
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, "uptime ");
        ln_sty(&l, fg(R_TEXT));
        ln_txt(&l, up);
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, "   theme ");
        ln_sty(&l, fg(R_ACCENT));
        ln_txt(&l, theme_active_name());
        ln_txt(&l, " ");
    }
    line_end(&l);
}

static void render_site(int row, const AppView *v, size_t i) {
    const SiteView *s = &v->sites[i];
    Ln l = line_at(row, g_base);
    ln_txt(&l, "  ");
    if (v->nsites > 1) {
        char idx[32];
        snprintf(idx, sizeof(idx), "%zu ", i + 1);
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, idx);
    }
    ln_sty(&l, fg(R_ACCENT));
    ln_txt(&l, "➜  ");
    ln_sty(&l, fg(R_BLUE));
    ln_sty(&l, bold());
    ln_sty(&l, th_underline());
    ln_txt(&l, s->local_url);
    if (theme_styled()) ln_sty(&l, "\x1b[24m");
    ln_sty(&l, nobold());
    if (s->lan_url[0]) {
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, "   ⇢ ");
        ln_sty(&l, fg(R_CYAN));
        ln_txt(&l, s->lan_url);
    }
    char routes[32] = "";
    if (s->nroutes) snprintf(routes, sizeof(routes), "  +%zu route%s", s->nroutes, s->nroutes == 1 ? "" : "s");
    int room = l.width - l.col - 3 - (int)utf8_width(routes);
    if (room >= 8) {
        int fw = (int)utf8_width(s->folder);
        ln_txt(&l, "   ");
        ln_sty(&l, fg(R_SUBTEXT));
        ln_fit_left(&l, s->folder, LF_MIN(fw, room));
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, routes);
    }
    line_end(&l);
}

static void render_bind(int row, const AppView *v) {
    Ln l = line_at(row, g_base);
    ln_sty(&l, fg(R_MUTED));
    ln_txt(&l, "  ⇄  ");
    ln_sty(&l, fg(R_SUBTEXT));
    ln_txt(&l, v->bind);
    if (v->tags[0]) {
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, "   ⚑ ");
        ln_sty(&l, fg(R_MAGENTA));
        ln_txt(&l, v->tags);
    }
    if (v->watch_backend) {
        ln_sty(&l, fg(R_MUTED));
        ln_txt(&l, " (");
        ln_txt(&l, v->watch_backend);
        ln_txt(&l, ")");
    }
    line_end(&l);
}

static void stat_item(Ln *l, Role icon_role, const char *icon, const char *value, const char *label) {
    ln_sty(l, fg(icon_role));
    ln_txt(l, icon);
    ln_sty(l, fg(R_TEXT));
    ln_sty(l, bold());
    ln_txt(l, value);
    ln_sty(l, nobold());
    ln_sty(l, fg(R_MUTED));
    ln_txt(l, label);
}

static void render_stats(int row) {
    Ln l = line_at(row, g_base);
    int64_t now = time_mono_us();
    uint64_t bytes = atomic_load(&g_stats.bytes_out);
    double dt = (double)(now - T.last_sample) / 1e6;
    if (dt >= 0.5) {
        double inst = (double)(bytes - T.last_bytes) / dt;
        T.rate = T.rate * 0.35 + inst * 0.65;
        if (inst == 0 && T.rate < 1.0) T.rate = 0;
        T.last_bytes = bytes;
        T.last_sample = now;
    }

    char rate[32], conns[32], reqs[32], total[32], num[32];
    fmt_bytes((int64_t)T.rate, rate, sizeof(rate));
    strncat(rate, "/s", sizeof(rate) - strlen(rate) - 1);
    snprintf(conns, sizeof(conns), "%lld", (long long)atomic_load(&g_stats.active_conns));
    fmt_thousands(atomic_load(&g_stats.requests), reqs, sizeof(reqs));
    fmt_bytes((int64_t)bytes, total, sizeof(total));

    ln_txt(&l, "  ");
    stat_item(&l, R_GREEN, "▲ ", rate, "   ");
    stat_item(&l, R_BLUE, "● ", conns, " conns   ");
    stat_item(&l, R_ACCENT, "⇅ ", reqs, " requests   ");
    stat_item(&l, R_ORANGE, "Σ ", total, " sent   ");

    static const struct { const char *label; Role role; } cls[4] = {
        { "2xx ", R_GREEN }, { "3xx ", R_CYAN }, { "4xx ", R_YELLOW }, { "5xx ", R_RED }
    };
    uint64_t counts[4] = { atomic_load(&g_stats.s2xx), atomic_load(&g_stats.s3xx), atomic_load(&g_stats.s4xx),
                           atomic_load(&g_stats.s5xx) };
    for (int i = 0; i < 4; i++) {
        ln_sty(&l, fg(cls[i].role));
        ln_txt(&l, cls[i].label);
        fmt_thousands(counts[i], num, sizeof(num));
        ln_sty(&l, fg(R_SUBTEXT));
        ln_txt(&l, num);
        ln_txt(&l, "  ");
    }
    line_end(&l);
}

static void render_rule(int row) {
    Ln l = line_at(row, g_base);
    ln_sty(&l, fg(R_OVERLAY));
    for (int i = 0; i < l.width; i++) ln_txt(&l, "─");
    line_end(&l);
}

typedef struct {
    int  time_w;
    int  path_w;
    bool show_size;
    bool show_lat;
    bool show_site;
} Cols;

static Cols compute_cols(int w, bool multi) {
    Cols c;
    c.time_w = w >= 84 ? 12 : 8;
    c.show_site = multi;
    c.show_size = true;
    c.show_lat = true;
    int fixed = 2 + c.time_w + 2 + 5 + 2 + 7 + 1 + 2 + 9 + 2 + 9 + 1 + (multi ? 3 : 0);
    if (w - fixed < 16) {
        c.show_lat = false;
        fixed -= 11;
    }
    if (w - fixed < 12) {
        c.show_size = false;
        fixed -= 11;
    }
    c.path_w = LF_MAX(4, w - fixed);
    return c;
}

static void render_colhead(int row, const Cols *c, int w) {
    Ln l = line_at(row, g_base);
    l.width = w;
    ln_sty(&l, fg(R_MUTED));
    ln_txt(&l, "  ");
    ln_fit(&l, "TIME", c->time_w, false);
    ln_txt(&l, "  ");
    if (c->show_site) ln_txt(&l, "#  ");
    ln_fit(&l, "CODE", 5, false);
    ln_txt(&l, "  ");
    ln_fit(&l, "METHOD", 7, false);
    ln_txt(&l, " ");
    ln_fit(&l, "PATH", c->path_w, false);
    if (c->show_size) {
        ln_txt(&l, "  ");
        ln_fit(&l, "SIZE", 9, true);
    }
    if (c->show_lat) {
        ln_txt(&l, "  ");
        ln_fit(&l, "LATENCY", 9, true);
    }
    l.width = T.cols;
    line_end(&l);
}

static void render_event(Ln *l, const LogEvent *e, const Cols *c, int w) {
    int saved = l->width;
    l->width = w;
    char clock[24];
    fmt_clock_ms(e->wall_ms, clock, sizeof(clock));
    if (c->time_w < 12) clock[8] = '\0';

    ln_txt(l, "  ");
    ln_sty(l, fg(R_MUTED));
    ln_fit(l, clock, c->time_w, false);
    ln_txt(l, "  ");
    if (c->show_site) {
        char site[8];
        if (e->site >= 0) snprintf(site, sizeof(site), "%d", e->site + 1);
        else snprintf(site, sizeof(site), "·");
        ln_fit(l, site, 3, false);
    }

    if (e->kind == EV_REQUEST) {
        char code[16];
        snprintf(code, sizeof(code), " %3d ", e->status);
        ln_pill(l, status_role(e->status), code, g_base);
        ln_txt(l, "  ");
        ln_sty(l, fg(method_role(e->method)));
        ln_sty(l, bold());
        ln_fit(l, e->method, 7, false);
        ln_sty(l, nobold());
        ln_txt(l, " ");
        ln_sty(l, fg(e->status >= 400 ? R_SUBTEXT : R_TEXT));
        ln_fit_left(l, e->text, c->path_w);
        if (c->show_size) {
            char sz[24];
            if (e->bytes > 0) fmt_bytes(e->bytes, sz, sizeof(sz));
            else snprintf(sz, sizeof(sz), "—");
            ln_txt(l, "  ");
            ln_sty(l, fg(R_SUBTEXT));
            ln_fit(l, sz, 9, true);
        }
        if (c->show_lat) {
            char lat[24];
            fmt_latency(e->latency_us, lat, sizeof(lat));
            ln_txt(l, "  ");
            ln_sty(l, fg(e->latency_us >= 1000000 ? R_RED : e->latency_us >= 100000 ? R_YELLOW : R_MUTED));
            ln_fit(l, lat, 9, true);
        }
    } else {
        static const struct { const char *label; Role role; } kinds[] = {
            [EV_INFO] = { "info", R_BLUE },   [EV_SUCCESS] = { "ok", R_GREEN },
            [EV_WARN] = { "warn", R_YELLOW }, [EV_ERROR] = { "error", R_RED },
            [EV_RELOAD] = { "↻ live", R_ACCENT }, [EV_REQUEST] = { "", R_TEXT },
        };
        ln_sty(l, fg(kinds[e->kind].role));
        ln_sty(l, bold());
        ln_fit(l, kinds[e->kind].label, 7, false);
        ln_sty(l, nobold());
        ln_txt(l, " ");
        ln_sty(l, fg(e->kind == EV_ERROR ? R_RED : e->kind == EV_WARN ? R_YELLOW : R_SUBTEXT));
        ln_txt(l, e->text);
    }
    ln_sty(l, g_base);
    ln_pad(l, w - l->col);
    l->width = saved;
}

/* QR panel rows (computed per frame; cheap at ~30 modules). */
typedef struct {
    char **rows;
    int    nrows;
    int    width;   /* panel width incl. padding */
    int    height;  /* nrows + caption lines */
    const SiteView *site;
} QrPanel;

static void qr_panel_build(QrPanel *p, const AppView *v) {
    memset(p, 0, sizeof(*p));
    if (T.qr_site < 0 || (size_t)T.qr_site >= v->nsites) return;
    const SiteView *s = &v->sites[T.qr_site];
    if (!s->has_qr) return;
    p->site = s;
    p->nrows = qr_render(&s->qr, 2, !theme_is_mono() && theme_styled(), &p->rows);
    int qw = qr_render_width(&s->qr, 2);
    int uw = (int)utf8_width(s->lan_url);
    p->width = LF_MAX(qw, LF_MAX(uw, 26)) + 4;
    p->height = p->nrows + 3;
}

static void qr_panel_line(Ln *l, const QrPanel *p, int i) {
    int inner = p->width - 2;
    ln_sty(l, fg(R_OVERLAY));
    ln_txt(l, "│ ");
    if (i == 0) {
        ln_sty(l, fg(R_ACCENT));
        ln_sty(l, bold());
        ln_fit(l, "Scan to open on your phone", inner, false);
        ln_sty(l, nobold());
    } else if (i - 1 < p->nrows) {
        int qw = qr_render_width(&p->site->qr, 2);
        int left = (inner - qw) / 2;
        ln_pad(l, left);
        /* QR rows carry their own colour codes; count cells manually. */
        buf_puts(l->b, p->rows[i - 1]);
        l->col += qw;
        ln_sty(l, g_base);
        ln_pad(l, inner - left - qw);
    } else if (i == p->nrows + 1) {
        ln_sty(l, fg(R_CYAN));
        ln_fit(l, p->site->lan_url, inner, false);
    } else {
        ln_pad(l, inner);
    }
}

static void render_help(int top, int height, int w) {
    static const char *const lines[][2] = {
        { "o", "open site(s) in the default browser" },
        { "c", "clear the request stream" },
        { "r", "reload configuration (server.conf + flags)" },
        { "t", "cycle colour theme" },
        { "p", "pause / resume the request stream" },
        { "s", "show / cycle LAN QR codes" },
        { "↑ ↓  j k", "scroll one line" },
        { "PgUp PgDn", "scroll one page" },
        { "g G", "jump to oldest / newest" },
        { "^L", "redraw the screen" },
        { "?  Esc", "toggle / close this help" },
        { "q  ^C", "quit (graceful shutdown)" },
    };
    int n = (int)LF_ARRAY_LEN(lines);
    int box_w = LF_MIN(w - 4, 60);
    int start = top + LF_MAX(0, (height - n - 4) / 2);
    int left = LF_MAX(0, (w - box_w) / 2);

    for (int y = 0; y < height; y++) {
        Ln l = line_at(top + y, g_base);
        int i = top + y - start;
        if (i >= 0 && i < n + 4 && box_w > 20) {
            ln_pad(&l, left);
            ln_sty(&l, fg(R_OVERLAY));
            if (i == 0) {
                ln_txt(&l, "╭");
                for (int k = 0; k < box_w - 2; k++) ln_txt(&l, "─");
                ln_txt(&l, "╮");
            } else if (i == n + 3) {
                ln_txt(&l, "╰");
                for (int k = 0; k < box_w - 2; k++) ln_txt(&l, "─");
                ln_txt(&l, "╯");
            } else {
                ln_txt(&l, "│ ");
                if (i == 1) {
                    ln_sty(&l, fg(R_ACCENT));
                    ln_sty(&l, bold());
                    ln_fit(&l, "Keyboard shortcuts", box_w - 4, false);
                    ln_sty(&l, nobold());
                } else if (i == 2) {
                    ln_pad(&l, box_w - 4);
                } else {
                    ln_sty(&l, fg(R_ACCENT));
                    ln_sty(&l, bold());
                    ln_fit(&l, lines[i - 3][0], 12, false);
                    ln_sty(&l, nobold());
                    ln_sty(&l, fg(R_SUBTEXT));
                    ln_fit(&l, lines[i - 3][1], box_w - 16, false);
                }
                ln_sty(&l, fg(R_OVERLAY));
                ln_txt(&l, " │");
            }
        }
        line_end(&l);
    }
}

static void render_footer(int row, uint64_t pending) {
    Ln l = line_at(row, g_bar);
    char pill[48];
    Role pill_role;
    if (T.paused) {
        snprintf(pill, sizeof(pill), " ⏸ PAUSED%s ", "");
        if (pending) snprintf(pill, sizeof(pill), " ⏸ PAUSED +%llu ", (unsigned long long)pending);
        pill_role = R_YELLOW;
    } else if (T.anchored) {
        snprintf(pill, sizeof(pill), " ↑ SCROLL %d ", T.scroll);
        pill_role = R_BLUE;
    } else {
        snprintf(pill, sizeof(pill), " ● LIVE ");
        pill_role = R_GREEN;
    }
    int pw = (int)utf8_width(pill);
    int avail = l.width - pw - 1;

    Ln left = l;
    left.width = avail;
    if (T.toast[0] && time_mono_us() < T.toast_until) {
        ln_sty(&left, fg(T.toast_role));
        ln_sty(&left, bold());
        ln_txt(&left, " ● ");
        ln_sty(&left, nobold());
        ln_sty(&left, fg(R_TEXT));
        ln_txt(&left, T.toast);
    } else {
        static const char *const keys[][2] = {
            { "o", "open" }, { "c", "clear" }, { "r", "reload" }, { "t", "theme" },
            { "p", "pause" }, { "s", "qr" }, { "?", "help" }, { "q", "quit" },
        };
        ln_txt(&left, " ");
        for (size_t i = 0; i < LF_ARRAY_LEN(keys); i++) {
            int need = (int)(utf8_width(keys[i][0]) + utf8_width(keys[i][1])) + 3;
            if (left.col + need > left.width) break;
            ln_sty(&left, fg(R_ACCENT));
            ln_sty(&left, bold());
            ln_txt(&left, keys[i][0]);
            ln_sty(&left, nobold());
            ln_sty(&left, fg(R_SUBTEXT));
            ln_txt(&left, " ");
            ln_txt(&left, keys[i][1]);
            ln_txt(&left, "  ");
        }
    }
    l.col = left.col;
    ln_pad(&l, avail - l.col);
    ln_pill(&l, pill_role, pill, g_bar);
    line_end(&l);
}

static void render_too_small(void) {
    for (int y = 0; y < T.rows; y++) {
        Ln l = line_at(y, g_base);
        if (y == T.rows / 2) {
            char msg[128];
            snprintf(msg, sizeof(msg), "terminal too small (%dx%d) — need %dx%d", T.cols, T.rows, MIN_COLS, MIN_ROWS);
            int mw = (int)utf8_width(msg);
            ln_pad(&l, LF_MAX(0, (T.cols - mw) / 2));
            ln_sty(&l, fg(R_YELLOW));
            ln_txt(&l, msg);
        }
        line_end(&l);
    }
}

void tui_render(const AppView *v) {
    if (!T.active) return;
    build_styles();
    ensure_lines();

    if (T.cols < MIN_COLS || T.rows < MIN_ROWS) {
        render_too_small();
        flush_frame();
        return;
    }

    int row = 0;
    render_title(row++, v);
    size_t max_sites = (size_t)LF_MAX(1, LF_MIN((int)v->nsites, T.rows / 4));
    for (size_t i = 0; i < v->nsites && i < max_sites; i++) render_site(row++, v, i);
    render_bind(row++, v);
    render_stats(row++);
    render_rule(row++);

    int log_top = row + 1;
    int log_h = T.rows - log_top - 1;
    int footer = T.rows - 1;

    QrPanel qp;
    qr_panel_build(&qp, v);
    int log_w = T.cols;
    bool show_qr = qp.site && log_h >= qp.height && T.cols - qp.width >= 60;
    if (show_qr) log_w = T.cols - qp.width;

    Cols cols = compute_cols(log_w, v->nsites > 1);
    render_colhead(row, &cols, log_w);

    /* --- event window */
    uint64_t latest = log_latest_seq();
    uint64_t oldest = LF_MAX(log_oldest_seq(), T.clear_seq + 1);
    if (!T.anchored) T.anchor = latest;
    uint64_t available = latest >= oldest ? T.anchor - oldest + 1 : 0;
    if (T.anchor < oldest) available = 0;
    int max_scroll = available > (uint64_t)log_h ? (int)(available - (uint64_t)log_h) : 0;
    if (T.scroll > max_scroll) T.scroll = max_scroll;
    if (T.scroll < 0) T.scroll = 0;
    if (!T.paused && T.scroll == 0) T.anchored = false;

    uint64_t view_end = T.anchor >= (uint64_t)T.scroll ? T.anchor - (uint64_t)T.scroll : 0;
    uint64_t view_start = view_end >= (uint64_t)log_h ? view_end - (uint64_t)log_h + 1 : 1;
    if (view_start < oldest) view_start = oldest;

    if (T.evcap < (size_t)log_h) {
        T.evcap = (size_t)log_h;
        T.evbuf = xrealloc(T.evbuf, T.evcap * sizeof(LogEvent));
    }
    size_t nev = (available && view_end >= view_start) ? log_copy(view_start, view_end, T.evbuf, (size_t)log_h) : 0;

    if (T.help) {
        render_help(log_top, log_h, T.cols);
    } else {
        for (int y = 0; y < log_h; y++) {
            Ln l = line_at(log_top + y, g_base);
            /* Bottom-align events so the newest sits just above the footer. */
            int idx = y - (log_h - (int)nev);
            if (idx >= 0 && (size_t)idx < nev) {
                render_event(&l, &T.evbuf[idx], &cols, log_w);
            } else if (nev == 0 && y == log_h / 2) {
                const char *msg = "Waiting for requests…";
                int mw = (int)utf8_width(msg) + (int)utf8_width(v->sites[0].local_url) + 6;
                ln_pad(&l, LF_MAX(2, (log_w - mw) / 2));
                ln_sty(&l, fg(R_MUTED));
                ln_txt(&l, msg);
                ln_txt(&l, "  open ");
                ln_sty(&l, fg(R_BLUE));
                ln_txt(&l, v->sites[0].local_url);
                ln_sty(&l, g_base);
                ln_pad(&l, log_w - l.col);
            } else {
                ln_pad(&l, log_w);
            }
            if (show_qr) {
                if (y < qp.height) qr_panel_line(&l, &qp, y);
            }
            line_end(&l);
        }
    }
    qr_free_rows(qp.rows, qp.nrows);

    uint64_t pending = T.paused && latest > T.anchor ? latest - T.anchor : 0;
    render_footer(footer, pending);
    flush_frame();
}

/* ================================================================ input */

static void set_anchor(void) {
    if (!T.anchored) {
        T.anchor = log_latest_seq();
        T.anchored = true;
    }
}

static void scroll_by(int delta) {
    if (delta > 0) set_anchor();
    if (delta > (1 << 29) - T.scroll) delta = (1 << 29) - T.scroll;
    T.scroll += delta;
    if (T.scroll <= 0) {
        T.scroll = 0;
        if (!T.paused) T.anchored = false;
    }
}

static int page_size(void) {
    return LF_MAX(1, T.rows - 10);
}

TuiAction tui_read_input(const AppView *v) {
    unsigned char buf[64];
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n <= 0) return TUI_NONE;

    TuiAction act = TUI_NONE;
    for (ssize_t i = 0; i < n; i++) {
        unsigned char ch = buf[i];
        if (ch == 0x1b) {
            if (i + 2 < n && (buf[i + 1] == '[' || buf[i + 1] == 'O')) {
                unsigned char k = buf[i + 2];
                i += 2;
                if (k == 'A') scroll_by(1);
                else if (k == 'B') scroll_by(-1);
                else if (k == 'H') scroll_by(1 << 30);
                else if (k == 'F') scroll_by(-(1 << 30));
                else if (k >= '0' && k <= '9') {
                    if (i + 1 < n && buf[i + 1] == '~') {
                        i++;
                        if (k == '5') scroll_by(page_size());
                        else if (k == '6') scroll_by(-page_size());
                        else if (k == '1' || k == '7') scroll_by(1 << 30);
                        else if (k == '4' || k == '8') scroll_by(-(1 << 30));
                    } else {
                        /* Skip unknown CSI sequence parameters. */
                        while (i + 1 < n && !(buf[i + 1] >= 0x40 && buf[i + 1] <= 0x7e)) i++;
                        if (i + 1 < n) i++;
                    }
                }
            } else {
                T.help = false; /* bare Esc */
            }
            continue;
        }
        switch (ch) {
            case 'q': case 'Q':
                return TUI_QUIT;
            case 'o': case 'O':
                act = TUI_OPEN;
                break;
            case 'r': case 'R':
                act = TUI_RELOAD;
                break;
            case 't': case 'T':
                act = TUI_THEME;
                break;
            case 'c': case 'C':
                T.clear_seq = log_latest_seq();
                T.scroll = 0;
                if (T.paused) T.anchor = T.clear_seq;
                else T.anchored = false;
                tui_toast(R_BLUE, "request stream cleared");
                break;
            case 'p': case 'P': case ' ':
                T.paused = !T.paused;
                if (T.paused) {
                    set_anchor();
                } else {
                    T.scroll = 0;
                    T.anchored = false;
                }
                break;
            case 's': case 'S': {
                size_t start = T.qr_site < 0 ? 0 : (size_t)T.qr_site + 1;
                int next = -1;
                for (size_t k = start; k < v->nsites; k++) {
                    if (v->sites[k].has_qr) {
                        next = (int)k;
                        break;
                    }
                }
                if (next < 0 && T.qr_site < 0) {
                    tui_toast(R_YELLOW, v->wildcard ? "no LAN address found for a QR code"
                                                    : "QR codes need a LAN bind: restart with --host 0.0.0.0");
                }
                T.qr_site = next;
                T.full_redraw = true;
                break;
            }
            case '?': case 'h':
                T.help = !T.help;
                break;
            case 'k':
                scroll_by(1);
                break;
            case 'j':
                scroll_by(-1);
                break;
            case 'g':
                scroll_by(1 << 30);
                break;
            case 'G':
                scroll_by(-(1 << 30));
                break;
            case 0x0c: /* ^L */
                tui_on_resize();
                break;
            default:
                break;
        }
    }
    return act;
}
