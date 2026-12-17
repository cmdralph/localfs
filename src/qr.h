/*
 * qr.h - tiny self-contained QR Code encoder (byte mode, versions 1-40)
 *        and Unicode half-block renderer for terminals.
 */
#ifndef LOCALFS_QR_H
#define LOCALFS_QR_H

#include <stdbool.h>
#include <stdint.h>

typedef enum { QR_ECC_LOW = 0, QR_ECC_MEDIUM, QR_ECC_QUARTILE, QR_ECC_HIGH } QrEcc;

typedef struct {
    int      version;
    int      size;      /* modules per side */
    int      mask;
    uint8_t *modules;   /* size*size, 1 = dark */
} QrCode;

/* Encode `text` choosing the smallest version; mask < 0 picks the best. */
bool qr_encode(const char *text, QrEcc ecc, int mask, QrCode *out);
void qr_free(QrCode *qr);
bool qr_module(const QrCode *qr, int x, int y);

/*
 * Render to rows of UTF-8 text using half blocks (two modules per row).
 * `quiet` is the quiet-zone width in modules. With `color`, rows are
 * wrapped in black-on-white SGR codes so the code scans on dark terminals.
 * Returns the number of rows; *rows must be freed with qr_free_rows().
 */
int  qr_render(const QrCode *qr, int quiet, bool color, char ***rows);
void qr_free_rows(char **rows, int n);
/* Rendered width in terminal cells for a given quiet zone. */
int  qr_render_width(const QrCode *qr, int quiet);

#endif /* LOCALFS_QR_H */
