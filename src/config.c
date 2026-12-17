/*
 * config.c - command line + server.conf parsing and validation.
 *
 * server.conf grammar (one setting per line):
 *
 *     # full-line comment          ; also a comment
 *     key = value                  # inline comment (needs leading space)
 *     key = "quoted # not a comment \"escapes\" \t \n"
 *     key = 'single quoted, literal'
 *     flag                         # bare boolean key == true
 *
 * `folder` starts a new server block; `port` and `route` apply to the
 * most recent folder. Relative paths are resolved against the directory
 * that contains the config file.
 */
#include "platform.h"
#include "config.h"
#include "theme.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================ options */

typedef enum {
    OPT_FOLDER, OPT_PORT, OPT_HOST, OPT_ROUTE, OPT_CONFIG, OPT_OPEN, OPT_DIR_LIST,
    OPT_SPA, OPT_WATCH, OPT_QUIET, OPT_VERBOSE, OPT_THEME, OPT_QR, OPT_AUTH,
    OPT_HEADER, OPT_CORS, OPT_CACHE, OPT_NO_TUI, OPT_NO_COLOR, OPT_TUI, OPT_COLOR,
    OPT_LIST, OPT_MAX_CONNS, OPT_VERSION, OPT_HELP
} OptId;

typedef enum { ARG_NONE, ARG_REQUIRED } ArgKind;

typedef struct {
    const char *name;   /* long CLI name, without "--" */
    char        shrt;   /* short CLI flag or 0 */
    ArgKind     arg;
    OptId       id;
} CliOpt;

static const CliOpt CLI_OPTS[] = {
    { "folder",      'f', ARG_REQUIRED, OPT_FOLDER },
    { "port",        'p', ARG_REQUIRED, OPT_PORT },
    { "host",        'b', ARG_REQUIRED, OPT_HOST },
    { "bind",         0,  ARG_REQUIRED, OPT_HOST },
    { "route",       'r', ARG_REQUIRED, OPT_ROUTE },
    { "config",      'c', ARG_REQUIRED, OPT_CONFIG },
    { "open",        'o', ARG_NONE,     OPT_OPEN },
    { "dir-list",    'd', ARG_NONE,     OPT_DIR_LIST },
    { "spa",         's', ARG_NONE,     OPT_SPA },
    { "watch",       'w', ARG_NONE,     OPT_WATCH },
    { "live-reload",  0,  ARG_NONE,     OPT_WATCH },
    { "quiet",       'q', ARG_NONE,     OPT_QUIET },
    { "verbose",     'v', ARG_NONE,     OPT_VERBOSE },
    { "theme",       't', ARG_REQUIRED, OPT_THEME },
    { "qr",           0,  ARG_NONE,     OPT_QR },
    { "auth",        'a', ARG_REQUIRED, OPT_AUTH },
    { "header",      'H', ARG_REQUIRED, OPT_HEADER },
    { "cors",         0,  ARG_NONE,     OPT_CORS },
    { "cache",        0,  ARG_NONE,     OPT_CACHE },
    { "no-tui",       0,  ARG_NONE,     OPT_NO_TUI },
    { "no-color",     0,  ARG_NONE,     OPT_NO_COLOR },
    { "list",         0,  ARG_NONE,     OPT_LIST },
    { "max-conns",    0,  ARG_REQUIRED, OPT_MAX_CONNS },
    { "version",     'V', ARG_NONE,     OPT_VERSION },
    { "help",        'h', ARG_NONE,     OPT_HELP },
};

typedef struct {
    const char *key;
    OptId       id;
    bool        boolean;
} ConfKey;

static const ConfKey CONF_KEYS[] = {
    { "folder",      OPT_FOLDER,    false },
    { "root",        OPT_FOLDER,    false },
    { "port",        OPT_PORT,      false },
    { "host",        OPT_HOST,      false },
    { "bind",        OPT_HOST,      false },
    { "route",       OPT_ROUTE,     false },
    { "open",        OPT_OPEN,      true },
    { "dir_list",    OPT_DIR_LIST,  true },
    { "dirlist",     OPT_DIR_LIST,  true },
    { "spa",         OPT_SPA,       true },
    { "watch",       OPT_WATCH,     true },
    { "live_reload", OPT_WATCH,     true },
    { "quiet",       OPT_QUIET,     true },
    { "verbose",     OPT_VERBOSE,   true },
    { "theme",       OPT_THEME,     false },
    { "qr",          OPT_QR,        true },
    { "auth",        OPT_AUTH,      false },
    { "header",      OPT_HEADER,    false },
    { "cors",        OPT_CORS,      true },
    { "cache",       OPT_CACHE,     true },
    { "tui",         OPT_TUI,       true },
    { "color",       OPT_COLOR,     true },
    { "max_conns",   OPT_MAX_CONNS, false },
};

