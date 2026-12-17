/*
 * localfs - zero-dependency local HTTP static file server with a TUI.
 *
 * main.c wires the modules together:
 *   config  -> parse flags + server.conf, validate
 *   server  -> bind listeners, accept, worker threads
 *   watch   -> file changes -> live-reload hub
 *   tui/cli -> drain the event log on the main thread and draw it
 *
 * All signal handling funnels through a self-pipe so the main loop is the
 * only place that reacts to SIGINT/SIGTERM/SIGHUP/SIGWINCH/SIGCONT.
 */
#include "platform.h"
#include "config.h"
#include "log.h"
#include "qr.h"
#include "server.h"
#include "theme.h"
#include "tui.h"
#include "utils.h"
#include "watch.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define LOG_CAPACITY  4096
#define FRAME_US      33000   /* ~30 fps cap for TUI redraws */
#define TICK_MS       250

typedef struct {
    int      argc;
    char   **argv;
    Config  *cfg;
    AppView  view;
    bool     tui;
    bool     styled;
    ColorMode color_mode;
    int64_t  start_us;
    uint64_t printed_seq;
} App;

static int g_sigpipe[2] = { -1, -1 };
static volatile sig_atomic_t g_term_count = 0;

/* ================================================================ signals */

static void on_signal(int sig) {
    int saved = errno;
    char c = '?';
    switch (sig) {
        case SIGINT:
        case SIGTERM:
            c = 'T';
            if (++g_term_count >= 2) {
                tui_restore_signal_safe();
                _exit(130);
            }
            break;
        case SIGHUP: c = 'H'; break;
        case SIGWINCH: c = 'W'; break;
        default: break;
    }
    if (g_sigpipe[1] >= 0) {
        ssize_t w = write(g_sigpipe[1], &c, 1);
        (void)w;
    }
    errno = saved;
}

static void on_tstp(int sig) {
    (void)sig;
    int saved = errno;
    tui_restore_signal_safe();
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
    errno = saved;
}

static void on_cont(int sig) {
    (void)sig;
    int saved = errno;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_tstp;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTSTP, &sa, NULL);
    if (g_sigpipe[1] >= 0) {
        char c = 'C';
        ssize_t w = write(g_sigpipe[1], &c, 1);
        (void)w;
    }
    errno = saved;
}

static void on_crash(int sig) {
    tui_restore_signal_safe();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install(int sig, void (*fn)(int), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
}

static void install_signals(bool tui) {
    signal(SIGPIPE, SIG_IGN);
    install(SIGINT, on_signal, 0);
    install(SIGTERM, on_signal, 0);
    install(SIGHUP, on_signal, SA_RESTART);
    install(SIGWINCH, on_signal, SA_RESTART);
    if (tui) {
        install(SIGTSTP, on_tstp, SA_RESTART);
        install(SIGCONT, on_cont, SA_RESTART);
        install(SIGSEGV, on_crash, SA_RESETHAND);
        install(SIGBUS, on_crash, SA_RESETHAND);
        install(SIGABRT, on_crash, SA_RESETHAND);
        install(SIGFPE, on_crash, SA_RESETHAND);
        install(SIGILL, on_crash, SA_RESETHAND);
    }
}

/* ================================================================ network view */

typedef struct {
    char name[IF_NAMESIZE + 1];
    char ip[INET_ADDRSTRLEN];
    int  rank;
} Iface;

static int iface_rank(const char *name) {
    static const char *const good[] = { "en", "eth", "wl" };
    static const char *const bad[] = { "utun", "bridge", "docker", "veth", "vmnet", "awdl", "llw",
                                       "br-", "virbr", "anpi", "ap", "gif", "stf", "tun", "tap" };
    for (size_t i = 0; i < LF_ARRAY_LEN(bad); i++) {
        if (str_starts_with(name, bad[i])) return 3;
    }
    for (size_t i = 0; i < LF_ARRAY_LEN(good); i++) {
        if (str_starts_with(name, good[i])) return strcmp(name, "en0") == 0 ? 0 : 1;
    }
    return 2;
}

static size_t list_ifaces(Iface *out, size_t max) {
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0) return 0;
    size_t n = 0;
    for (struct ifaddrs *it = ifs; it && n < max; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)it->ifa_addr;
        Iface *f = &out[n];
        str_copy(f->name, sizeof(f->name), it->ifa_name);
        inet_ntop(AF_INET, &sin->sin_addr, f->ip, sizeof(f->ip));
        if (str_starts_with(f->ip, "169.254.")) continue; /* link-local */
        f->rank = iface_rank(f->name);
        n++;
    }
    freeifaddrs(ifs);
    /* Stable insertion sort by rank. */
    for (size_t i = 1; i < n; i++) {
        Iface t = out[i];
        size_t j = i;
        while (j > 0 && out[j - 1].rank > t.rank) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = t;
    }
    return n;
}

