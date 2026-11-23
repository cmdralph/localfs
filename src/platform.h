/*
 * platform.h - feature-test macros and small portability shims.
 *
 * Every translation unit includes this header first so that the right
 * POSIX / Darwin / GNU extensions are visible before any system header.
 */
#ifndef LOCALFS_PLATFORM_H
#define LOCALFS_PLATFORM_H

#if defined(__APPLE__)
#  ifndef _DARWIN_C_SOURCE
#    define _DARWIN_C_SOURCE
#  endif
#elif defined(__linux__)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE
#  endif
#else
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE
#  endif
#  ifndef _BSD_SOURCE
#    define _BSD_SOURCE
#  endif
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__)
#  define LF_HAVE_KQUEUE 1
#endif

#if defined(__linux__) && !defined(LF_FORCE_KQUEUE)
#  define LF_HAVE_INOTIFY 1
#endif

/* Developer hook: build the kqueue backend elsewhere (e.g. with libkqueue). */
#if defined(LF_FORCE_KQUEUE) && !defined(LF_HAVE_KQUEUE)
#  define LF_HAVE_KQUEUE 1
#endif

/* MSG_NOSIGNAL is Linux/BSD; macOS uses SO_NOSIGPIPE on the socket. */
#include <sys/socket.h>
#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif

/* Nanosecond mtime accessor. */
#if defined(__APPLE__)
#  define LF_ST_MTIME_NSEC(st) ((long long)(st)->st_mtimespec.tv_nsec)
#else
#  define LF_ST_MTIME_NSEC(st) ((long long)(st)->st_mtim.tv_nsec)
#endif

#endif /* LOCALFS_PLATFORM_H */