typedef struct {
    long        current_site;  /* index of the most recent folder, -1 if none */
    long        pending_port;  /* --port seen before any --folder, -1 if none */
    const char *base_dir;      /* relative path base, NULL = cwd */
    bool        from_file;
} ParseCtx;

/* ================================================================ lifecycle */

Config *config_new(void) {
    Config *cfg = xcalloc(1, sizeof(*cfg));
    atomic_init(&cfg->refs, 1);
    cfg->host = xstrdup(DEFAULT_HOST);
    cfg->theme_id = theme_default_id();
    cfg->max_conns = DEFAULT_MAX_CONNS;
    return cfg;
}

void config_retain(Config *cfg) {
    if (cfg) atomic_fetch_add_explicit(&cfg->refs, 1, memory_order_relaxed);
}

void config_release(Config *cfg) {
    if (!cfg) return;
    if (atomic_fetch_sub_explicit(&cfg->refs, 1, memory_order_acq_rel) != 1) return;

    for (size_t i = 0; i < cfg->nsites; i++) {
        Site *s = &cfg->sites[i];
        free(s->folder);
        free(s->root_real);
        for (size_t r = 0; r < s->nroutes; r++) {
            free(s->routes[r].mount);
            free(s->routes[r].source);
            free(s->routes[r].source_real);
        }
        free(s->routes);
    }
    free(cfg->sites);
    for (size_t i = 0; i < cfg->nheaders; i++) {
        free(cfg->headers[i].name);
        free(cfg->headers[i].value);
    }
    free(cfg->headers);
    free(cfg->host);
    free(cfg->auth);
    free(cfg->auth_expected);
    free(cfg->config_path);
    free(cfg);
}

/* ================================================================ helpers */

