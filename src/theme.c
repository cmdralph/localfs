/*
 * theme.c - palettes and escape-sequence precomputation.
 */
#include "platform.h"
#include "theme.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Role order: BG, SURFACE, OVERLAY, MUTED, SUBTEXT, TEXT, ACCENT,
 *             BLUE, CYAN, GREEN, YELLOW, ORANGE, RED, MAGENTA
 */
static const ThemeDef THEMES[] = {
    { "catppuccin", "Catppuccin Mocha", false, {
        0x1e1e2e, 0x313244, 0x45475a, 0x7f849c, 0xa6adc8, 0xcdd6f4, 0xcba6f7,
        0x89b4fa, 0x94e2d5, 0xa6e3a1, 0xf9e2af, 0xfab387, 0xf38ba8, 0xf5c2e7 } },
    { "dracula", "Dracula", false, {
        0x282a36, 0x44475a, 0x565a74, 0x6272a4, 0xbfc2d4, 0xf8f8f2, 0xbd93f9,
        0x8be9fd, 0x8be9fd, 0x50fa7b, 0xf1fa8c, 0xffb86c, 0xff5555, 0xff79c6 } },
    { "nord", "Nord", false, {
        0x2e3440, 0x3b4252, 0x434c5e, 0x616e88, 0xd8dee9, 0xeceff4, 0x88c0d0,
        0x81a1c1, 0x8fbcbb, 0xa3be8c, 0xebcb8b, 0xd08770, 0xbf616a, 0xb48ead } },
    { "gruvbox", "Gruvbox Dark", false, {
        0x282828, 0x3c3836, 0x504945, 0x928374, 0xd5c4a1, 0xebdbb2, 0xfe8019,
        0x83a598, 0x8ec07c, 0xb8bb26, 0xfabd2f, 0xfe8019, 0xfb4934, 0xd3869b } },
    { "mono", "Monochrome (NO_COLOR)", true, { 0 } },
};

#define THEME_COUNT ((int)LF_ARRAY_LEN(THEMES))

static struct {
    int       id;
    ColorMode mode;
    char      fg[R_ROLE_COUNT][24];
    char      bg[R_ROLE_COUNT][24];
} g_theme = { 0, COLOR_MODE_NONE, { { 0 } }, { { 0 } } };

int theme_count(void) {
    return THEME_COUNT;
}

const ThemeDef *theme_get(int id) {
    if (id < 0 || id >= THEME_COUNT) id = 0;
    return &THEMES[id];
}

int theme_find(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < THEME_COUNT; i++) {
        if (str_ieq(name, THEMES[i].name)) return i;
    }
    /* Friendly aliases. */
    if (str_ieq(name, "catppuccin-mocha") || str_ieq(name, "mocha")) return 0;
    if (str_ieq(name, "none") || str_ieq(name, "no-color") || str_ieq(name, "plain")) {
        return theme_mono_id();
    }
    return -1;
}

const char *theme_list(void) {
    static char list[128];
    if (!list[0]) {
        size_t o = 0;
        for (int i = 0; i < THEME_COUNT; i++) {
            o += (size_t)snprintf(list + o, sizeof(list) - o, "%s%s", i ? ", " : "", THEMES[i].name);
        }
    }
    return list;
}

int theme_default_id(void) {
    return 0;
}

int theme_mono_id(void) {
    return THEME_COUNT - 1;
}

ColorMode theme_detect_mode(bool is_tty) {
    if (!is_tty) return COLOR_MODE_NONE;
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return COLOR_MODE_NONE;

    const char *ct = getenv("COLORTERM");
    if (ct && (str_ieq(ct, "truecolor") || str_ieq(ct, "24bit"))) return COLOR_MODE_TRUE;

    const char *prog = getenv("TERM_PROGRAM");
    if (prog && (strcmp(prog, "iTerm.app") == 0 || strcmp(prog, "WezTerm") == 0 ||
                 strcmp(prog, "ghostty") == 0 || strcmp(prog, "vscode") == 0)) {
        return COLOR_MODE_TRUE;
    }
    return COLOR_MODE_256;
}

/* Map 24-bit colour to the nearest xterm-256 palette entry. */
static int rgb_to_256(uint32_t rgb) {
    int r = (int)((rgb >> 16) & 0xff), g = (int)((rgb >> 8) & 0xff), b = (int)(rgb & 0xff);
    static const int lv[6] = { 0, 95, 135, 175, 215, 255 };

#define CUBE_IDX(v) ((v) < 48 ? 0 : (v) < 115 ? 1 : ((v) - 35) / 40)
    int ri = CUBE_IDX(r), gi = CUBE_IDX(g), bi = CUBE_IDX(b);
#undef CUBE_IDX
    int cr = lv[ri], cg = lv[gi], cb = lv[bi];
    long cube_d = (long)(cr - r) * (cr - r) + (long)(cg - g) * (cg - g) + (long)(cb - b) * (cb - b);

    int avg = (r + g + b) / 3;
    int gray_i = avg > 238 ? 23 : (avg < 8 ? 0 : (avg - 8) / 10);
    int gv = 8 + 10 * gray_i;
    long gray_d = (long)(gv - r) * (gv - r) + (long)(gv - g) * (gv - g) + (long)(gv - b) * (gv - b);

    return gray_d < cube_d ? 232 + gray_i : 16 + 36 * ri + 6 * gi + bi;
}

void theme_activate(int id, ColorMode mode) {
    if (id < 0 || id >= THEME_COUNT) id = theme_default_id();
    g_theme.id = id;
    g_theme.mode = mode;

    const ThemeDef *t = &THEMES[id];
    for (int r = 0; r < R_ROLE_COUNT; r++) {
        g_theme.fg[r][0] = '\0';
        g_theme.bg[r][0] = '\0';
        if (mode == COLOR_MODE_NONE || t->mono) continue;

        uint32_t c = t->rgb[r];
        if (mode == COLOR_MODE_TRUE) {
            snprintf(g_theme.fg[r], sizeof(g_theme.fg[r]), "\x1b[38;2;%u;%u;%um",
                     (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
            snprintf(g_theme.bg[r], sizeof(g_theme.bg[r]), "\x1b[48;2;%u;%u;%um",
                     (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
        } else {
            int idx = rgb_to_256(c);
            snprintf(g_theme.fg[r], sizeof(g_theme.fg[r]), "\x1b[38;5;%dm", idx);
            snprintf(g_theme.bg[r], sizeof(g_theme.bg[r]), "\x1b[48;5;%dm", idx);
        }
    }
}

int theme_active_id(void) {
    return g_theme.id;
}

const char *theme_active_name(void) {
    return THEMES[g_theme.id].name;
}

bool theme_is_mono(void) {
    return THEMES[g_theme.id].mono || g_theme.mode == COLOR_MODE_NONE;
}

bool theme_styled(void) {
    return g_theme.mode != COLOR_MODE_NONE;
}

const char *th_fg(Role r) {
    return g_theme.fg[r];
}

const char *th_bg(Role r) {
    return g_theme.bg[r];
}

const char *th_reset(void) {
    return theme_styled() ? "\x1b[0m" : "";
}

const char *th_bold(void) {
    return theme_styled() ? "\x1b[1m" : "";
}

const char *th_dim(void) {
    return theme_styled() ? "\x1b[2m" : "";
}

const char *th_underline(void) {
    return theme_styled() ? "\x1b[4m" : "";
}

const char *th_reverse(void) {
    return theme_styled() ? "\x1b[7m" : "";
}
