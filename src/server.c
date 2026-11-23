/*
 * server.c - socket lifecycle and the thread-per-connection worker pool.
 *
 * Concurrency model
 *   - one acceptor thread poll()s every listener plus a wake pipe;
 *   - each accepted connection gets a detached worker thread that serves
 *     keep-alive requests until the peer closes, times out, or we stop;
 *   - every live client fd is tracked in a registry (guarded by S.lock).
 *     Workers unregister *before* close(), so shutdown can safely call
 *     shutdown(2) on registered fds to wake blocked reads/writes without
 *     ever touching a recycled descriptor.
 */
#include "platform.h"
#include "server.h"
#include "http.h"
#include "log.h"
#include "watch.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define LISTEN_BACKLOG     1024
#define WORKER_STACK_SIZE  (512 * 1024)
#define DRAIN_TIMEOUT_MS   3000
#define SEND_TIMEOUT_SEC   30

typedef struct {
    int fd;
    int site;
} Listener;

typedef struct {
    int                     fd;
    int                     site;
    struct sockaddr_storage peer;
} Job;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  drained;
    pthread_attr_t  attr;
    Config         *cfg;
    Listener       *ls;
    size_t          nls;
    pthread_t       acceptor;
    bool            acceptor_running;
    int             wake[2];
    atomic_bool     stopping;
    atomic_bool     accept_stop;
    int            *fds;
    size_t          nfds;
    size_t          capfds;
    char            boot_id[40];
    bool            inited;
} S = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = { -1, -1 } };

/* ================================================================ setup */

static void raise_fd_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    rlim_t want = rl.rlim_max;
#if defined(__APPLE__)
    /* macOS refuses RLIM_INFINITY / values above OPEN_MAX for the soft limit. */
    if (want == RLIM_INFINITY || want > 10240) want = 10240;
#else
    if (want == RLIM_INFINITY || want > 65536) want = 65536;
#endif
    if (rl.rlim_cur < want) {
        rl.rlim_cur = want;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

static void make_boot_id(void) {
    unsigned char rnd[12];
    bool ok = false;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ok = read(fd, rnd, sizeof(rnd)) == (ssize_t)sizeof(rnd);
        close(fd);
    }
    if (!ok) {
        uint64_t seed = (uint64_t)time_mono_us() ^ ((uint64_t)getpid() << 32);
        for (size_t i = 0; i < sizeof(rnd); i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            rnd[i] = (unsigned char)(seed >> 56);
        }
    }
    for (size_t i = 0; i < sizeof(rnd); i++) snprintf(S.boot_id + i * 2, 3, "%02x", rnd[i]);
}

void server_init(void) {
    if (S.inited) return;
    signal(SIGPIPE, SIG_IGN);
    raise_fd_limit();
    lf_cond_init(&S.drained);
    pthread_attr_init(&S.attr);
    pthread_attr_setdetachstate(&S.attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&S.attr, WORKER_STACK_SIZE);
    if (pipe_nb(S.wake) != 0) S.wake[0] = S.wake[1] = -1;
    make_boot_id();
    hub_init();
    S.inited = true;
}

const char *server_boot_id(void) {
    return S.boot_id;
}

bool server_stopping(void) {
    return atomic_load(&S.stopping);
}

Config *server_acquire_config(void) {
    pthread_mutex_lock(&S.lock);
    Config *c = S.cfg;
    config_retain(c);
    pthread_mutex_unlock(&S.lock);
    return c;
}

/* ================================================================ sockets */

static void set_port(struct sockaddr_storage *ss, int port) {
    if (ss->ss_family == AF_INET) ((struct sockaddr_in *)ss)->sin_port = htons((uint16_t)port);
    else if (ss->ss_family == AF_INET6) ((struct sockaddr_in6 *)ss)->sin6_port = htons((uint16_t)port);
}