static char *resolve_user_path(const ParseCtx *ctx, const char *value) {
    if (value[0] == '~' && (value[1] == '/' || value[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && *home) {
            size_t n = strlen(home) + strlen(value) + 1;
            char *out = xmalloc(n);
            snprintf(out, n, "%s%s", home, value + 1);
            return out;
        }
    }
    if (value[0] == '/' || !ctx->base_dir) return xstrdup(value);

    size_t n = strlen(ctx->base_dir) + strlen(value) + 2;
    char *out = xmalloc(n);
    snprintf(out, n, "%s/%s", ctx->base_dir, value);
    return out;
}

static long add_site(Config *cfg, ParseCtx *ctx, const char *folder) {
    cfg->sites = xrealloc(cfg->sites, (cfg->nsites + 1) * sizeof(Site));
    Site *s = &cfg->sites[cfg->nsites];
    memset(s, 0, sizeof(*s));
    s->folder = resolve_user_path(ctx, folder);
    if (ctx->pending_port > 0) {
        s->port = (int)ctx->pending_port;
        s->port_set = true;
        ctx->pending_port = -1;
    }
    ctx->current_site = (long)cfg->nsites;
    return (long)cfg->nsites++;
}

static bool normalize_mount(const char *in, size_t len, char **out) {
    Buf b;
    buf_init(&b);
    if (len == 0 || in[0] != '/') buf_putc(&b, '/');
    buf_append(&b, in, len);
    if (b.oom) {
        buf_free(&b);
        return false;
    }
    bool trailing;
    if (!path_normalize(b.data, &trailing)) {
        buf_free(&b);
        return false;
    }
    *out = xstrdup(b.data);
    buf_free(&b);
    return true;
}

static bool add_route(Config *cfg, ParseCtx *ctx, const char *spec, char *err, size_t errsz) {
    if (ctx->current_site < 0) {
        snprintf(err, errsz, "route '%s' must come after a folder", spec);
        return false;
    }
    const char *eq = strchr(spec, '=');
    if (!eq || eq == spec || eq[1] == '\0') {
        snprintf(err, errsz, "invalid route '%s' (expected /mount=./folder)", spec);
        return false;
    }
    char *mount = NULL;
    if (!normalize_mount(spec, (size_t)(eq - spec), &mount)) {
        snprintf(err, errsz, "invalid route mount in '%s' ('..' is not allowed)", spec);
        return false;
    }
    if (str_starts_with(mount, "/__localfs")) {
        free(mount);
        snprintf(err, errsz, "route mount '/__localfs' is reserved");
        return false;
    }
    Site *s = &cfg->sites[ctx->current_site];
    s->routes = xrealloc(s->routes, (s->nroutes + 1) * sizeof(Route));
    Route *r = &s->routes[s->nroutes++];
    r->mount = mount;
    r->source = resolve_user_path(ctx, eq + 1);
    r->source_real = NULL;
    return true;
}

static bool is_tchar(unsigned char c) {
    return isalnum(c) || strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

static bool add_header(Config *cfg, const char *spec, char *err, size_t errsz) {
    const char *colon = strchr(spec, ':');
    if (!colon || colon == spec) {
        snprintf(err, errsz, "invalid header '%s' (expected \"Name: value\")", spec);
        return false;
    }
    for (const char *p = spec; p < colon; p++) {
        if (!is_tchar((unsigned char)*p)) {
            snprintf(err, errsz, "invalid character in header name '%.*s'", (int)(colon - spec), spec);
            return false;
        }
    }
    const char *v = colon + 1;
    while (*v == ' ' || *v == '\t') v++;
    for (const char *p = v; *p; p++) {
        if ((unsigned char)*p < 0x20 && *p != '\t') {
            snprintf(err, errsz, "header value for '%.*s' contains control characters",
                     (int)(colon - spec), spec);
            return false;
        }
    }
    char *name = xstrndup(spec, (size_t)(colon - spec));
    static const char *const forbidden[] = {
        "content-length", "transfer-encoding", "connection", "keep-alive", "upgrade", "date"
    };
    for (size_t i = 0; i < LF_ARRAY_LEN(forbidden); i++) {
        if (str_ieq(name, forbidden[i])) {
            snprintf(err, errsz, "header '%s' is managed by the server and cannot be overridden", name);
            free(name);
            return false;
        }
    }
    char *value = xstrdup(v);
    str_trim(value);
    cfg->headers = xrealloc(cfg->headers, (cfg->nheaders + 1) * sizeof(Header));
    cfg->headers[cfg->nheaders].name = name;
    cfg->headers[cfg->nheaders].value = value;
    cfg->nheaders++;
    return true;
}

static bool load_file_ctx(Config *cfg, ParseCtx *outer, const char *path, char *err, size_t errsz);

/* Apply one option. `value` is NULL for CLI boolean flags. */
static bool apply_opt(Config *cfg, ParseCtx *ctx, OptId id, const char *value, char *err, size_t errsz) {
    bool bval = true;
    if (value && ctx->from_file) {
        switch (id) {
            case OPT_OPEN: case OPT_DIR_LIST: case OPT_SPA: case OPT_WATCH: case OPT_QUIET:
            case OPT_VERBOSE: case OPT_QR: case OPT_CORS: case OPT_CACHE: case OPT_TUI:
            case OPT_COLOR:
                if (!str_parse_bool(value, &bval)) {
                    snprintf(err, errsz, "expected a boolean (true/false/yes/no/on/off/1/0), got '%s'", value);
                    return false;
                }
                break;
            default:
                break;
        }
    }

    switch (id) {
        case OPT_FOLDER:
            if (!*value) {
                snprintf(err, errsz, "folder path must not be empty");
                return false;
            }
            add_site(cfg, ctx, value);
            return true;

        case OPT_PORT: {
            long port;
            if (!str_parse_long(value, 1, 65535, &port)) {
                snprintf(err, errsz, "invalid port '%s' (expected 1-65535)", value);
                return false;
            }
            if (ctx->current_site < 0) {
                ctx->pending_port = port;
            } else {
                cfg->sites[ctx->current_site].port = (int)port;
                cfg->sites[ctx->current_site].port_set = true;
            }
            return true;
        }

        case OPT_HOST:
            if (!*value) {
                snprintf(err, errsz, "host must not be empty");
                return false;
            }
            free(cfg->host);
            cfg->host = xstrdup(value);
            return true;

        case OPT_ROUTE:
            return add_route(cfg, ctx, value, err, errsz);

        case OPT_CONFIG:
            if (ctx->from_file) {
                snprintf(err, errsz, "nested config files are not supported");
                return false;
            }
            return load_file_ctx(cfg, ctx, value, err, errsz);

        case OPT_THEME: {
            int t = theme_find(value);
            if (t < 0) {
                snprintf(err, errsz, "unknown theme '%s' (available: %s)", value, theme_list());
                return false;
            }
            cfg->theme_id = t;
            cfg->theme_set = true;
            return true;
        }

        case OPT_AUTH: {
            const char *colon = strchr(value, ':');
            if (!colon || colon == value) {
                snprintf(err, errsz, "auth must be in the form user:password");
                return false;
            }
            free(cfg->auth);
            cfg->auth = xstrdup(value);
            return true;
        }

        case OPT_HEADER:
            return add_header(cfg, value, err, errsz);

        case OPT_MAX_CONNS: {
            long n;
            if (!str_parse_long(value, 1, 100000, &n)) {
                snprintf(err, errsz, "invalid max-conns '%s' (expected 1-100000)", value);
                return false;
            }
            cfg->max_conns = n;
            return true;
        }

        case OPT_OPEN:     cfg->open_browser = bval; return true;
        case OPT_DIR_LIST: cfg->dir_list = bval;     return true;
        case OPT_SPA:      cfg->spa = bval;          return true;
        case OPT_WATCH:    cfg->watch = bval;        return true;
        case OPT_QUIET:    cfg->quiet = bval;        return true;
        case OPT_VERBOSE:  cfg->verbose = bval;      return true;
        case OPT_QR:       cfg->qr = bval;           return true;
        case OPT_CORS:     cfg->cors = bval;         return true;
        case OPT_CACHE:    cfg->cache = bval;        return true;
        case OPT_NO_TUI:   cfg->no_tui = true;       return true;
        case OPT_NO_COLOR: cfg->no_color = true;     return true;
        case OPT_TUI:      cfg->no_tui = !bval;      return true;
        case OPT_COLOR:    cfg->no_color = !bval;    return true;
        case OPT_LIST:     cfg->list_only = true;    return true;

        case OPT_VERSION:
        case OPT_HELP:
            return true;
    }
    return true;
}

/* ================================================================ conf file */

static size_t edit_distance(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 32 || lb > 32) return 99;
    size_t row[33];
    for (size_t j = 0; j <= lb; j++) row[j] = j;
    for (size_t i = 1; i <= la; i++) {
        size_t prev = row[0];
        row[0] = i;
        for (size_t j = 1; j <= lb; j++) {
            size_t tmp = row[j];
            size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
            row[j] = LF_MIN(LF_MIN(row[j] + 1, row[j - 1] + 1), prev + cost);
            prev = tmp;
        }
    }
    return row[lb];
}

static void conf_error(char *err, size_t errsz, const char *path, int line, int col,
                       const char *text, const char *msg) {
    char shown[160];
    size_t i = 0;
    for (; text[i] && i + 1 < sizeof(shown); i++) {
        unsigned char c = (unsigned char)text[i];
        shown[i] = c == '\t' ? ' ' : (c < 0x20 ? '?' : (char)c);
    }
    shown[i] = '\0';
    int caret = col - 1;
    if (caret < 0) caret = 0;
    if ((size_t)caret > i) caret = (int)i;
    snprintf(err, errsz, "%s:%d:%d: %s\n      %s\n      %*s^", path, line, col, msg, shown, caret, "");
}

static bool load_file_ctx(Config *cfg, ParseCtx *outer, const char *path, char *err, size_t errsz) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(err, errsz, "cannot open config file '%s': %s", path, strerror(errno));
        return false;
    }

    char real[PATH_MAX];
    char base[PATH_MAX];
    if (!realpath(path, real)) str_copy(real, sizeof(real), path);
    str_copy(base, sizeof(base), real);
    char *slash = strrchr(base, '/');
    if (slash) {
        if (slash == base) slash[1] = '\0';
        else *slash = '\0';
    } else {
        str_copy(base, sizeof(base), ".");
    }

    free(cfg->config_path);
    cfg->config_path = xstrdup(real);

    ParseCtx ctx = *outer;
    ctx.base_dir = base;
    ctx.from_file = true;
    ctx.current_site = -1;

    char *line = NULL;
    size_t linecap = 0;
    ssize_t linelen;
    int lineno = 0;
    bool ok = true;
    Buf val;
    buf_init(&val);

    while ((linelen = getline(&line, &linecap, fp)) >= 0) {
        lineno++;
        while (linelen > 0 && (line[linelen - 1] == '\n' || line[linelen - 1] == '\r')) {
            line[--linelen] = '\0';
        }
        if ((size_t)linelen != strlen(line)) {
            conf_error(err, errsz, path, lineno, (int)strlen(line) + 1, line, "NUL byte in config line");
            ok = false;
            break;
        }
        char *text = line;
        if (lineno == 1 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
            (unsigned char)text[2] == 0xBF) {
            text += 3;
        }

        char *p = text;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#' || *p == ';') continue;

        char *key_start = p;
        while (isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.') p++;
        size_t key_len = (size_t)(p - key_start);
        int key_col = (int)(key_start - text) + 1;
        if (key_len == 0) {
            conf_error(err, errsz, path, lineno, key_col, text, "expected a setting name");
            ok = false;
            break;
        }
        char key[64];
        if (key_len >= sizeof(key)) key_len = sizeof(key) - 1;
        for (size_t i = 0; i < key_len; i++) {
            char c = (char)tolower((unsigned char)key_start[i]);
            key[i] = c == '-' ? '_' : c;
        }
        key[key_len] = '\0';

        while (*p == ' ' || *p == '\t') p++;

        bool has_value = false;
        int value_col = (int)(p - text) + 1;
        buf_reset(&val);
        buf_puts(&val, "");

        if (*p == '=') {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            value_col = (int)(p - text) + 1;
            has_value = true;

            if (*p == '"' || *p == '\'') {
                char quote = *p;
                char *open = p++;
                bool closed = false;
                while (*p) {
                    if (*p == quote) {
                        closed = true;
                        p++;
                        break;
                    }
                    if (quote == '"' && *p == '\\') {
                        p++;
                        char e = *p;
                        char outc;
                        switch (e) {
                            case 'n': outc = '\n'; break;
                            case 't': outc = '\t'; break;
                            case '\\': outc = '\\'; break;
                            case '"': outc = '"'; break;
                            case '\'': outc = '\''; break;
                            case '#': outc = '#'; break;
                            default: {
                                char msg[64];
                                snprintf(msg, sizeof(msg), "unknown escape sequence '\\%c'", e ? e : ' ');
                                conf_error(err, errsz, path, lineno, (int)(p - text), text, msg);
                                ok = false;
                                goto done;
                            }
                        }
                        buf_putc(&val, outc);
                        p++;
                        continue;
                    }
                    buf_putc(&val, *p++);
                }
                if (!closed) {
                    conf_error(err, errsz, path, lineno, (int)(open - text) + 1, text,
                               "unterminated quoted string");
                    ok = false;
                    break;
                }
                while (*p == ' ' || *p == '\t') p++;
                if (*p && *p != '#' && *p != ';') {
                    conf_error(err, errsz, path, lineno, (int)(p - text) + 1, text,
                               "unexpected text after closing quote");
                    ok = false;
                    break;
                }
            } else {
                char *start = p;
                while (*p) {
                    if ((*p == '#' || *p == ';') && (p == start || p[-1] == ' ' || p[-1] == '\t')) break;
                    p++;
                }
                char *end = p;
                while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
                buf_append(&val, start, (size_t)(end - start));
            }
        } else if (*p != '\0' && *p != '#' && *p != ';') {
            char msg[128];
            snprintf(msg, sizeof(msg), "expected '=' after '%s'", key);
            conf_error(err, errsz, path, lineno, (int)(p - text) + 1, text, msg);
            ok = false;
            break;
        }

        const ConfKey *ck = NULL;
        for (size_t i = 0; i < LF_ARRAY_LEN(CONF_KEYS); i++) {
            if (strcmp(CONF_KEYS[i].key, key) == 0) {
                ck = &CONF_KEYS[i];
                break;
            }
        }
        if (!ck) {
            char msg[160];
            const char *best = NULL;
            size_t best_d = 3;
            for (size_t i = 0; i < LF_ARRAY_LEN(CONF_KEYS); i++) {
                size_t d = edit_distance(key, CONF_KEYS[i].key);
                if (d < best_d) {
                    best_d = d;
                    best = CONF_KEYS[i].key;
                }
            }
            if (best) snprintf(msg, sizeof(msg), "unknown setting '%s' (did you mean '%s'?)", key, best);
            else snprintf(msg, sizeof(msg), "unknown setting '%s'", key);
            conf_error(err, errsz, path, lineno, key_col, text, msg);
            ok = false;
            break;
        }

        if (!has_value && !ck->boolean) {
            char msg[128];
            snprintf(msg, sizeof(msg), "setting '%s' requires a value", key);
            conf_error(err, errsz, path, lineno, key_col, text, msg);
            ok = false;
            break;
        }

        char detail[512];
        if (!apply_opt(cfg, &ctx, ck->id, has_value ? val.data : "true", detail, sizeof(detail))) {
            conf_error(err, errsz, path, lineno, has_value ? value_col : key_col, text, detail);
            ok = false;
            break;
        }
    }

done:
    free(line);
    buf_free(&val);
    fclose(fp);

    if (ok) {
        if (ctx.current_site >= 0) outer->current_site = ctx.current_site;
        outer->pending_port = ctx.pending_port;
    }
    return ok;
}

