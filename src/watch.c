/*
 * watch.c - recursive change detection feeding the live-reload hub.
 *
 * Backends:
 *   kqueue  (macOS/BSD)  EVFILT_VNODE on every directory and file. Directory
 *                         events are verified against an order-independent
 *                         content signature so editor swap files don't
 *                         trigger spurious reloads.
 *   inotify (Linux)      one watch per directory, names filtered directly.
 *   polling (fallback)   tree signature every 500 ms.
 *
 * Bursts are debounced (DEBOUNCE_MS) and reduced to one hub_bump() per site.
 * A batch that only touched .css files is reported with that path so the
 * injected client script can hot-swap stylesheets without a full reload.
 */
#include "platform.h"
#include "watch.h"
#include "log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(LF_HAVE_KQUEUE)
#  include <sys/event.h>
#elif defined(LF_HAVE_INOTIFY)
#  include <sys/inotify.h>
#endif

#define DEBOUNCE_MS   90
#define POLL_MS       500
#define MAX_DEPTH     32
#define HUB_PATH_MAX  256

/* ===================================================================== hub */

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    uint64_t       *gen;
    char          (*path)[HUB_PATH_MAX];
    size_t          n;
    bool            stopping;
    int             clients;
    bool            ready;
} H = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, false, 0, false };

void hub_init(void) {
    if (H.ready) return;
    lf_cond_init(&H.cond);
    H.ready = true;
}

void hub_resize(size_t nsites) {
    pthread_mutex_lock(&H.lock);
    if (nsites > H.n) {
        H.gen = xrealloc(H.gen, nsites * sizeof(*H.gen));
        H.path = xrealloc(H.path, nsites * sizeof(*H.path));
        for (size_t i = H.n; i < nsites; i++) {
            H.gen[i] = 0;
            H.path[i][0] = '\0';
        }
    }
    H.n = nsites;
    H.stopping = false;
    pthread_cond_broadcast(&H.cond);
    pthread_mutex_unlock(&H.lock);
}

void hub_shutdown(void) {
    pthread_mutex_lock(&H.lock);
    H.stopping = true;
    pthread_cond_broadcast(&H.cond);
    pthread_mutex_unlock(&H.lock);
}

uint64_t hub_generation(int site) {
    pthread_mutex_lock(&H.lock);
    uint64_t g = (site >= 0 && (size_t)site < H.n) ? H.gen[site] : 0;
    pthread_mutex_unlock(&H.lock);
    return g;
}

void hub_bump(int site, const char *path) {
    pthread_mutex_lock(&H.lock);
    if (site >= 0 && (size_t)site < H.n) {
        H.gen[site]++;
        str_copy(H.path[site], HUB_PATH_MAX, path ? path : "");
        pthread_cond_broadcast(&H.cond);
    }
    pthread_mutex_unlock(&H.lock);
}

int hub_wait(int site, uint64_t *seen, int timeout_ms, char *path, size_t pathsz) {
    int result = 0;
    pthread_mutex_lock(&H.lock);
    for (;;) {
        if (H.stopping || site < 0 || (size_t)site >= H.n) {
            result = -1;
            break;
        }
        if (H.gen[site] != *seen) {
            *seen = H.gen[site];
            if (path && pathsz) str_copy(path, pathsz, H.path[site]);
            result = 1;
            break;
        }
        if (lf_cond_timedwait_ms(&H.cond, &H.lock, timeout_ms) != 0) {
            result = 0;
            break;
        }
    }
    pthread_mutex_unlock(&H.lock);
    return result;
}

void hub_client_enter(void) {
    pthread_mutex_lock(&H.lock);
    H.clients++;
    pthread_mutex_unlock(&H.lock);
}

void hub_client_leave(void) {
    pthread_mutex_lock(&H.lock);
    if (H.clients > 0) H.clients--;
    pthread_mutex_unlock(&H.lock);
}

int hub_clients(void) {
    pthread_mutex_lock(&H.lock);
    int c = H.clients;
    pthread_mutex_unlock(&H.lock);
    return c;
}

/* ============================================================ shared state */