static int bind_one(const Config *cfg, int port, char *err, size_t errsz) {
    struct sockaddr_storage addr = cfg->addr;
    set_port(&addr, port);

    int fd = socket(addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, errsz, "socket(): %s", strerror(errno));
        return -1;
    }
    fd_set_cloexec(fd);
    int yes = 1, no = 0;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (addr.ss_family == AF_INET6 && cfg->wildcard) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no));
    }
    if (bind(fd, (struct sockaddr *)&addr, cfg->addr_len) != 0) {
        int e = errno;
        snprintf(err, errsz, "cannot bind %s:%d — %s%s", cfg->host, port, strerror(e),
                 e == EADDRINUSE ? " (is another server running?)" : "");
        close(fd);
        return -1;
    }
    if (listen(fd, LISTEN_BACKLOG) != 0) {
        snprintf(err, errsz, "listen() on port %d: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    fd_set_nonblock(fd, true);
    return fd;
}

bool server_port_available(const Config *cfg, int port) {
    char err[256];
    int fd = bind_one(cfg, port, err, sizeof(err));
    if (fd < 0) return false;
    close(fd);
    return true;
}

static bool bind_all(const Config *cfg, Listener **out, size_t *nout, char *err, size_t errsz) {
    Listener *ls = xcalloc(cfg->nsites ? cfg->nsites : 1, sizeof(Listener));
    for (size_t i = 0; i < cfg->nsites; i++) {
        ls[i].site = (int)i;
        ls[i].fd = bind_one(cfg, cfg->sites[i].port, err, errsz);
        if (ls[i].fd < 0) {
            for (size_t j = 0; j < i; j++) close(ls[j].fd);
            free(ls);
            return false;
        }
    }
    *out = ls;
    *nout = cfg->nsites;
    return true;
}

static void close_listeners(void) {
    for (size_t i = 0; i < S.nls; i++) close(S.ls[i].fd);
    free(S.ls);
    S.ls = NULL;
    S.nls = 0;
}

static void peer_ip(const struct sockaddr_storage *ss, char *out, size_t outsz) {
    const char *r = NULL;
    if (ss->ss_family == AF_INET) {
        r = inet_ntop(AF_INET, &((const struct sockaddr_in *)ss)->sin_addr, out, (socklen_t)outsz);
    } else if (ss->ss_family == AF_INET6) {
        r = inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)ss)->sin6_addr, out, (socklen_t)outsz);
        if (r && str_starts_with(out, "::ffff:") && strchr(out, '.')) {
            memmove(out, out + 7, strlen(out + 7) + 1);
        }
    }
    if (!r) str_copy(out, outsz, "?");
}