bool config_load_file(Config *cfg, const char *path, char *err, size_t errsz) {
    ParseCtx ctx = { (long)cfg->nsites - 1, -1, NULL, false };
    return load_file_ctx(cfg, &ctx, path, err, errsz);
}

/* ================================================================ argv */

static const CliOpt *find_long(const char *name, size_t len) {
    for (size_t i = 0; i < LF_ARRAY_LEN(CLI_OPTS); i++) {
        if (strlen(CLI_OPTS[i].name) == len && strncmp(CLI_OPTS[i].name, name, len) == 0) {
            return &CLI_OPTS[i];
        }
    }
    return NULL;
}

static const CliOpt *find_short(char c) {
    for (size_t i = 0; i < LF_ARRAY_LEN(CLI_OPTS); i++) {
        if (CLI_OPTS[i].shrt == c) return &CLI_OPTS[i];
    }
    return NULL;
}

/*
 * Walk argv, invoking `fn` for every option/positional. Shared by the
 * pre-scan and the real parse so both agree on argument boundaries.
 */
typedef bool (*ArgFn)(void *ud, const CliOpt *opt, const char *value, char *err, size_t errsz);

static bool walk_args(int argc, char **argv, ArgFn fn, void *ud, char *err, size_t errsz) {
    static const CliOpt positional = { "folder", 0, ARG_REQUIRED, OPT_FOLDER };
    bool only_positional = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (only_positional || a[0] != '-' || a[1] == '\0') {
            if (!fn(ud, &positional, a, err, errsz)) return false;
            continue;
        }
        if (strcmp(a, "--") == 0) {
            only_positional = true;
            continue;
        }

        if (a[1] == '-') {
            const char *name = a + 2;
            const char *eq = strchr(name, '=');
            size_t len = eq ? (size_t)(eq - name) : strlen(name);
            const CliOpt *opt = find_long(name, len);
            if (!opt) {
                snprintf(err, errsz, "unknown option '--%.*s' (try --help)", (int)len, name);
                return false;
            }
            const char *value = NULL;
            if (opt->arg == ARG_REQUIRED) {
                if (eq) value = eq + 1;
                else if (i + 1 < argc) value = argv[++i];
                else {
                    snprintf(err, errsz, "option '--%s' requires a value", opt->name);
                    return false;
                }
            } else if (eq) {
                snprintf(err, errsz, "option '--%s' does not take a value", opt->name);
                return false;
            }
            if (!fn(ud, opt, value, err, errsz)) return false;
            continue;
        }

        /* Short options, possibly bundled: -odw, -p8080, -p 8080 */
        for (const char *c = a + 1; *c; c++) {
            const CliOpt *opt = find_short(*c);
            if (!opt) {
                snprintf(err, errsz, "unknown option '-%c' (try --help)", *c);
                return false;
            }
            const char *value = NULL;
            if (opt->arg == ARG_REQUIRED) {
                if (c[1]) value = c + 1;
                else if (i + 1 < argc) value = argv[++i];
                else {
                    snprintf(err, errsz, "option '-%c' requires a value", *c);
                    return false;
                }
                if (!fn(ud, opt, value, err, errsz)) return false;
                break;
            }
            if (!fn(ud, opt, NULL, err, errsz)) return false;
        }
    }
    return true;
}

