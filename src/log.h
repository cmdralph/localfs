/*
 * log.h - lock-protected event ring buffer and global traffic counters.
 *
 * Worker threads never write to the terminal. They push events here and
 * the main thread (TUI or CLI printer) drains them, so all terminal I/O
 * has a single writer and request handling never blocks on stdout.
 */
#ifndef LOCALFS_LOG_H
#define LOCALFS_LOG_H

#include "utils.h"

#include <stdatomic.h>
#include <stdint.h>

typedef enum {
    EV_REQUEST = 0,
    EV_INFO,
    EV_SUCCESS,
    EV_WARN,
    EV_ERROR,
    EV_RELOAD
} EventKind;

typedef struct {
    uint64_t  seq;
    int64_t   wall_ms;
    int64_t   bytes;
    int64_t   latency_us;
    EventKind kind;
    int16_t   site;
    int16_t   status;
    char      method[12];
    char      client[48];
    char      text[208];   /* request target or message */
} LogEvent;

typedef struct {
    atomic_uint_fast64_t requests;
    atomic_uint_fast64_t bytes_out;
    atomic_uint_fast64_t s2xx, s3xx, s4xx, s5xx;
    atomic_int_fast64_t  active_conns;
} Stats;

extern Stats g_stats;

void     log_init(size_t capacity);
void     log_shutdown(void);
/* fd that becomes readable whenever new events are available. */
int      log_notify_fd(void);
void     log_notify_ack(void);

void     log_request(int site, int status, const char *method, const char *target,
                     int64_t bytes, int64_t latency_us, const char *client);
void     log_event(EventKind kind, int site, const char *fmt, ...) LF_PRINTF(3, 4);

uint64_t log_latest_seq(void);
uint64_t log_oldest_seq(void);
/* Copy events with seq in [first, last] (inclusive). Returns count. */
size_t   log_copy(uint64_t first, uint64_t last, LogEvent *out, size_t max);

#endif /* LOCALFS_LOG_H */
