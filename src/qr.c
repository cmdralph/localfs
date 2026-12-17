/*
 * qr.c - QR Code model 2 encoder following ISO/IEC 18004.
 *
 * Pipeline: byte-mode bit stream -> pad codewords -> Reed-Solomon ECC per
 * block -> interleave -> place in zig-zag order around function patterns
 * -> evaluate all 8 masks with the standard penalty rules -> keep best.
 */
#include "platform.h"
#include "qr.h"
#include "utils.h"

#include <stdlib.h>
#include <string.h>

static const int8_t ECC_CODEWORDS_PER_BLOCK[4][41] = {
    /* L */ { -1,  7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28,
              28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30 },
    /* M */ { -1, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26,
              26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28 },
    /* Q */ { -1, 13, 22, 18, 26, 18, 24, 18, 22, 20, 24, 28, 26, 24, 20, 30, 24, 28, 28, 26, 30,
              28, 30, 30, 30, 30, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30 },
    /* H */ { -1, 17, 28, 22, 16, 22, 28, 26, 26, 24, 28, 24, 28, 22, 24, 24, 30, 28, 28, 26, 28,
              30, 24, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30 },
};

static const int8_t NUM_ECC_BLOCKS[4][41] = {
    /* L */ { -1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9, 10, 12, 12,
              12, 13, 14, 15, 16, 17, 18, 19, 19, 20, 21, 22, 24, 25 },
    /* M */ { -1, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16, 17, 17, 18, 20,
              21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49 },
    /* Q */ { -1, 1, 1, 2, 2, 4, 4, 6, 6, 8, 8, 8, 10, 12, 16, 12, 17, 16, 18, 21, 20, 23, 23, 25,
              27, 29, 34, 34, 35, 38, 40, 43, 45, 48, 51, 53, 56, 59, 62, 65, 68 },
    /* H */ { -1, 1, 1, 2, 4, 4, 4, 5, 6, 8, 8, 11, 11, 16, 16, 18, 16, 19, 21, 25, 25, 25, 34, 30,
              32, 35, 37, 40, 42, 45, 48, 51, 54, 57, 60, 63, 66, 70, 74, 77, 81 },
};

/* Format-information ECC level indicator bits. */
static const int ECC_FORMAT_BITS[4] = { 1, 0, 3, 2 };

typedef struct {
    int      size;
    uint8_t *mod;   /* dark modules */
    uint8_t *fn;    /* function-pattern mask */
} Grid;

static int raw_data_modules(int ver) {
    int result = (16 * ver + 128) * ver + 64;
    if (ver >= 2) {
        int na = ver / 7 + 2;
        result -= (25 * na - 10) * na - 55;
        if (ver >= 7) result -= 36;
    }
    return result;
}

static int data_codewords(int ver, QrEcc ecc) {
    return raw_data_modules(ver) / 8 - ECC_CODEWORDS_PER_BLOCK[ecc][ver] * NUM_ECC_BLOCKS[ecc][ver];
}

/* ------------------------------------------------------------ GF(256) / RS */

static uint8_t gf_mul(uint8_t x, uint8_t y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return (uint8_t)z;
}

static void rs_divisor(int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    out[degree - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; i++) {
        for (int j = 0; j < degree; j++) {
            out[j] = gf_mul(out[j], root);
            if (j + 1 < degree) out[j] ^= out[j + 1];
        }
        root = gf_mul(root, 0x02);
    }
}

static void rs_remainder(const uint8_t *data, int len, const uint8_t *div, int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    for (int i = 0; i < len; i++) {
        uint8_t factor = data[i] ^ out[0];
        memmove(out, out + 1, (size_t)degree - 1);
        out[degree - 1] = 0;
        for (int j = 0; j < degree; j++) out[j] ^= gf_mul(div[j], factor);
    }
}

/* ------------------------------------------------------------ grid helpers */

static void set_fn(Grid *g, int x, int y, bool dark) {
    g->mod[y * g->size + x] = dark;
    g->fn[y * g->size + x] = 1;
}