typedef struct {
    bool has_config;
    bool has_folder;
    bool help;
    bool version;
} PreScan;

static bool prescan_fn(void *ud, const CliOpt *opt, const char *value, char *err, size_t errsz) {
    (void)value; (void)err; (void)errsz;
    PreScan *ps = ud;
    if (opt->id == OPT_CONFIG) ps->has_config = true;
    if (opt->id == OPT_FOLDER) ps->has_folder = true;
    if (opt->id == OPT_HELP) ps->help = true;
    if (opt->id == OPT_VERSION) ps->version = true;
    return true;
}

typedef struct {
    Config  *cfg;
    ParseCtx ctx;
} ParseState;

static bool parse_fn(void *ud, const CliOpt *opt, const char *value, char *err, size_t errsz) {
    ParseState *ps = ud;
    return apply_opt(ps->cfg, &ps->ctx, opt->id, value, err, errsz);
}

CfgStatus config_from_args(int argc, char **argv, Config **out, char *err, size_t errsz) {
    *out = NULL;
    PreScan pre = { false, false, false, false };
    if (!walk_args(argc, argv, prescan_fn, &pre, err, errsz)) return CFG_ERROR;

    if (pre.help) {
        config_print_help(argc > 0 ? argv[0] : LOCALFS_NAME);
        return CFG_EXIT_SUCCESS;
    }
    if (pre.version) {
        printf("%s %s\n", LOCALFS_NAME, LOCALFS_VERSION);
        return CFG_EXIT_SUCCESS;
    }

    ParseState ps;
    ps.cfg = config_new();
    ps.ctx.current_site = -1;
    ps.ctx.pending_port = -1;
    ps.ctx.base_dir = NULL;
    ps.ctx.from_file = false;

    if (!pre.has_config && !pre.has_folder && access("server.conf", R_OK) == 0) {
        if (!load_file_ctx(ps.cfg, &ps.ctx, "server.conf", err, errsz)) {
            config_release(ps.cfg);
            return CFG_ERROR;
        }
    }

    if (!walk_args(argc, argv, parse_fn, &ps, err, errsz)) {
        config_release(ps.cfg);
        return CFG_ERROR;
    }

    if (ps.cfg->nsites == 0) add_site(ps.cfg, &ps.ctx, ".");
    if (ps.cfg->quiet) ps.cfg->verbose = false;

    *out = ps.cfg;
    return CFG_OK;
}