static bool host_is_lan_ipv4(const char *host) {
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) != 1) return false;
    uint32_t v = ntohl(a.s_addr);
    return (v >> 24) != 127 && v != 0;
}

static void view_free(AppView *v) {
    for (size_t i = 0; i < v->nsites; i++) {
        if (v->sites[i].has_qr) qr_free(&v->sites[i].qr);
    }
    free(v->sites);
    memset(v, 0, sizeof(*v));
}

static void view_build(App *app) {
    int64_t start = app->start_us;
    view_free(&app->view);
    AppView *v = &app->view;
    const Config *cfg = app->cfg;
    v->start_us = start;
    v->wildcard = cfg->wildcard;
    v->nsites = cfg->nsites;
    v->sites = xcalloc(cfg->nsites ? cfg->nsites : 1, sizeof(SiteView));

    Iface ifs[16];
    size_t nifs = cfg->wildcard ? list_ifaces(ifs, LF_ARRAY_LEN(ifs)) : 0;
    const char *lan_ip = NULL;
    if (cfg->wildcard && nifs > 0 && ifs[0].rank < 3) lan_ip = ifs[0].ip;
    else if (host_is_lan_ipv4(cfg->host)) lan_ip = cfg->host;

    char dhost[128];
    config_display_host(cfg, dhost, sizeof(dhost));
    for (size_t i = 0; i < cfg->nsites; i++) {
        SiteView *s = &v->sites[i];
        snprintf(s->local_url, sizeof(s->local_url), "http://%s:%d/", dhost, cfg->sites[i].port);
        if (lan_ip) snprintf(s->lan_url, sizeof(s->lan_url), "http://%s:%d/", lan_ip, cfg->sites[i].port);
        path_display(cfg->sites[i].root_real, s->folder, sizeof(s->folder));
        s->nroutes = cfg->sites[i].nroutes;
        s->has_qr = s->lan_url[0] && qr_encode(s->lan_url, QR_ECC_MEDIUM, -1, &s->qr);
    }

    size_t o = 0;
    if (cfg->wildcard) {
        o += (size_t)snprintf(v->bind + o, sizeof(v->bind) - o, "%s (all interfaces)", cfg->host);
        for (size_t i = 0; i < nifs && o < sizeof(v->bind); i++) {
            o += (size_t)snprintf(v->bind + o, sizeof(v->bind) - o, " · %s %s", ifs[i].name, ifs[i].ip);
        }
    } else {
        snprintf(v->bind, sizeof(v->bind), "%s%s", cfg->host,
                 host_is_lan_ipv4(cfg->host) ? "" : " (this machine only)");
    }
    config_feature_tags(cfg, v->tags, sizeof(v->tags));
    v->watch_backend = cfg->watch ? watch_backend() : NULL;
}

/* ================================================================ browser */

static void open_url(const char *url) {
#if defined(__APPLE__)
    const char *cmd = "open";
#else
    const char *cmd = "xdg-open";
#endif
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    char *argv[] = { (char *)cmd, (char *)url, NULL };
    pid_t pid;
    int rc = posix_spawnp(&pid, cmd, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) log_event(EV_WARN, -1, "could not launch '%s': %s", cmd, strerror(rc));
    else log_event(EV_INFO, -1, "opened %s in your browser", url);
}

static void open_all(const App *app) {
    for (size_t i = 0; i < app->view.nsites; i++) open_url(app->view.sites[i].local_url);
}

/* ================================================================ CLI output */