static void draw_finder(Grid *g, int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) {
        for (int dx = -4; dx <= 4; dx++) {
            int x = cx + dx, y = cy + dy;
            if (x < 0 || y < 0 || x >= g->size || y >= g->size) continue;
            int dist = LF_MAX(abs(dx), abs(dy));
            set_fn(g, x, y, dist != 2 && dist != 4);
        }
    }
}

static void draw_alignment(Grid *g, int cx, int cy) {
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            set_fn(g, cx + dx, cy + dy, LF_MAX(abs(dx), abs(dy)) != 1);
        }
    }
}

static int alignment_positions(int ver, int size, int *out) {
    if (ver == 1) return 0;
    int na = ver / 7 + 2;
    int step = (ver * 8 + na * 3 + 5) / (na * 4 - 4) * 2;
    out[0] = 6;
    int idx = na - 1;
    for (int pos = size - 7; idx >= 1; pos -= step) out[idx--] = pos;
    return na;
}

static void draw_format(Grid *g, QrEcc ecc, int mask) {
    int data = ECC_FORMAT_BITS[ecc] << 3 | mask;
    int rem = data;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = (data << 10 | rem) ^ 0x5412;
    int s = g->size;

    for (int i = 0; i <= 5; i++) set_fn(g, 8, i, (bits >> i) & 1);
    set_fn(g, 8, 7, (bits >> 6) & 1);
    set_fn(g, 8, 8, (bits >> 7) & 1);
    set_fn(g, 7, 8, (bits >> 8) & 1);
    for (int i = 9; i < 15; i++) set_fn(g, 14 - i, 8, (bits >> i) & 1);

    for (int i = 0; i < 8; i++) set_fn(g, s - 1 - i, 8, (bits >> i) & 1);
    for (int i = 8; i < 15; i++) set_fn(g, 8, s - 15 + i, (bits >> i) & 1);
    set_fn(g, 8, s - 8, true);
}

static void draw_version(Grid *g, int ver) {
    if (ver < 7) return;
    int rem = ver;
    for (int i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    long bits = (long)ver << 12 | rem;
    for (int i = 0; i < 18; i++) {
        bool bit = (bits >> i) & 1;
        int a = g->size - 11 + i % 3, b = i / 3;
        set_fn(g, a, b, bit);
        set_fn(g, b, a, bit);
    }
}

static void draw_function_patterns(Grid *g, int ver, QrEcc ecc) {
    int s = g->size;
    for (int i = 0; i < s; i++) {
        set_fn(g, 6, i, i % 2 == 0);
        set_fn(g, i, 6, i % 2 == 0);
    }
    draw_finder(g, 3, 3);
    draw_finder(g, s - 4, 3);
    draw_finder(g, 3, s - 4);

    int pos[7];
    int n = alignment_positions(ver, s, pos);
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0)) continue;
            draw_alignment(g, pos[i], pos[j]);
        }
    }
    draw_format(g, ecc, 0);
    draw_version(g, ver);
}

static void draw_codewords(Grid *g, const uint8_t *data, int len) {
    int s = g->size;
    long i = 0, total = (long)len * 8;
    for (int right = s - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < s; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? s - 1 - vert : vert;
                if (!g->fn[y * s + x] && i < total) {
                    g->mod[y * s + x] = (data[i >> 3] >> (7 - (i & 7))) & 1;
                    i++;
                }
            }
        }
    }
}

static bool mask_bit(int mask, int x, int y) {
    switch (mask) {
        case 0: return (x + y) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (x + y) % 3 == 0;
        case 4: return (x / 3 + y / 2) % 2 == 0;
        case 5: return x * y % 2 + x * y % 3 == 0;
        case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
        case 7: return ((x + y) % 2 + x * y % 3) % 2 == 0;
        default: return false;
    }
}

static void apply_mask(Grid *g, int mask) {
    int s = g->size;
    for (int y = 0; y < s; y++) {
        for (int x = 0; x < s; x++) {
            if (!g->fn[y * s + x] && mask_bit(mask, x, y)) g->mod[y * s + x] ^= 1;
        }
    }
}