/* ================================================================ validation */

static bool resolve_host(Config *cfg, char *err, size_t errsz) {
    char host[256];
    str_copy(host, sizeof(host), cfg->host);
    size_t hl = strlen(host);
    if (hl >= 2 && host[0] == '[' && host[hl - 1] == ']') {
        memmove(host, host + 1, hl - 2);
        host[hl - 2] = '\0';
    }

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    int rc = getaddrinfo(host, "0", &hints, &res);
    if (rc != 0 || !res) {
        snprintf(err, errsz, "cannot resolve host '%s': %s", cfg->host, gai_strerror(rc));
        return false;
    }

    struct addrinfo *pick = res;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET) {
            pick = ai;
            break;
        }
    }
    memset(&cfg->addr, 0, sizeof(cfg->addr));
    memcpy(&cfg->addr, pick->ai_addr, pick->ai_addrlen);
    cfg->addr_len = (socklen_t)pick->ai_addrlen;

    if (pick->ai_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)pick->ai_addr;
        cfg->wildcard = sin->sin_addr.s_addr == htonl(INADDR_ANY);
    } else if (pick->ai_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)pick->ai_addr;
        cfg->wildcard = memcmp(&sin6->sin6_addr, &in6addr_any, sizeof(in6addr_any)) == 0;
    } else {
        freeaddrinfo(res);
        snprintf(err, errsz, "host '%s' has an unsupported address family", cfg->host);
        return false;
    }
    freeaddrinfo(res);
    return true;
}

