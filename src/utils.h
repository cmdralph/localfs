/*
 * utils.h - strings, dynamic buffers, URL/path handling, time formatting,
 *           encoding helpers and small I/O utilities shared by all modules.
 */
#ifndef LOCALFS_UTILS_H
#define LOCALFS_UTILS_H

#include "platform.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define LOCALFS_NAME    "localfs"
#define LOCALFS_VERSION "2.0.0"

#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif

#define LF_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define LF_MIN(a, b) ((a) < (b) ? (a) : (b))
#define LF_MAX(a, b) ((a) > (b) ? (a) : (b))

#if defined(__GNUC__) || defined(__clang__)
#  define LF_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#  define LF_UNUSED __attribute__((unused))
#else
#  define LF_PRINTF(fmt, args)
#  define LF_UNUSED
#endif

/* ---------------------------------------------------------------- memory */

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* ------------------------------------------------------- growable buffer */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    bool   oom;    /* sticky allocation-failure flag */
} Buf;

void buf_init(Buf *b);
void buf_free(Buf *b);
void buf_reset(Buf *b);
bool buf_reserve(Buf *b, size_t extra);
bool buf_append(Buf *b, const void *data, size_t n);
bool buf_puts(Buf *b, const char *s);
bool buf_putc(Buf *b, char c);
bool buf_printf(Buf *b, const char *fmt, ...) LF_PRINTF(2, 3);
bool buf_vprintf(Buf *b, const char *fmt, va_list ap) LF_PRINTF(2, 0);
bool buf_repeat(Buf *b, const char *s, int count);
bool buf_html_escape(Buf *b, const char *s);
bool buf_url_encode_path(Buf *b, const char *s);

/* ---------------------------------------------------------------- string */

char *str_trim(char *s);
bool  str_parse_bool(const char *s, bool *out);
bool  str_parse_port(const char *s, int *out);
bool  str_parse_long(const char *s, long min, long max, long *out);
bool  str_ieq(const char *a, const char *b);
bool  str_starts_with(const char *s, const char *prefix);
bool  str_ends_with_ci(const char *s, const char *suffix);
/* Last case-insensitive occurrence of needle within hay[0..hlen). */
const char *mem_rfind_ci(const char *hay, size_t hlen, const char *needle);
/* Copy only printable ASCII (0x20..0x7e); everything else becomes '?'. */
void  str_sanitize(const char *src, char *dst, size_t dstsz);
/* Copy at most dstsz-1 bytes and always NUL terminate. */
void  str_copy(char *dst, size_t dstsz, const char *src);
/* Number of UTF-8 code points (approximate terminal cell width). */
size_t utf8_width(const char *s);
/* Byte offset after `cells` code points (never splits a sequence). */
size_t utf8_prefix_bytes(const char *s, size_t cells);

/* ------------------------------------------------------------ URL / path */

/*
 * Strict percent-decoding of a request path. Rejects malformed escapes,
 * NUL bytes (raw or %00) and ASCII control characters. Returns the decoded
 * length, or -1 on rejection / overflow.
 */
long url_decode_path(const char *src, size_t srclen, char *dst, size_t dstsz);

/*
 * Normalise an absolute decoded path in place: collapses duplicate
 * slashes, drops "." segments and rejects any ".." segment.
 * `trailing_slash` receives whether the original path ended in '/'.
 */
bool path_normalize(char *path, bool *trailing_slash);
bool path_is_inside(const char *root, const char *path);
bool path_join(char *out, size_t outsz, const char *a, const char *b);
/* Replace a leading $HOME with "~" for display. */
void path_display(const char *path, char *out, size_t outsz);

/* ------------------------------------------------------------------ time */

int64_t time_mono_us(void);
int64_t time_wall_ms(void);
void    http_date_format(time_t t, char *out, size_t outsz);
bool    http_date_parse(const char *s, time_t *out);
void    fmt_bytes(int64_t n, char *out, size_t outsz);
void    fmt_latency(int64_t us, char *out, size_t outsz);
void    fmt_uptime(int64_t secs, char *out, size_t outsz);
void    fmt_thousands(uint64_t n, char *out, size_t outsz);
void    fmt_clock_ms(int64_t wall_ms, char *out, size_t outsz);

/* -------------------------------------------------------------- encoding */

size_t base64_encode(const unsigned char *in, size_t n, char *out, size_t outsz);
bool   const_time_eq(const char *a, const char *b);

/* ------------------------------------------------------------ fd helpers */

bool fd_write_all(int fd, const void *data, size_t n);
bool fd_set_cloexec(int fd);
bool fd_set_nonblock(int fd, bool on);
/* Pipe with both ends close-on-exec and non-blocking. */
int  pipe_nb(int fds[2]);
void pipe_drain(int fd);

/* ------------------------------------------------- condition-variable time */

void lf_cond_init(pthread_cond_t *cond);
/* Returns 0 on signal, ETIMEDOUT on timeout. */
int  lf_cond_timedwait_ms(pthread_cond_t *cond, pthread_mutex_t *mutex, int ms);

#endif /* LOCALFS_UTILS_H */