static long penalty(const Grid *g) {
    int s = g->size;
    long score = 0;
    const uint8_t *m = g->mod;

    /* Rule 1: runs of 5+ in rows and columns. */
    for (int pass = 0; pass < 2; pass++) {
        for (int a = 0; a < s; a++) {
            int run = 1;
            for (int b = 1; b < s; b++) {
                uint8_t prev = pass ? m[(b - 1) * s + a] : m[a * s + b - 1];
                uint8_t cur = pass ? m[b * s + a] : m[a * s + b];
                if (cur == prev) {
                    run++;
                } else {
                    if (run >= 5) score += 3 + (run - 5);
                    run = 1;
                }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
    }

    /* Rule 2: 2x2 blocks. */
    for (int y = 0; y < s - 1; y++) {
        for (int x = 0; x < s - 1; x++) {
            uint8_t c = m[y * s + x];
            if (c == m[y * s + x + 1] && c == m[(y + 1) * s + x] && c == m[(y + 1) * s + x + 1]) score += 3;
        }
    }

    /* Rule 3: finder-like 1:1:3:1:1 patterns with 4 light modules. */
    static const uint8_t pat_a[11] = { 1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0 };
    static const uint8_t pat_b[11] = { 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1 };
    for (int pass = 0; pass < 2; pass++) {
        for (int a = 0; a < s; a++) {
            for (int b = 0; b + 11 <= s; b++) {
                bool ma = true, mb = true;
                for (int k = 0; k < 11 && (ma || mb); k++) {
                    uint8_t c = pass ? m[(b + k) * s + a] : m[a * s + b + k];
                    if (c != pat_a[k]) ma = false;
                    if (c != pat_b[k]) mb = false;
                }
                if (ma) score += 40;
                if (mb) score += 40;
            }
        }
    }

    /* Rule 4: dark/light balance. */
    long dark = 0, total = (long)s * s;
    for (long i = 0; i < total; i++) dark += m[i];
    long k = (labs(dark * 20 - total * 10) + total - 1) / total - 1;
    if (k > 0) score += k * 10;
    return score;
}

bool qr_encode(const char *text, QrEcc ecc, int mask, QrCode *out) {
    memset(out, 0, sizeof(*out));
    size_t len = strlen(text);

    int ver = 0;
    for (int v = 1; v <= 40; v++) {
        int cc_bits = v <= 9 ? 8 : 16;
        long need = 4 + cc_bits + (long)len * 8;
        if ((size_t)len < (1u << cc_bits) && need <= (long)data_codewords(v, ecc) * 8) {
            ver = v;
            break;
        }
    }
    if (!ver) return false;

    /* --- Bit stream. */
    int cap = data_codewords(ver, ecc);
    uint8_t *data = xcalloc((size_t)cap, 1);
    long bitlen = 0;
#define PUT_BITS(val, n)                                                          \
    do {                                                                          \
        for (int _i = (n) - 1; _i >= 0; _i--, bitlen++) {                         \
            if (((val) >> _i) & 1) data[bitlen >> 3] |= (uint8_t)(0x80 >> (bitlen & 7)); \
        }                                                                         \
    } while (0)

    PUT_BITS(0x4, 4);
    PUT_BITS((long)len, ver <= 9 ? 8 : 16);
    for (size_t i = 0; i < len; i++) PUT_BITS((unsigned char)text[i], 8);
    long cap_bits = (long)cap * 8;
    int term = (int)LF_MIN(4, cap_bits - bitlen);
    bitlen += term;
    bitlen = (bitlen + 7) & ~7L;
    for (uint8_t pad = 0xEC; bitlen < cap_bits; pad ^= 0xEC ^ 0x11) PUT_BITS(pad, 8);
#undef PUT_BITS

    /* --- ECC + interleave. */
    int nblocks = NUM_ECC_BLOCKS[ecc][ver];
    int ecc_len = ECC_CODEWORDS_PER_BLOCK[ecc][ver];
    int raw = raw_data_modules(ver) / 8;
    int nshort = nblocks - raw % nblocks;
    int short_len = raw / nblocks;

    uint8_t div[32];
    rs_divisor(ecc_len, div);

    uint8_t *blocks = xcalloc((size_t)nblocks * (size_t)(short_len + 1), 1);
    int k = 0;
    for (int i = 0; i < nblocks; i++) {
        int dlen = short_len - ecc_len + (i < nshort ? 0 : 1);
        uint8_t *blk = blocks + (size_t)i * (size_t)(short_len + 1);
        memcpy(blk, data + k, (size_t)dlen);
        k += dlen;
        uint8_t eccbuf[32];
        rs_remainder(blk, dlen, div, ecc_len, eccbuf);
        /* Short blocks keep a placeholder byte so columns line up. */
        int ecc_off = short_len + 1 - ecc_len;
        memcpy(blk + ecc_off, eccbuf, (size_t)ecc_len);
    }

    uint8_t *final = xcalloc((size_t)raw, 1);
    int fo = 0;
    for (int i = 0; i <= short_len; i++) {
        for (int j = 0; j < nblocks; j++) {
            if (i == short_len - ecc_len && j < nshort) continue;
            final[fo++] = blocks[(size_t)j * (size_t)(short_len + 1) + (size_t)i];
        }
    }
    free(blocks);
    free(data);

    /* --- Placement. */
    Grid g;
    g.size = ver * 4 + 17;
    g.mod = xcalloc((size_t)g.size * (size_t)g.size, 1);
    g.fn = xcalloc((size_t)g.size * (size_t)g.size, 1);
    draw_function_patterns(&g, ver, ecc);
    draw_codewords(&g, final, fo);
    free(final);

    if (mask < 0 || mask > 7) {
        long best = -1;
        int best_mask = 0;
        for (int m = 0; m < 8; m++) {
            apply_mask(&g, m);
            draw_format(&g, ecc, m);
            long p = penalty(&g);
            if (best < 0 || p < best) {
                best = p;
                best_mask = m;
            }
            apply_mask(&g, m); /* XOR again to undo */
        }
        mask = best_mask;
    }
    apply_mask(&g, mask);
    draw_format(&g, ecc, mask);

    free(g.fn);
    out->version = ver;
    out->size = g.size;
    out->mask = mask;
    out->modules = g.mod;
    return true;
}

void qr_free(QrCode *qr) {
    free(qr->modules);
    memset(qr, 0, sizeof(*qr));
}

bool qr_module(const QrCode *qr, int x, int y) {
    if (x < 0 || y < 0 || x >= qr->size || y >= qr->size) return false;
    return qr->modules[y * qr->size + x] != 0;
}

int qr_render_width(const QrCode *qr, int quiet) {
    return qr->size + 2 * quiet;
}

int qr_render(const QrCode *qr, int quiet, bool color, char ***rows_out) {
    int total = qr->size + 2 * quiet;
    int nrows = (total + 1) / 2;
    char **rows = xcalloc((size_t)nrows, sizeof(char *));

    for (int r = 0; r < nrows; r++) {
        Buf b;
        buf_init(&b);
        /* Black foreground on white background: "dark" = drawn glyph. */
        if (color) buf_puts(&b, "\x1b[30;47m");
        for (int c = 0; c < total; c++) {
            int x = c - quiet;
            int y0 = r * 2 - quiet, y1 = y0 + 1;
            bool top = qr_module(qr, x, y0);
            bool bot = qr_module(qr, x, y1);
            if (!color) {
                /* No colours: assume light-on-dark terminal, draw LIGHT modules. */
                top = !top;
                bot = (r * 2 + 1 < total) ? !bot : false;
            }
            const char *glyph = top && bot ? "█" : top ? "▀" : bot ? "▄" : " ";
            buf_puts(&b, glyph);
        }
        if (color) buf_puts(&b, "\x1b[0m");
        rows[r] = b.data ? b.data : xstrdup("");
    }
    *rows_out = rows;
    return nrows;
}

void qr_free_rows(char **rows, int n) {
    if (!rows) return;
    for (int i = 0; i < n; i++) free(rows[i]);
    free(rows);
}
