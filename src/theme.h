/*
 * theme.h - colour themes for the TUI and CLI output.
 *
 * Themes are defined as 24-bit palettes keyed by semantic role. At
 * activation time escape sequences are precomputed for the detected
 * terminal colour depth (TrueColor or xterm-256), so rendering never
 * formats colour codes on the hot path.
 */
#ifndef LOCALFS_THEME_H
#define LOCALFS_THEME_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    COLOR_MODE_NONE = 0, /* no escape sequences at all (pipes, dumb terms) */
    COLOR_MODE_256,
    COLOR_MODE_TRUE
} ColorMode;

typedef enum {
    R_BG = 0,
    R_SURFACE,
    R_OVERLAY,
    R_MUTED,
    R_SUBTEXT,
    R_TEXT,
    R_ACCENT,
    R_BLUE,
    R_CYAN,
    R_GREEN,
    R_YELLOW,
    R_ORANGE,
    R_RED,
    R_MAGENTA,
    R_ROLE_COUNT
} Role;

typedef struct {
    const char *name;
    const char *label;
    bool        mono;
    uint32_t    rgb[R_ROLE_COUNT];
} ThemeDef;

int             theme_count(void);
const ThemeDef *theme_get(int id);
int             theme_find(const char *name);   /* -1 when unknown */
const char     *theme_list(void);               /* "catppuccin, dracula, ..." */
int             theme_default_id(void);
int             theme_mono_id(void);

/* Inspect environment (NO_COLOR, COLORTERM, TERM) for colour support. */
ColorMode theme_detect_mode(bool is_tty);

/* Activate a theme for the given output mode. Main-thread only. */
void        theme_activate(int id, ColorMode mode);
int         theme_active_id(void);
const char *theme_active_name(void);
bool        theme_is_mono(void);
bool        theme_styled(void);   /* any escapes at all? */

const char *th_fg(Role r);
const char *th_bg(Role r);
const char *th_reset(void);
const char *th_bold(void);
const char *th_dim(void);
const char *th_underline(void);
const char *th_reverse(void);

#endif /* LOCALFS_THEME_H */