static void print_qr(const SiteView *s, const char *indent) {
    char **rows;
    int n = qr_render(&s->qr, 2, theme_styled() && !theme_is_mono(), &rows);
    for (int i = 0; i < n; i++) printf("%s%s\n", indent, rows[i]);
    qr_free_rows(rows, n);
}

static void print_banner(const App *app, int64_t ready_us) {
    const Config *cfg = app->cfg;
    const AppView *v = &app->view;
    printf("\n  %s%s◆ %s%s%s v%s%s  %sready in %lld ms%s\n\n", th_fg(R_ACCENT), th_bold(), th_fg(R_TEXT),
           LOCALFS_NAME, th_reset(), LOCALFS_VERSION, th_reset(), th_fg(R_MUTED),
           (long long)(ready_us / 1000), th_reset());

    for (size_t i = 0; i < v->nsites; i++) {
        const SiteView *s = &v->sites[i];
        char idx[32] = "";
        if (v->nsites > 1) snprintf(idx, sizeof(idx), "[%zu] ", i + 1);
        printf("  %s➜%s  %s%sLocal:%s    %s%s%s%s   %s%s%s\n", th_fg(R_ACCENT), th_reset(), th_fg(R_MUTED), idx,
               th_reset(), th_fg(R_BLUE), th_bold(), s->local_url, th_reset(), th_fg(R_SUBTEXT), s->folder,
               th_reset());
        if (s->lan_url[0]) {
            printf("  %s➜%s  %s%sNetwork:%s  %s%s%s\n", th_fg(R_ACCENT), th_reset(), th_fg(R_MUTED), idx, th_reset(),
                   th_fg(R_CYAN), s->lan_url, th_reset());
        }
        for (size_t r = 0; r < cfg->sites[i].nroutes; r++) {
            printf("     %sroute%s    %s → %s\n", th_fg(R_MUTED), th_reset(), cfg->sites[i].routes[r].mount,
                   cfg->sites[i].routes[r].source_real);
        }
    }
    printf("  %s⇄  bind%s     %s\n", th_fg(R_MUTED), th_reset(), v->bind);
    if (v->tags[0]) printf("  %s⚑  enabled%s  %s%s%s\n", th_fg(R_MUTED), th_reset(), th_fg(R_MAGENTA), v->tags, th_reset());

    if (cfg->qr) {
        bool any = false;
        for (size_t i = 0; i < v->nsites; i++) {
            if (!v->sites[i].has_qr) continue;
            printf("\n  %sScan to open %s on your phone:%s\n\n", th_fg(R_ACCENT), v->sites[i].lan_url, th_reset());
            print_qr(&v->sites[i], "    ");
            any = true;
        }
        if (!any) {
            printf("\n  %s! --qr: %s%s\n", th_fg(R_YELLOW),
                   cfg->wildcard ? "no LAN interface address found"
                                 : "not reachable from other devices; bind with --host 0.0.0.0",
                   th_reset());
        }
    }
    printf("\n  %spress Ctrl+C to stop%s\n\n", th_fg(R_MUTED), th_reset());
    fflush(stdout);
}

static void print_event(const App *app, const LogEvent *e) {
    const Config *cfg = app->cfg;
    if (cfg->quiet) {
        if (e->kind == EV_ERROR || e->kind == EV_WARN) {
            fprintf(stderr, "%s: %s\n", e->kind == EV_ERROR ? "error" : "warning", e->text);
        }
        return;
    }
    char clock[24];
    fmt_clock_ms(e->wall_ms, clock, sizeof(clock));
    char site[16] = "";
    if (app->view.nsites > 1) {
        if (e->site >= 0) snprintf(site, sizeof(site), "[%d] ", e->site + 1);
        else snprintf(site, sizeof(site), "[·] ");
    }

    if (e->kind != EV_REQUEST) {
        static const char *const labels[] = { "", "info", "ok", "warn", "error", "↻ live" };
        static const Role roles[] = { R_TEXT, R_BLUE, R_GREEN, R_YELLOW, R_RED, R_ACCENT };
        FILE *out = e->kind == EV_ERROR ? stderr : stdout;
        fprintf(out, "  %s%s %s%s%s%-7s%s %s\n", th_fg(R_MUTED), clock, site, th_fg(roles[e->kind]), th_bold(),
                labels[e->kind], th_reset(), e->text);
        return;
    }

    char size[24], lat[24];
    if (e->bytes > 0) fmt_bytes(e->bytes, size, sizeof(size));
    else snprintf(size, sizeof(size), "-");
    fmt_latency(e->latency_us, lat, sizeof(lat));

    Role sr = e->status >= 500 ? R_RED : e->status >= 400 ? R_YELLOW : e->status >= 300 ? R_CYAN : R_GREEN;
    if (!theme_styled()) {
        printf("%s %s%d %-7s %s %s %s%s%s\n", clock, site, e->status, e->method, e->text, size, lat,
               cfg->verbose ? " " : "", cfg->verbose ? e->client : "");
        return;
    }
    const char *badge_on = theme_is_mono() ? "\x1b[7m\x1b[1m" : th_bg(sr);
    printf("  %s%s%s %s%s%s %3d %s %s%s%-7s%s %-40s %s%9s  %9s%s%s%s%s\n", th_fg(R_MUTED), clock, th_reset(), site,
           badge_on, theme_is_mono() ? "" : th_fg(R_BG), e->status, th_reset(), th_fg(R_BLUE), th_bold(), e->method,
           th_reset(), e->text, th_fg(R_MUTED), size, lat, cfg->verbose ? "  " : "", th_fg(R_SUBTEXT),
           cfg->verbose ? e->client : "", th_reset());
}