typedef struct {
    char  *path;
    int    site;
} Root;

typedef struct {
    bool  pending;
    bool  has_file;
    bool  css_only;
    int   files;
    char  last[HUB_PATH_MAX];
    char  last_css[HUB_PATH_MAX];
} SitePending;

typedef enum { BACKEND_NONE, BACKEND_KQUEUE, BACKEND_INOTIFY, BACKEND_POLL } Backend;

static struct {
    pthread_t    thread;
    bool         running;
    int          wake[2];
    Root        *roots;
    size_t       nroots;
    SitePending *pend;
    size_t       nsites;
    bool         verbose;
    Backend      backend;
    bool         need_rescan;
    int64_t      deadline_us;
} W = { .wake = { -1, -1 } };

static bool ignored_name(const char *name) {
    if (name[0] == '.' || name[0] == '#') return true;
    if (strcmp(name, "node_modules") == 0 || strcmp(name, "4913") == 0) return true;
    size_t n = strlen(name);
    if (n && name[n - 1] == '~') return true;
    static const char *const suffixes[] = { ".swp", ".swx", ".swo", ".tmp", ".crdownload", ".part" };
    for (size_t i = 0; i < LF_ARRAY_LEN(suffixes); i++) {
        if (str_ends_with_ci(name, suffixes[i])) return true;
    }
    return false;
}

/* Record a change. `rel` is relative to the site root; NULL for dir-only. */
static void record_change(int site, const char *rel) {
    if (site < 0 || (size_t)site >= W.nsites) return;
    SitePending *p = &W.pend[site];
    if (!p->pending) {
        p->pending = true;
        p->has_file = false;
        p->css_only = true;
        p->files = 0;
        p->last[0] = '\0';
        p->last_css[0] = '\0';
    }
    if (rel) {
        const char *base = strrchr(rel, '/');
        base = base ? base + 1 : rel;
        if (ignored_name(base)) return;
        while (*rel == '/') rel++;
        if (!p->has_file || strcmp(p->last, rel) != 0) p->files++;
        p->has_file = true;
        str_copy(p->last, sizeof(p->last), rel);
        if (str_ends_with_ci(rel, ".css")) str_copy(p->last_css, sizeof(p->last_css), rel);
        else p->css_only = false;
    }
    W.deadline_us = time_mono_us() + (int64_t)DEBOUNCE_MS * 1000;
}

static bool any_pending(void) {
    for (size_t i = 0; i < W.nsites; i++) {
        if (W.pend[i].pending) return true;
    }
    return false;
}

static void flush_pending(void) {
    for (size_t i = 0; i < W.nsites; i++) {
        SitePending *p = &W.pend[i];
        if (!p->pending) continue;
        p->pending = false;

        const char *send = "";
        if (p->has_file) send = p->css_only ? p->last_css : p->last;
        hub_bump((int)i, send);

        int clients = hub_clients();
        const char *what = p->has_file ? p->last : "directory contents";
        const char *mode = p->has_file && p->css_only ? "css hot-swap" : "reload";
        if (p->files > 1) {
            log_event(EV_RELOAD, (int)i, "%s +%d more · %s → %d client%s", what, p->files - 1, mode,
                      clients, clients == 1 ? "" : "s");
        } else {
            log_event(EV_RELOAD, (int)i, "%s · %s → %d client%s", what, mode, clients,
                      clients == 1 ? "" : "s");
        }
    }
}

static int poll_timeout_ms(void) {
    if (!any_pending()) return -1;
    int64_t rem = W.deadline_us - time_mono_us();
    if (rem <= 0) return 0;
    return (int)((rem + 999) / 1000);
}

typedef void (*WalkFn)(void *ud, const char *path, bool is_dir, const struct stat *st,
                       const Root *root);

static void walk_tree(const char *dir, int depth, const Root *root, WalkFn fn, void *ud) {
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    fn(ud, dir, true, &st, root);
    if (depth >= MAX_DEPTH) return;

    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char child[PATH_MAX];
    while ((de = readdir(d)) != NULL) {
        if (ignored_name(de->d_name)) continue;
        if (!path_join(child, sizeof(child), dir, de->d_name)) continue;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) walk_tree(child, depth + 1, root, fn, ud);
        else if (S_ISREG(st.st_mode)) fn(ud, child, false, &st, root);
    }
    closedir(d);
}