static void setup_client_socket(int fd) {
    fd_set_cloexec(fd);
    fd_set_nonblock(fd, false); /* BSD accept() inherits O_NONBLOCK */
    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    struct timeval tv = { SEND_TIMEOUT_SEC, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* ================================================================ registry */

static bool registry_add(int fd, long max_conns) {
    bool ok = false;
    pthread_mutex_lock(&S.lock);
    if ((long)S.nfds < max_conns) {
        if (S.nfds == S.capfds) {
            S.capfds = S.capfds ? S.capfds * 2 : 64;
            S.fds = xrealloc(S.fds, S.capfds * sizeof(int));
        }
        S.fds[S.nfds++] = fd;
        atomic_store(&g_stats.active_conns, (int_fast64_t)S.nfds);
        ok = true;
    }
    pthread_mutex_unlock(&S.lock);
    return ok;
}

static void registry_remove(int fd) {
    pthread_mutex_lock(&S.lock);
    for (size_t i = 0; i < S.nfds; i++) {
        if (S.fds[i] == fd) {
            S.fds[i] = S.fds[--S.nfds];
            break;
        }
    }
    atomic_store(&g_stats.active_conns, (int_fast64_t)S.nfds);
    if (S.nfds == 0) pthread_cond_broadcast(&S.drained);
    pthread_mutex_unlock(&S.lock);
}

/* ================================================================ workers */

static void *worker_main(void *arg) {
    Job *job = arg;
    char ip[INET6_ADDRSTRLEN + 8];
    peer_ip(&job->peer, ip, sizeof(ip));

    http_handle_connection(job->fd, job->site, ip);

    registry_remove(job->fd);
    close(job->fd);
    free(job);
    return NULL;
}

static void reject_busy(int fd, int site, const struct sockaddr_storage *peer) {
    static const char resp[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 20\r\n"
        "Retry-After: 1\r\n"
        "Connection: close\r\n\r\n"
        "503 Server Too Busy\n";
    fd_set_nonblock(fd, true);
    ssize_t w = send(fd, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
    (void)w;
    char ip[INET6_ADDRSTRLEN + 8];
    peer_ip(peer, ip, sizeof(ip));
    log_request(site, 503, "-", "(connection limit reached)", 0, 0, ip);
    close(fd);
}

static void spawn_worker(int fd, int site, const struct sockaddr_storage *peer) {
    pthread_mutex_lock(&S.lock);
    long max_conns = S.cfg ? S.cfg->max_conns : DEFAULT_MAX_CONNS;
    pthread_mutex_unlock(&S.lock);

    if (!registry_add(fd, max_conns)) {
        reject_busy(fd, site, peer);
        return;
    }
    Job *job = malloc(sizeof(Job));
    if (!job) {
        registry_remove(fd);
        close(fd);
        return;
    }
    job->fd = fd;
    job->site = site;
    job->peer = *peer;

    pthread_t t;
    if (pthread_create(&t, &S.attr, worker_main, job) != 0) {
        registry_remove(fd);
        close(fd);
        free(job);
        log_event(EV_ERROR, site, "cannot create worker thread: %s", strerror(errno));
    }
}

static void *acceptor_main(void *arg) {
    (void)arg;
    size_t n = S.nls;
    struct pollfd *pfds = xcalloc(n + 1, sizeof(struct pollfd));
    for (size_t i = 0; i < n; i++) {
        pfds[i].fd = S.ls[i].fd;
        pfds[i].events = POLLIN;
    }
    pfds[n].fd = S.wake[0];
    pfds[n].events = POLLIN;
    int64_t last_emfile_log = 0;

    while (!atomic_load(&S.accept_stop)) {
        int rc = poll(pfds, (nfds_t)(n + 1), -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[n].revents) {
            pipe_drain(S.wake[0]);
            if (atomic_load(&S.accept_stop)) break;
        }
        for (size_t i = 0; i < n; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            for (int k = 0; k < 64; k++) {
                struct sockaddr_storage peer;
                socklen_t plen = sizeof(peer);
                int cfd = accept(pfds[i].fd, (struct sockaddr *)&peer, &plen);
                if (cfd < 0) {
                    if (errno == EINTR || errno == ECONNABORTED) continue;
                    if (errno == EMFILE || errno == ENFILE) {
                        int64_t now = time_mono_us();
                        if (now - last_emfile_log > 5000000) {
                            log_event(EV_WARN, S.ls[i].site, "out of file descriptors; backing off");
                            last_emfile_log = now;
                        }
                        usleep(20000);
                    }
                    break;
                }
                setup_client_socket(cfd);
                spawn_worker(cfd, S.ls[i].site, &peer);
            }
        }
    }
    free(pfds);
    return NULL;
}

static bool start_acceptor(char *err, size_t errsz) {
    atomic_store(&S.accept_stop, false);
    if (pthread_create(&S.acceptor, NULL, acceptor_main, NULL) != 0) {
        snprintf(err, errsz, "cannot create acceptor thread");
        return false;
    }
    S.acceptor_running = true;
    return true;
}

static void stop_acceptor(void) {
    if (!S.acceptor_running) return;
    atomic_store(&S.accept_stop, true);
    char c = 1;
    ssize_t w = write(S.wake[1], &c, 1);
    (void)w;
    pthread_join(S.acceptor, NULL);
    S.acceptor_running = false;
}

/* ================================================================ public */

bool server_start(Config *cfg, char *err, size_t errsz) {
    server_init();
    if (S.wake[0] < 0) {
        snprintf(err, errsz, "cannot create wake pipe");
        return false;
    }
    Listener *ls;
    size_t n;
    if (!bind_all(cfg, &ls, &n, err, errsz)) return false;

    config_retain(cfg);
    pthread_mutex_lock(&S.lock);
    S.cfg = cfg;
    pthread_mutex_unlock(&S.lock);
    S.ls = ls;
    S.nls = n;
    atomic_store(&S.stopping, false);
    hub_resize(cfg->nsites);

    if (!start_acceptor(err, errsz)) {
        close_listeners();
        pthread_mutex_lock(&S.lock);
        S.cfg = NULL;
        pthread_mutex_unlock(&S.lock);
        config_release(cfg);
        return false;
    }
    return true;
}

static bool same_layout(const Config *a, const Config *b) {
    if (a->nsites != b->nsites || a->addr.ss_family != b->addr.ss_family) return false;
    if (a->addr.ss_family == AF_INET) {
        if (((const struct sockaddr_in *)&a->addr)->sin_addr.s_addr !=
            ((const struct sockaddr_in *)&b->addr)->sin_addr.s_addr) {
            return false;
        }
    } else if (a->addr.ss_family == AF_INET6) {
        if (memcmp(&((const struct sockaddr_in6 *)&a->addr)->sin6_addr,
                   &((const struct sockaddr_in6 *)&b->addr)->sin6_addr, sizeof(struct in6_addr)) != 0) {
            return false;
        }
    }
    for (size_t i = 0; i < a->nsites; i++) {
        if (a->sites[i].port != b->sites[i].port) return false;
    }
    return true;
}

static void swap_config(Config *cfg) {
    config_retain(cfg);
    pthread_mutex_lock(&S.lock);
    Config *old = S.cfg;
    S.cfg = cfg;
    pthread_mutex_unlock(&S.lock);
    config_release(old);
    hub_resize(cfg->nsites);
}

bool server_reconfigure(Config *cfg, char *err, size_t errsz) {
    Config *old = server_acquire_config();
    if (!old) return server_start(cfg, err, errsz);

    if (same_layout(old, cfg)) {
        swap_config(cfg);
        config_release(old);
        return true;
    }

    stop_acceptor();
    close_listeners();

    Listener *ls;
    size_t n;
    if (bind_all(cfg, &ls, &n, err, errsz)) {
        S.ls = ls;
        S.nls = n;
        swap_config(cfg);
        config_release(old);
        return start_acceptor(err, errsz);
    }

    /* Roll back to the previous listeners. */
    char rerr[256];
    if (bind_all(old, &ls, &n, rerr, sizeof(rerr))) {
        S.ls = ls;
        S.nls = n;
        start_acceptor(rerr, sizeof(rerr));
    } else {
        size_t len = strlen(err);
        snprintf(err + len, errsz - len, "; previous listeners could not be restored: %s", rerr);
    }
    config_release(old);
    return false;
}

void server_stop(void) {
    if (!S.inited) return;
    atomic_store(&S.stopping, true);
    stop_acceptor();
    close_listeners();
    hub_shutdown();

    pthread_mutex_lock(&S.lock);
    for (size_t i = 0; i < S.nfds; i++) shutdown(S.fds[i], SHUT_RDWR);
    int64_t deadline = time_mono_us() + (int64_t)DRAIN_TIMEOUT_MS * 1000;
    while (S.nfds > 0) {
        int64_t rem_ms = (deadline - time_mono_us()) / 1000;
        if (rem_ms <= 0) break;
        lf_cond_timedwait_ms(&S.drained, &S.lock, (int)rem_ms);
    }
    Config *cfg = S.cfg;
    S.cfg = NULL;
    size_t left = S.nfds;
    pthread_mutex_unlock(&S.lock);

    config_release(cfg);
    if (left == 0) {
        free(S.fds);
        S.fds = NULL;
        S.capfds = 0;
    }
}
