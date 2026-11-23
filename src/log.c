/*
 * log.c - event ring buffer with a coalescing wake-up pipe.
 */
#include "platform.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

Stats g_stats;

static struct {
    pthread_mutex_t lock;
    LogEvent       *ring;
    size_t          cap;
    uint64_t        next_seq;   /* seq of the next event (first is 1) */
    int             pipe[2];
    atomic_bool     notify_pending;
    bool            ready;
} L = { PTHREAD_MUTEX_INITIALIZER, NULL, 0, 1, { -1, -1 }, false, false };

void log_init(size_t capacity) {
    if (L.ready) return;
    L.cap = capacity ? capacity : 1024;
    L.ring = xcalloc(L.cap, sizeof(LogEvent));
    L.next_seq = 1;
    if (pipe_nb(L.pipe) != 0) {
        L.pipe[0] = L.pipe[1] = -1;
    }
    atomic_store(&L.notify_pending, false);
    L.ready = true;
}

void log_shutdown(void) {
    if (!L.ready) return;
    pthread_mutex_lock(&L.lock);
    free(L.ring);
    L.ring = NULL;
    L.cap = 0;
    L.ready = false;
    pthread_mutex_unlock(&L.lock);
    if (L.pipe[0] >= 0) close(L.pipe[0]);
    if (L.pipe[1] >= 0) close(L.pipe[1]);
    L.pipe[0] = L.pipe[1] = -1;
}

int log_notify_fd(void) {
    return L.pipe[0];
}

void log_notify_ack(void) {
    if (L.pipe[0] >= 0) pipe_drain(L.pipe[0]);
    atomic_store(&L.notify_pending, false);
}

static void notify(void) {
    /* Only the first producer after an ack pays for the syscall. */
    if (L.pipe[1] >= 0 && !atomic_exchange(&L.notify_pending, true)) {
        char c = 1;
        ssize_t r = write(L.pipe[1], &c, 1);
        (void)r;
    }
}

static void push(const LogEvent *ev) {
    pthread_mutex_lock(&L.lock);
    if (!L.ready) {
        pthread_mutex_unlock(&L.lock);
        return;
    }
    LogEvent *slot = &L.ring[L.next_seq % L.cap];
    *slot = *ev;
    slot->seq = L.next_seq++;
    pthread_mutex_unlock(&L.lock);
    notify();
}

void log_request(int site, int status, const char *method, const char *target,
                 int64_t bytes, int64_t latency_us, const char *client) {
    atomic_fetch_add_explicit(&g_stats.requests, 1, memory_order_relaxed);
    if (status >= 500) atomic_fetch_add_explicit(&g_stats.s5xx, 1, memory_order_relaxed);
    else if (status >= 400) atomic_fetch_add_explicit(&g_stats.s4xx, 1, memory_order_relaxed);
    else if (status >= 300) atomic_fetch_add_explicit(&g_stats.s3xx, 1, memory_order_relaxed);
    else if (status >= 200) atomic_fetch_add_explicit(&g_stats.s2xx, 1, memory_order_relaxed);

    LogEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EV_REQUEST;
    ev.wall_ms = time_wall_ms();
    ev.site = (int16_t)site;
    ev.status = (int16_t)status;
    ev.bytes = bytes;
    ev.latency_us = latency_us;
    str_sanitize(method ? method : "-", ev.method, sizeof(ev.method));
    str_sanitize(target ? target : "-", ev.text, sizeof(ev.text));
    str_sanitize(client ? client : "", ev.client, sizeof(ev.client));
    push(&ev);
}

void log_event(EventKind kind, int site, const char *fmt, ...) {
    LogEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = kind;
    ev.wall_ms = time_wall_ms();
    ev.site = (int16_t)site;

    char raw[sizeof(ev.text)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);
    /* Messages may contain UTF-8 but never control characters. */
    size_t i = 0;
    for (; raw[i] && i + 1 < sizeof(ev.text); i++) {
        unsigned char c = (unsigned char)raw[i];
        ev.text[i] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
    }
    ev.text[i] = '\0';
    push(&ev);
}

uint64_t log_latest_seq(void) {
    pthread_mutex_lock(&L.lock);
    uint64_t s = L.next_seq - 1;
    pthread_mutex_unlock(&L.lock);
    return s;
}

uint64_t log_oldest_seq(void) {
    pthread_mutex_lock(&L.lock);
    uint64_t latest = L.next_seq - 1;
    uint64_t oldest = latest >= L.cap ? latest - L.cap + 1 : 1;
    pthread_mutex_unlock(&L.lock);
    return oldest;
}

size_t log_copy(uint64_t first, uint64_t last, LogEvent *out, size_t max) {
    size_t n = 0;
    pthread_mutex_lock(&L.lock);
    if (L.ready) {
        uint64_t latest = L.next_seq - 1;
        uint64_t oldest = latest >= L.cap ? latest - L.cap + 1 : 1;
        if (first < oldest) first = oldest;
        if (last > latest) last = latest;
        for (uint64_t s = first; s <= last && n < max && s != 0; s++) {
            out[n++] = L.ring[s % L.cap];
        }
    }
    pthread_mutex_unlock(&L.lock);
    return n;
}