static void walk_roots(WalkFn fn, void *ud) {
    for (size_t i = 0; i < W.nroots; i++) walk_tree(W.roots[i].path, 0, &W.roots[i], fn, ud);
}

static const char *rel_to_root(const Root *root, const char *path) {
    size_t n = strlen(root->path);
    return strncmp(path, root->path, n) == 0 ? path + n : path;
}

static uint64_t fnv1a(const void *data, size_t n, uint64_t h) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/*
 * Order-independent signature of a directory's (non-ignored) entries.
 * A kqueue NOTE_WRITE on a directory means entries were added, removed or
 * renamed, so names + inode numbers are exactly what matters; content
 * edits are reported on the files' own descriptors.
 */
LF_UNUSED static uint64_t dir_signature(const char *dir) {
    uint64_t sig = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (ignored_name(de->d_name)) continue;
        uint64_t h = fnv1a(de->d_name, strlen(de->d_name), 1469598103934665603ULL);
        unsigned long long ino = (unsigned long long)de->d_ino;
        sig += fnv1a(&ino, sizeof(ino), h);
    }
    closedir(d);
    return sig;
}

/* ================================================================ kqueue */
#if defined(LF_HAVE_KQUEUE)

typedef struct {
    int         fd;
    bool        is_dir;
    uint64_t    sig;
    char       *path;
    const Root *root;
} KWatch;

static struct {
    int     kq;
    KWatch *w;
    size_t  n, cap, budget;
    bool    truncated;
} KQ = { -1, NULL, 0, 0, 0, false };

static void kq_clear(void) {
    for (size_t i = 0; i < KQ.n; i++) {
        close(KQ.w[i].fd);
        free(KQ.w[i].path);
    }
    KQ.n = 0;
}

static void kq_add_cb(void *ud, const char *path, bool is_dir, const struct stat *st, const Root *root) {
    (void)ud; (void)st;
    if (KQ.n >= KQ.budget) {
        KQ.truncated = true;
        return;
    }
#if defined(O_EVTONLY)
    int fd = open(path, O_EVTONLY | O_CLOEXEC);
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
#endif
    if (fd < 0) return;
    if (KQ.n == KQ.cap) {
        KQ.cap = KQ.cap ? KQ.cap * 2 : 256;
        KQ.w = xrealloc(KQ.w, KQ.cap * sizeof(KWatch));
    }
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_ATTRIB | NOTE_REVOKE, 0,
           (void *)(intptr_t)KQ.n);
    if (kevent(KQ.kq, &ev, 1, NULL, 0, NULL) < 0) {
        close(fd);
        return;
    }
    KWatch *w = &KQ.w[KQ.n++];
    w->fd = fd;
    w->is_dir = is_dir;
    w->sig = is_dir ? dir_signature(path) : 0;
    w->path = xstrdup(path);
    w->root = root;
}

static int path_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/*
 * Re-open every watch. A directory NOTE_WRITE doesn't say which entry
 * appeared, so with `report_new` the file set before and after the rescan
 * is compared and newly created files are reported by name (letting a new
 * stylesheet take the CSS hot-swap path, and logs name the real file).
 */
static void kq_rebuild(bool report_new) {
    char **old = NULL;
    size_t nold = 0;
    if (report_new && KQ.n) {
        old = xmalloc(KQ.n * sizeof(char *));
        for (size_t i = 0; i < KQ.n; i++) {
            if (KQ.w[i].is_dir) continue;
            old[nold++] = KQ.w[i].path;
            KQ.w[i].path = NULL; /* ownership moves to `old` */
        }
        qsort(old, nold, sizeof(char *), path_cmp);
    }

    kq_clear();
    KQ.truncated = false;
    walk_roots(kq_add_cb, NULL);
    if (KQ.truncated) {
        log_event(EV_WARN, -1, "live reload: watching first %zu entries (open-file limit reached)", KQ.n);
    }

    if (report_new) {
        for (size_t i = 0; i < KQ.n; i++) {
            const KWatch *w = &KQ.w[i];
            if (w->is_dir) continue;
            if (!nold || !bsearch(&w->path, old, nold, sizeof(char *), path_cmp)) {
                record_change(w->root->site, rel_to_root(w->root, w->path));
            }
        }
        for (size_t i = 0; i < nold; i++) free(old[i]);
        free(old);
    }
}