static void drain_cli(App *app) {
    uint64_t latest = log_latest_seq();
    uint64_t oldest = log_oldest_seq();
    if (app->printed_seq + 1 < oldest && latest >= oldest) {
        if (!app->cfg->quiet) {
            printf("  %s… %llu log lines skipped (output too slow)%s\n", th_fg(R_YELLOW),
                   (unsigned long long)(oldest - app->printed_seq - 1), th_reset());
        }
        app->printed_seq = oldest - 1;
    }
    LogEvent batch[128];
    while (app->printed_seq < latest) {
        size_t n = log_copy(app->printed_seq + 1, latest, batch, LF_ARRAY_LEN(batch));
        if (n == 0) break;
        for (size_t i = 0; i < n; i++) print_event(app, &batch[i]);
        app->printed_seq = batch[n - 1].seq;
    }
    fflush(stdout);
}

/* ================================================================ --list */

static int print_list(const Config *cfg) {
    char tags[160];
    config_feature_tags(cfg, tags, sizeof(tags));
    printf("%s %s — resolved configuration\n\n", LOCALFS_NAME, LOCALFS_VERSION);
    printf("  config    %s\n", cfg->config_path ? cfg->config_path : "(none)");
    printf("  host      %s%s\n", cfg->host, cfg->wildcard ? " (all interfaces)" : "");
    printf("  theme     %s\n", theme_get(cfg->theme_id)->name);
    printf("  features  %s\n", tags[0] ? tags : "(none)");
    printf("  auth      %s\n", cfg->auth ? "basic (enabled)" : "off");
    for (size_t i = 0; i < cfg->nheaders; i++) {
        printf("  header    %s: %s\n", cfg->headers[i].name, cfg->headers[i].value);
    }
    char dhost[128];
    config_display_host(cfg, dhost, sizeof(dhost));
    for (size_t i = 0; i < cfg->nsites; i++) {
        const Site *s = &cfg->sites[i];
        bool free_port = server_port_available(cfg, s->port);
        printf("\n  [%zu] http://%s:%d/  %s\n", i + 1, dhost, s->port, free_port ? "available" : "BUSY");
        printf("      folder  %s\n", s->root_real);
        for (size_t r = 0; r < s->nroutes; r++) {
            printf("      route   %s → %s\n", s->routes[r].mount, s->routes[r].source_real);
        }
    }
    return 0;
}

/* ================================================================ theme */

static void apply_theme(App *app, int id) {
    theme_activate(id, app->styled ? app->color_mode : COLOR_MODE_NONE);
}

static int initial_theme(const Config *cfg) {
    const char *nc = getenv("NO_COLOR");
    if (cfg->no_color || (nc && *nc && !cfg->theme_set)) return theme_mono_id();
    return cfg->theme_id;
}

/* ================================================================ reload */

