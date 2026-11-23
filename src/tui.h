/*
 * tui.h - full-screen terminal interface (raw termios + ANSI escapes).
 *
 * Rendering is diff-based: every frame is composed into per-row buffers
 * and only rows that changed are rewritten, inside a synchronized-update
 * block, with a single write(2). That keeps it flicker-free even while
 * requests stream in at thousands per second.
 */
#ifndef LOCALFS_TUI_H
#define LOCALFS_TUI_H

#include "qr.h"
#include "theme.h"
#include "utils.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char   local_url[192];
    char   lan_url[192];      /* "" when not reachable from the LAN */
    char   folder[PATH_MAX];  /* display form (~/...) */
    size_t nroutes;
    bool   has_qr;
    QrCode qr;
} SiteView;

typedef struct {
    SiteView   *sites;
    size_t      nsites;
    char        bind[256];    /* "0.0.0.0 · en0 192.168.1.4" */
    char        tags[160];    /* "spa · live-reload" */
    const char *watch_backend;
    int64_t     start_us;
    bool        wildcard;
} AppView;

typedef enum {
    TUI_NONE = 0,
    TUI_QUIT,
    TUI_OPEN,
    TUI_RELOAD,
    TUI_THEME
} TuiAction;

/* Enter raw mode + alternate screen. False if the terminal can't do it. */
bool      tui_enter(void);
/* Restore the terminal (idempotent). */
void      tui_leave(void);
/* Async-signal-safe restore for signal handlers (SIGTSTP, crashes). */
void      tui_restore_signal_safe(void);
/* Re-enter raw mode after SIGCONT. */
void      tui_resume(void);
bool      tui_active(void);

void      tui_on_resize(void);
void      tui_invalidate(void);
void      tui_render(const AppView *view);
TuiAction tui_read_input(const AppView *view);
void      tui_toast(Role role, const char *fmt, ...) LF_PRINTF(2, 3);
/* Show the QR panel for `site` (-1 hides it). */
void      tui_show_qr(int site);

#endif /* LOCALFS_TUI_H */