static bool kq_init(void) {
    KQ.kq = kqueue();
    if (KQ.kq < 0) return false;
    fd_set_cloexec(KQ.kq);

    struct rlimit rl;
    size_t limit = 1024;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) limit = (size_t)rl.rlim_cur;
    KQ.budget = limit > 1024 ? LF_MIN(limit - 512, (size_t)32768) : limit / 2;

    struct kevent ev;
    EV_SET(&ev, W.wake[0], EVFILT_READ, EV_ADD, 0, 0, (void *)(intptr_t)-1);
    if (kevent(KQ.kq, &ev, 1, NULL, 0, NULL) < 0) {
        close(KQ.kq);
        KQ.kq = -1;
        return false;
    }
    kq_rebuild(false);
    return true;
}

static void kq_loop(void) {
    struct kevent evs[64];
    for (;;) {
        int to = poll_timeout_ms();
        struct timespec ts, *tsp = NULL;
        if (to >= 0) {
            ts.tv_sec = to / 1000;
            ts.tv_nsec = (long)(to % 1000) * 1000000L;
            tsp = &ts;
        }
        int n = kevent(KQ.kq, NULL, 0, evs, (int)LF_ARRAY_LEN(evs), tsp);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            intptr_t idx = (intptr_t)evs[i].udata;
            if (idx < 0) return; /* wake pipe: stop */
            if ((size_t)idx >= KQ.n) continue;
            KWatch *w = &KQ.w[idx];
            unsigned fl = evs[i].fflags;
            if (w->is_dir) {
                if (fl & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) {
                    W.need_rescan = true;
                    record_change(w->root->site, NULL);
                    continue;
                }
                uint64_t sig = dir_signature(w->path);
                if (sig == w->sig) continue; /* only ignored entries changed */
                w->sig = sig;
                W.need_rescan = true;
                record_change(w->root->site, NULL);
            } else {
                if (fl & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) W.need_rescan = true;
                record_change(w->root->site, rel_to_root(w->root, w->path));
            }
        }
        if (any_pending() && time_mono_us() >= W.deadline_us) {
            if (W.need_rescan) {
                W.need_rescan = false;
                kq_rebuild(true);
            }
            flush_pending();
        }
    }
}

static void kq_destroy(void) {
    kq_clear();
    free(KQ.w);
    KQ.w = NULL;
    KQ.cap = 0;
    if (KQ.kq >= 0) close(KQ.kq);
    KQ.kq = -1;
}

#endif /* LF_HAVE_KQUEUE */

/* ================================================================ inotify */
#if defined(LF_HAVE_INOTIFY)

typedef struct {
    char       *path;   /* NULL if slot unused */
    const Root *root;
} IWatch;

static struct {
    int     fd;
    IWatch *w;      /* indexed by watch descriptor */
    size_t  cap;
} IN = { -1, NULL, 0 };

#define IN_MASK (IN_CLOSE_WRITE | IN_MODIFY | IN_ATTRIB | IN_CREATE | IN_DELETE | IN_MOVED_FROM | \
                 IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_EXCL_UNLINK)

static void in_clear(void) {
    for (size_t i = 0; i < IN.cap; i++) {
        free(IN.w[i].path);
        IN.w[i].path = NULL;
    }
    if (IN.fd >= 0) close(IN.fd);
    IN.fd = -1;
}

