/*
 * watch.h - file-system watcher (kqueue on macOS/BSD, inotify on Linux,
 *           mtime polling elsewhere) plus the live-reload "hub" that
 *           Server-Sent-Event connections block on.
 */
#ifndef LOCALFS_WATCH_H
#define LOCALFS_WATCH_H

#include "config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ----------------------------------------------------------------- hub */

void     hub_init(void);
void     hub_resize(size_t nsites);
/* Wake every waiter permanently (server shutdown). */
void     hub_shutdown(void);
uint64_t hub_generation(int site);
/* Signal a change for `site`; `path` is the changed file ("" if unknown). */
void     hub_bump(int site, const char *path);
/*
 * Wait for the generation of `site` to move past *seen.
 * Returns 1 on change (updates *seen, copies path), 0 on timeout,
 * -1 when the hub is shutting down.
 */
int      hub_wait(int site, uint64_t *seen, int timeout_ms, char *path, size_t pathsz);
void     hub_client_enter(void);
void     hub_client_leave(void);
int      hub_clients(void);

/* ------------------------------------------------------------- watcher */

/* Start watching every site root and route source of cfg. */
bool watch_start(const Config *cfg, char *err, size_t errsz);
void watch_stop(void);
/* Name of the backend in use ("kqueue", "inotify", "polling"). */
const char *watch_backend(void);

#endif /* LOCALFS_WATCH_H */