bool config_validate(Config *cfg, char *err, size_t errsz) {
    if (!resolve_host(cfg, err, errsz)) return false;

    int next_port = DEFAULT_PORT;
    for (size_t i = 0; i < cfg->nsites; i++) {
        Site *s = &cfg->sites[i];
        char real[PATH_MAX];
        struct stat st;

        if (!realpath(s->folder, real)) {
            snprintf(err, errsz, "folder '%s' cannot be resolved: %s", s->folder, strerror(errno));
            return false;
        }
        if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            snprintf(err, errsz, "'%s' is not a directory", s->folder);
            return false;
        }
        free(s->root_real);
        s->root_real = xstrdup(real);

        if (!s->port_set) s->port = next_port;
        if (s->port < 1 || s->port > 65535) {
            snprintf(err, errsz, "folder '%s' has no free default port", s->folder);
            return false;
        }
        next_port = s->port + 1;

        for (size_t r = 0; r < s->nroutes; r++) {
            Route *rt = &s->routes[r];
            if (!realpath(rt->source, real)) {
                snprintf(err, errsz, "route source '%s' cannot be resolved: %s", rt->source, strerror(errno));
                return false;
            }
            if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
                snprintf(err, errsz, "route source '%s' is not a directory", rt->source);
                return false;
            }
            free(rt->source_real);
            rt->source_real = xstrdup(real);
        }
    }

    for (size_t i = 0; i < cfg->nsites; i++) {
        for (size_t j = i + 1; j < cfg->nsites; j++) {
            if (cfg->sites[i].port == cfg->sites[j].port) {
                snprintf(err, errsz, "port %d is assigned to both '%s' and '%s'", cfg->sites[i].port,
                         cfg->sites[i].folder, cfg->sites[j].folder);
                return false;
            }
        }
    }

    free(cfg->auth_expected);
    cfg->auth_expected = NULL;
    if (cfg->auth) {
        size_t n = strlen(cfg->auth);
        size_t cap = ((n + 2) / 3) * 4 + 1;
        cfg->auth_expected = xmalloc(cap);
        base64_encode((const unsigned char *)cfg->auth, n, cfg->auth_expected, cap);
    }
    return true;
}