static void in_add_cb(void *ud, const char *path, bool is_dir, const struct stat *st, const Root *root) {
    (void)ud; (void)st;
    if (!is_dir) return;
    int wd = inotify_add_watch(IN.fd, path, IN_MASK);
    if (wd < 0) return;
    if ((size_t)wd >= IN.cap) {
        size_t ncap = IN.cap ? IN.cap : 64;
        while (ncap <= (size_t)wd) ncap *= 2;
        IN.w = xrealloc(IN.w, ncap * sizeof(IWatch));
        memset(IN.w + IN.cap, 0, (ncap - IN.cap) * sizeof(IWatch));
        IN.cap = ncap;
    }
    free(IN.w[wd].path);
    IN.w[wd].path = xstrdup(path);
    IN.w[wd].root = root;
}

static bool in_rebuild(void) {
    in_clear();
    IN.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (IN.fd < 0) return false;
    walk_roots(in_add_cb, NULL);
    return true;
}

static void in_loop(void) {
    _Alignas(struct inotify_event) char buf[16384];
    for (;;) {
        struct pollfd pfd[2] = { { IN.fd, POLLIN, 0 }, { W.wake[0], POLLIN, 0 } };
        int rc = poll(pfd, 2, poll_timeout_ms());
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfd[1].revents) return;

        if (pfd[0].revents & POLLIN) {
            for (;;) {
                ssize_t len = read(IN.fd, buf, sizeof(buf));
                if (len <= 0) break;
                for (char *p = buf; p < buf + len;) {
                    struct inotify_event *e = (struct inotify_event *)(void *)p;
                    p += sizeof(struct inotify_event) + e->len;

                    if (e->mask & IN_Q_OVERFLOW) {
                        W.need_rescan = true;
                        for (size_t s = 0; s < W.nsites; s++) record_change((int)s, NULL);
                        continue;
                    }
                    if (e->wd < 0 || (size_t)e->wd >= IN.cap || !IN.w[e->wd].path) continue;
                    IWatch *w = &IN.w[e->wd];
                    if (e->mask & IN_IGNORED) continue;
                    if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
                        W.need_rescan = true;
                        record_change(w->root->site, NULL);
                        continue;
                    }
                    if (!e->len || ignored_name(e->name)) continue;

                    if (e->mask & IN_ISDIR) {
                        if (e->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO)) {
                            W.need_rescan = true;
                            record_change(w->root->site, NULL);
                        }
                        continue;
                    }
                    char full[PATH_MAX];
                    if (!path_join(full, sizeof(full), w->path, e->name)) continue;
                    record_change(w->root->site, rel_to_root(w->root, full));
                }
            }
        }

        if (any_pending() && time_mono_us() >= W.deadline_us) {
            if (W.need_rescan) {
                W.need_rescan = false;
                if (!in_rebuild()) return;
            }
            flush_pending();
        }
    }
}

static void in_destroy(void) {
    in_clear();
    free(IN.w);
    IN.w = NULL;
    IN.cap = 0;
}

#endif /* LF_HAVE_INOTIFY */

/* ================================================================ polling */

typedef struct {
    uint64_t *sigs;
} PollCtx;

static void poll_sig_cb(void *ud, const char *path, bool is_dir, const struct stat *st, const Root *root) {
    PollCtx *pc = ud;
    size_t ri = (size_t)(root - W.roots);
    uint64_t h = fnv1a(path, strlen(path), 1469598103934665603ULL);
    if (!is_dir) {
        long long v[3] = { (long long)st->st_size, (long long)st->st_mtime, LF_ST_MTIME_NSEC(st) };
        h = fnv1a(v, sizeof(v), h);
    }
    pc->sigs[ri] += h;
}

static void poll_loop(void) {
    PollCtx cur = { xcalloc(W.nroots, sizeof(uint64_t)) };
    uint64_t *prev = xcalloc(W.nroots, sizeof(uint64_t));
    walk_roots(poll_sig_cb, &cur);
    memcpy(prev, cur.sigs, W.nroots * sizeof(uint64_t));

    for (;;) {
        struct pollfd pfd = { W.wake[0], POLLIN, 0 };
        int rc = poll(&pfd, 1, POLL_MS);
        if (rc > 0) break;
        memset(cur.sigs, 0, W.nroots * sizeof(uint64_t));
        walk_roots(poll_sig_cb, &cur);
        for (size_t i = 0; i < W.nroots; i++) {
            if (cur.sigs[i] != prev[i]) record_change(W.roots[i].site, NULL);
        }
        memcpy(prev, cur.sigs, W.nroots * sizeof(uint64_t));
        if (any_pending()) flush_pending();
    }
    free(cur.sigs);
    free(prev);
}

