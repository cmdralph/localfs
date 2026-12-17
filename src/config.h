/*
 * config.h - runtime configuration: CLI flags + server.conf parsing.
 *
 * A Config is an immutable, reference-counted snapshot. Request handlers
 * acquire a reference per request so that hot reloads can swap the
 * active configuration without locks on the hot path.
 */
#ifndef LOCALFS_CONFIG_H
#define LOCALFS_CONFIG_H

#include "utils.h"

#include <netinet/in.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>

#define DEFAULT_PORT       8080
#define DEFAULT_HOST       "127.0.0.1"
#define DEFAULT_MAX_CONNS  512

typedef struct {
    char *mount;        /* normalised, e.g. "/assets" */
    char *source;       /* as written by the user (absolute if from conf) */
    char *source_real;  /* realpath() after validation */
} Route;

typedef struct {
    char  *folder;
    char  *root_real;
    int    port;
    bool   port_set;
    Route *routes;
    size_t nroutes;
} Site;

typedef struct {
    char *name;
    char *value;
} Header;

typedef struct Config {
    atomic_int refs;

    char  *host;
    struct sockaddr_storage addr;  /* resolved bind address (port 0) */
    socklen_t addr_len;
    bool   wildcard;               /* 0.0.0.0 or :: */

    Site  *sites;
    size_t nsites;

    Header *headers;
    size_t  nheaders;

    char *auth;          /* "user:pass" */
    char *auth_expected; /* base64 of auth */

    char *config_path;   /* last config file loaded, if any */

    int  theme_id;
    bool theme_set;

    long max_conns;

    bool open_browser;
    bool verbose;
    bool quiet;
    bool dir_list;
    bool cache;
    bool cors;
    bool spa;
    bool watch;
    bool qr;
    bool no_tui;
    bool no_color;
    bool list_only;
} Config;

typedef enum {
    CFG_OK = 0,
    CFG_ERROR,
    CFG_EXIT_SUCCESS   /* --help / --version printed */
} CfgStatus;

Config   *config_new(void);
void      config_retain(Config *cfg);
void      config_release(Config *cfg);

/* Parse argv (auto-loading ./server.conf when appropriate). */
CfgStatus config_from_args(int argc, char **argv, Config **out, char *err, size_t errsz);
/* Load a config file into cfg. Errors include file:line:col and a caret. */
bool      config_load_file(Config *cfg, const char *path, char *err, size_t errsz);
/* Resolve folders/routes/host and sanity-check everything. */
bool      config_validate(Config *cfg, char *err, size_t errsz);

void      config_print_help(const char *prog);
/* Human readable URL host for cfg (wildcards → "localhost"). */
void      config_display_host(const Config *cfg, char *out, size_t outsz);
/* Short tag list such as "spa · watch · cors". */
void      config_feature_tags(const Config *cfg, char *out, size_t outsz);

#endif /* LOCALFS_CONFIG_H */
