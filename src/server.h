/*
 * server.h - listener sockets, the acceptor thread, per-connection worker
 *            threads and the active-configuration snapshot.
 */
#ifndef LOCALFS_SERVER_H
#define LOCALFS_SERVER_H

#include "config.h"

#include <stdbool.h>
#include <stddef.h>

/* One-time process setup (rlimits, signal-safe socket options). */
void    server_init(void);

/* Bind every site and start accepting. Takes a reference to cfg. */
bool    server_start(Config *cfg, char *err, size_t errsz);
/*
 * Swap in a new configuration. When the listening layout (address and
 * ports) is unchanged this is a pointer swap; otherwise listeners are
 * re-bound, rolling back to the old ones on failure.
 */
bool    server_reconfigure(Config *cfg, char *err, size_t errsz);
/* Stop accepting, wake every connection and wait (bounded) for drain. */
void    server_stop(void);

/* Current configuration with an added reference (release when done). */
Config *server_acquire_config(void);
bool    server_stopping(void);
/* Random token identifying this process run (sent to live-reload clients). */
const char *server_boot_id(void);

/* Probe whether host:port can be bound right now. */
bool    server_port_available(const Config *cfg, int port);

#endif /* LOCALFS_SERVER_H */