/* ================================================================ thread */

static void *watch_main(void *arg) {
    (void)arg;
    switch (W.backend) {
#if defined(LF_HAVE_KQUEUE)
        case BACKEND_KQUEUE:
            kq_loop();
            kq_destroy();
            break;
#endif
#if defined(LF_HAVE_INOTIFY)
        case BACKEND_INOTIFY:
            in_loop();
            in_destroy();
            break;
#endif
        case BACKEND_POLL:
            poll_loop();
            break;
        default:
            break;
    }
    return NULL;
}

const char *watch_backend(void) {
    switch (W.backend) {
        case BACKEND_KQUEUE: return "kqueue";
        case BACKEND_INOTIFY: return "inotify";
        case BACKEND_POLL: return "polling";
        default: return "none";
    }
}

static void free_roots(void) {
    for (size_t i = 0; i < W.nroots; i++) free(W.roots[i].path);
    free(W.roots);
    W.roots = NULL;
    W.nroots = 0;
    free(W.pend);
    W.pend = NULL;
    W.nsites = 0;
}

bool watch_start(const Config *cfg, char *err, size_t errsz) {
    if (W.running) watch_stop();

    W.verbose = cfg->verbose;
    W.need_rescan = false;
    W.nsites = cfg->nsites;
    W.pend = xcalloc(W.nsites ? W.nsites : 1, sizeof(SitePending));

    size_t total = 0;
    for (size_t i = 0; i < cfg->nsites; i++) total += 1 + cfg->sites[i].nroutes;
    W.roots = xcalloc(total ? total : 1, sizeof(Root));
    for (size_t i = 0; i < cfg->nsites; i++) {
        W.roots[W.nroots].path = xstrdup(cfg->sites[i].root_real);
        W.roots[W.nroots++].site = (int)i;
        for (size_t r = 0; r < cfg->sites[i].nroutes; r++) {
            W.roots[W.nroots].path = xstrdup(cfg->sites[i].routes[r].source_real);
            W.roots[W.nroots++].site = (int)i;
        }
    }

    if (pipe_nb(W.wake) != 0) {
        snprintf(err, errsz, "watch: pipe() failed: %s", strerror(errno));
        free_roots();
        return false;
    }

    W.backend = BACKEND_POLL;
#if defined(LF_HAVE_KQUEUE)
    if (kq_init()) W.backend = BACKEND_KQUEUE;
#elif defined(LF_HAVE_INOTIFY)
    if (in_rebuild()) W.backend = BACKEND_INOTIFY;
#endif

    if (pthread_create(&W.thread, NULL, watch_main, NULL) != 0) {
        snprintf(err, errsz, "watch: cannot create thread");
#if defined(LF_HAVE_KQUEUE)
        if (W.backend == BACKEND_KQUEUE) kq_destroy();
#elif defined(LF_HAVE_INOTIFY)
        if (W.backend == BACKEND_INOTIFY) in_destroy();
#endif
        close(W.wake[0]);
        close(W.wake[1]);
        W.wake[0] = W.wake[1] = -1;
        free_roots();
        return false;
    }
    W.running = true;
    if (W.verbose) log_event(EV_INFO, -1, "live reload: watching %zu root%s via %s", W.nroots,
                             W.nroots == 1 ? "" : "s", watch_backend());
    return true;
}

void watch_stop(void) {
    if (!W.running) return;
    char c = 1;
    ssize_t r = write(W.wake[1], &c, 1);
    (void)r;
    pthread_join(W.thread, NULL);
    close(W.wake[0]);
    close(W.wake[1]);
    W.wake[0] = W.wake[1] = -1;
    W.running = false;
    W.backend = BACKEND_NONE;
    free_roots();
}