static void log_multiline(EventKind kind, const char *msg) {
    char tmp[2048];
    str_copy(tmp, sizeof(tmp), msg);
    char *save = NULL;
    for (char *line = strtok_r(tmp, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        log_event(kind, -1, "%s", line);
    }
}

static void do_reload(App *app) {
    char err[2048] = "";
    Config *nc = NULL;
    CfgStatus st = config_from_args(app->argc, app->argv, &nc, err, sizeof(err));
    bool ok = st == CFG_OK && config_validate(nc, err, sizeof(err)) && server_reconfigure(nc, err, sizeof(err));
    if (!ok) {
        if (nc) config_release(nc);
        log_multiline(EV_ERROR, err[0] ? err : "configuration reload failed");
        if (app->tui) {
            char first[200];
            str_copy(first, sizeof(first), err);
            char *nl = strchr(first, '\n');
            if (nl) *nl = '\0';
            tui_toast(R_RED, "reload failed: %s", first);
        }
        return;
    }

    watch_stop();
    if (nc->watch) {
        char werr[256];
        if (!watch_start(nc, werr, sizeof(werr))) log_event(EV_ERROR, -1, "%s", werr);
    }
    Config *old = app->cfg;
    app->cfg = nc;
    if (nc->theme_set && !nc->no_color) apply_theme(app, nc->theme_id);
    view_build(app);
    config_release(old);

    log_event(EV_SUCCESS, -1, "configuration reloaded%s%s", nc->config_path ? " from " : "",
              nc->config_path ? nc->config_path : "");
    if (app->tui) {
        tui_invalidate();
        tui_toast(R_GREEN, "configuration reloaded");
    }
}

/* ================================================================ main loop */

static void reap_children(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
}

static void run(App *app) {
    int64_t last_render = 0;
    bool dirty = true;

    for (;;) {
        /*
         * select(), not poll(): macOS poll(2) does not support character
         * devices, and stdin is a TTY here. All fds are tiny (created at
         * startup), so FD_SETSIZE is never a concern.
         */
        int sfd = g_sigpipe[0], lfd = log_notify_fd(), ifd = app->tui ? STDIN_FILENO : -1;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        int maxfd = sfd;
        if (lfd >= 0) {
            FD_SET(lfd, &rfds);
            maxfd = LF_MAX(maxfd, lfd);
        }
        if (ifd >= 0) {
            FD_SET(ifd, &rfds);
            maxfd = LF_MAX(maxfd, ifd);
        }

        int timeout_ms = app->tui ? TICK_MS : 1000;
        if (app->tui && dirty) {
            int64_t wait = FRAME_US - (time_mono_us() - last_render);
            timeout_ms = wait > 0 ? (int)(wait / 1000) + 1 : 0;
        }
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };

        int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno != EINTR) break;
            FD_ZERO(&rfds);
        }

        bool quit = false;
        if (rc > 0 && FD_ISSET(sfd, &rfds)) {
            char sig[32];
            ssize_t n;
            while ((n = read(sfd, sig, sizeof(sig))) > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    if (sig[i] == 'T') quit = true;
                    else if (sig[i] == 'H') do_reload(app);
                    else if (sig[i] == 'W' && app->tui) tui_on_resize();
                    else if (sig[i] == 'C' && app->tui) tui_resume();
                }
            }
            dirty = true;
        }
        if (rc > 0 && lfd >= 0 && FD_ISSET(lfd, &rfds)) {
            log_notify_ack();
            dirty = true;
        }
        if (rc > 0 && ifd >= 0 && FD_ISSET(ifd, &rfds)) {
            switch (tui_read_input(&app->view)) {
                case TUI_QUIT: quit = true; break;
                case TUI_OPEN: open_all(app); break;
                case TUI_RELOAD: do_reload(app); break;
                case TUI_THEME: {
                    int next = (theme_active_id() + 1) % theme_count();
                    apply_theme(app, next);
                    tui_invalidate();
                    tui_toast(R_ACCENT, "theme → %s", theme_get(next)->label);
                    break;
                }
                default: break;
            }
            dirty = true;
        }
        reap_children();
        if (quit) break;

        if (app->tui) {
            int64_t now = time_mono_us();
            if (now - last_render >= FRAME_US) {
                tui_render(&app->view);
                last_render = now;
                dirty = false;
            }
        } else if (dirty) {
            drain_cli(app);
            dirty = false;
        }
    }
}