/* ================================================================ display */

void config_display_host(const Config *cfg, char *out, size_t outsz) {
    if (cfg->wildcard || str_ieq(cfg->host, "localhost")) {
        str_copy(out, outsz, "localhost");
    } else if (strchr(cfg->host, ':') && cfg->host[0] != '[') {
        snprintf(out, outsz, "[%s]", cfg->host);
    } else {
        str_copy(out, outsz, cfg->host);
    }
}

void config_feature_tags(const Config *cfg, char *out, size_t outsz) {
    const char *tags[12];
    int n = 0;
    if (cfg->spa) tags[n++] = "spa";
    if (cfg->watch) tags[n++] = "live-reload";
    if (cfg->dir_list) tags[n++] = "dir-list";
    if (cfg->cors) tags[n++] = "cors";
    if (cfg->cache) tags[n++] = "cache";
    if (cfg->auth) tags[n++] = "auth";
    if (cfg->nheaders) tags[n++] = "headers";
    size_t o = 0;
    out[0] = '\0';
    for (int i = 0; i < n && o < outsz; i++) {
        o += (size_t)snprintf(out + o, outsz - o, "%s%s", i ? " · " : "", tags[i]);
    }
}

void config_print_help(const char *prog) {
    const char *p = strrchr(prog, '/');
    p = p ? p + 1 : prog;
    printf(
        "%s %s — zero-dependency local static file server\n"
        "\n"
        "USAGE\n"
        "  %s [options] [folder...]\n"
        "\n"
        "SERVING\n"
        "  -f, --folder PATH       Serve PATH (repeatable; positional args work too)\n"
        "  -p, --port PORT         Port for the most recent folder (default 8080, then +1)\n"
        "  -b, --host HOST         Interface to bind (default 127.0.0.1; 0.0.0.0 / :: for LAN)\n"
        "  -r, --route /URL=PATH   Mount PATH at /URL on the most recent folder\n"
        "  -c, --config FILE       Load settings from FILE (./server.conf is auto-loaded)\n"
        "\n"
        "DEVELOPER FEATURES\n"
        "  -s, --spa               Serve /index.html for unknown extension-less routes\n"
        "  -w, --watch             Live reload browsers on file changes (alias --live-reload)\n"
        "  -d, --dir-list          Styled directory listings when no index.html exists\n"
        "      --qr                Show a QR code for the LAN URL (with --host 0.0.0.0)\n"
        "  -o, --open              Open the site in your default browser\n"
        "      --cors              Send permissive CORS headers and answer preflights\n"
        "      --cache             Cache-Control: public, max-age=3600 (default: no-cache)\n"
        "  -a, --auth USER:PASS    Require HTTP Basic authentication\n"
        "  -H, --header 'K: V'     Add a response header (repeatable)\n"
        "      --max-conns N       Concurrent connection limit (default %d)\n"
        "\n"
        "INTERFACE\n"
        "  -t, --theme NAME        %s\n"
        "      --no-tui            Plain log output instead of the interactive TUI\n"
        "      --no-color          Disable colours (also honours NO_COLOR)\n"
        "  -q, --quiet             Errors only (implies --no-tui)\n"
        "  -v, --verbose           Include client addresses and watcher details\n"
        "      --list              Print the resolved configuration and port status\n"
        "  -V, --version           Print version\n"
        "  -h, --help              Show this help\n"
        "\n"
        "TUI HOTKEYS\n"
        "  o open   c clear   r reload config   t theme   p pause   s QR   ? help   q quit\n"
        "  ↑/↓ j/k scroll   PgUp/PgDn page   g/G top/bottom\n"
        "\n"
        "EXAMPLES\n"
        "  %s                              serve ./ on http://127.0.0.1:8080\n"
        "  %s ./dist --spa --watch         SPA with live reload\n"
        "  %s -b 0.0.0.0 --qr ./site       share on your LAN with a QR code\n"
        "  %s ./a -p 3000 ./b -p 3001      two sites at once\n",
        LOCALFS_NAME, LOCALFS_VERSION, p, DEFAULT_MAX_CONNS, theme_list(), p, p, p, p);
}