int main(int argc, char **argv) {
    App app;
    memset(&app, 0, sizeof(app));
    app.argc = argc;
    app.argv = argv;
    app.start_us = time_mono_us();

    char err[2048] = "";
    CfgStatus st = config_from_args(argc, argv, &app.cfg, err, sizeof(err));
    if (st == CFG_EXIT_SUCCESS) return 0;

    bool out_tty = isatty(STDOUT_FILENO);
    app.styled = out_tty;
    app.color_mode = theme_detect_mode(out_tty);
    theme_activate(theme_default_id(), isatty(STDERR_FILENO) ? app.color_mode : COLOR_MODE_NONE);

    if (st != CFG_OK) {
        fprintf(stderr, "%s%serror:%s %s\n", th_fg(R_RED), th_bold(), th_reset(), err);
        return 2;
    }
    apply_theme(&app, initial_theme(app.cfg));

    if (!config_validate(app.cfg, err, sizeof(err))) {
        fprintf(stderr, "%s%serror:%s %s\n", th_fg(R_RED), th_bold(), th_reset(), err);
        config_release(app.cfg);
        return 1;
    }
    if (app.cfg->list_only) {
        int rc = print_list(app.cfg);
        config_release(app.cfg);
        return rc;
    }

    if (pipe_nb(g_sigpipe) != 0) {
        fprintf(stderr, "error: pipe(): %s\n", strerror(errno));
        return 1;
    }
    app.tui = !app.cfg->no_tui && !app.cfg->quiet && out_tty && isatty(STDIN_FILENO);
    install_signals(app.tui);

    log_init(LOG_CAPACITY);
    server_init();
    if (!server_start(app.cfg, err, sizeof(err))) {
        fprintf(stderr, "%s%serror:%s %s\n", th_fg(R_RED), th_bold(), th_reset(), err);
        log_shutdown();
        config_release(app.cfg);
        return 1;
    }
    if (app.cfg->watch) {
        char werr[256];
        if (!watch_start(app.cfg, werr, sizeof(werr))) {
            fprintf(stderr, "%swarning:%s %s\n", th_fg(R_YELLOW), th_reset(), werr);
        }
    }
    view_build(&app);
    int64_t ready = time_mono_us() - app.start_us;

    if (app.tui && !tui_enter()) app.tui = false;
    if (app.tui) {
        if (app.cfg->qr) {
            int first = -1;
            for (size_t i = 0; i < app.view.nsites && first < 0; i++) {
                if (app.view.sites[i].has_qr) first = (int)i;
            }
            tui_show_qr(first);
            if (first < 0) tui_toast(R_YELLOW, "--qr needs a LAN bind (--host 0.0.0.0)");
        }
        log_event(EV_SUCCESS, -1, "ready in %lld ms · press ? for shortcuts", (long long)(ready / 1000));
        tui_render(&app.view);
    } else {
        if (!app.cfg->quiet) print_banner(&app, ready);
        app.printed_seq = log_latest_seq();
    }

    if (app.cfg->open_browser) open_all(&app);

    run(&app);

    uint64_t reqs = atomic_load(&g_stats.requests);
    uint64_t bytes = atomic_load(&g_stats.bytes_out);
    if (app.tui) tui_leave();
    else if (!app.cfg->quiet) drain_cli(&app);

    if (!app.cfg->quiet) {
        printf("%s  ◆ stopping…%s\n", th_fg(R_MUTED), th_reset());
        fflush(stdout);
    }
    watch_stop();
    server_stop();

    if (!app.cfg->quiet) {
        char up[32], total[32], nreq[32];
        fmt_uptime((time_mono_us() - app.start_us) / 1000000, up, sizeof(up));
        fmt_bytes((int64_t)bytes, total, sizeof(total));
        fmt_thousands(reqs, nreq, sizeof(nreq));
        printf("%s  ◆ %s stopped%s · served %s request%s (%s) in %s\n", th_fg(R_ACCENT), LOCALFS_NAME, th_reset(),
               nreq, reqs == 1 ? "" : "s", total, up);
    }
    view_free(&app.view);
    config_release(app.cfg);
    log_shutdown();
    close(g_sigpipe[0]);
    close(g_sigpipe[1]);
    return 0;
}
