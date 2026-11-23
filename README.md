# localfs

A fast, zero-dependency local HTTP static file server for macOS, written in C, with a live terminal dashboard.

```
 ◆ localfs v2.0.0   ● serving 1 site                              uptime 00:04:12   theme catppuccin
  ➜  http://localhost:8080/   ⇢ http://192.168.1.4:8080/   ~/projects/site
  ⇄  0.0.0.0 (all interfaces) · en0 192.168.1.4   ⚑ spa · live-reload (kqueue)
  ▲ 1.21 MB/s   ● 3 conns   ⇅ 1,284 requests   Σ 48.2 MB sent   2xx 1,240  3xx 31  4xx 13  5xx 0
──────────────────────────────────────────────────────────────────────────────────────────────────
  TIME          CODE   METHOD  PATH                                          SIZE    LATENCY
  14:02:11.204   200   GET     /                                            4.1 KB     212 µs
  14:02:11.231   200   GET     /assets/app.js                              182 KB     1.04 ms
  14:02:11.233   304   GET     /assets/app.css                                  —      88 µs
  14:02:11.502   206   GET     /media/intro.mp4                            1.00 MB     2.31 ms
  14:02:14.010  ↻ live  assets/app.css · css hot-swap → 2 clients
 o open  c clear  r reload  t theme  p pause  s qr  ? help  q quit                         ● LIVE
```

- **No dependencies:** standard C11, POSIX, macOS system APIs and ANSI escape codes. Nothing to install.
- **Full HTTP/1.1:** keep-alive and pipelining, `HEAD`, byte ranges (`206`/`416`), `ETag` / `If-None-Match` / `If-Modified-Since` (`304`), `If-Range`, `OPTIONS`, and zero-copy `sendfile(2)`.
- **Developer features:** SPA fallback, live reload over Server-Sent Events (with CSS hot-swap), styled directory listings, a LAN QR code, CORS, Basic auth and custom headers.
- **Interactive TUI:** flicker-free, diff-rendered dashboard with hotkeys and five colour themes. It falls back to plain logs automatically when it can't run.
- **Hardened:** strict URL decoding, traversal and symlink-escape protection, bounded headers, socket timeouts and graceful shutdown.

---

## Contents

- [Install](#install)
- [Quick start](#quick-start)
- [Command-line reference](#command-line-reference)
- [Interactive TUI](#interactive-tui)
- [Themes](#themes)
- [Configuration file](#configuration-file)
- [Features in depth](#features-in-depth)
- [Security model](#security-model)
- [Architecture](#architecture)
- [Testing](#testing)
- [Platform notes](#platform-notes)

---

## Install

Requires the Apple Command Line Tools (`xcode-select --install`). There are no other dependencies.

```bash
make                 # optimised build -> ./localfs
sudo make install    # installs to /usr/local/bin (override with PREFIX=...)
```

| Target | Description |
|---|---|
| `make` / `make all` | Optimised build (`-O2`) into `./localfs` |
| `make debug` | AddressSanitizer + UndefinedBehaviorSanitizer build into `./localfs-debug` |
| `make test` | Build, then run the end-to-end suite in `tests/test.sh` |
| `make install` | Install to `$(DESTDIR)$(PREFIX)/bin` (default `/usr/local/bin`) |
| `make uninstall` | Remove the installed binary |
| `make clean` | Remove `build/` and binaries |

## Quick start

```bash
localfs                              # serve ./ on http://127.0.0.1:8080
localfs ./dist --spa --watch         # single-page app with live reload
localfs ./site --dir-list --open     # browse a folder in the browser
localfs -b 0.0.0.0 --qr ./site       # share on your Wi-Fi with a scannable QR code
localfs ./a -p 3000 ./b -p 3001      # several sites at once
```

## Command-line reference

Folders can be passed positionally or with `--folder`. `--port` and `--route` apply to the most recent folder. A `--port` given before any folder applies to the next one. Sites without an explicit port take the previous site's port plus one, starting at 8080.

Long options also accept `--name=value`. Short flags can be bundled (`-sw`, `-p8080`).

### Serving

| Flag | Description |
|---|---|
| `-f, --folder PATH` | Serve `PATH`. Repeatable, one server per folder. |
| `-p, --port PORT` | Port for the most recent folder (1–65535). |
| `-b, --host HOST`, `--bind` | Interface to bind. Default `127.0.0.1`. Use `0.0.0.0` (IPv4) or `::` (dual-stack) for LAN access. Hostnames and IPv6 literals are accepted. |
| `-r, --route /URL=PATH` | Mount another folder at `/URL`, e.g. `--route /assets=../shared`. The longest matching mount wins. |
| `-c, --config FILE` | Load a config file. `./server.conf` is loaded automatically when no `--config` or folder is given. |

### Developer features

| Flag | Description |
|---|---|
| `-s, --spa` | Unknown routes whose last segment has no extension (`/dashboard/settings`) return `/index.html`. Missing assets (`/app.js`) still return 404. |
| `-w, --watch`, `--live-reload` | Watch every served folder and reload connected browsers on save. Stylesheet-only changes are hot-swapped without a reload. |
| `-d, --dir-list` | Show a styled file explorer for directories without an `index.html`. |
| `--qr` | Show a QR code for the LAN URL. Needs a LAN bind (`--host 0.0.0.0`). |
| `-o, --open` | Open each site in the default browser at startup. |
| `--cors` | Add `Access-Control-Allow-Origin: *` and answer `OPTIONS` preflights. |
| `--cache` | `Cache-Control: public, max-age=3600`. The default is `no-cache`, so browsers always revalidate and get cheap `304`s. |
| `-a, --auth USER:PASS` | Require HTTP Basic authentication. Credentials are compared in constant time. |
| `-H, --header 'Name: value'` | Add a header to every response. Repeatable. Framing headers (`Content-Length`, `Connection`, ...) cannot be overridden. |
| `--max-conns N` | Concurrent connection cap (default 512). Extra clients get a fast `503`. |

### Interface

| Flag | Description |
|---|---|
| `-t, --theme NAME` | `catppuccin` (default), `dracula`, `nord`, `gruvbox`, `mono`. |
| `--no-tui` | Plain streaming log instead of the dashboard. |
| `--no-color` | Use the `mono` theme. `NO_COLOR` is also honoured unless a theme is given explicitly. |
| `-q, --quiet` | Print only errors and warnings. Implies `--no-tui`. |
| `-v, --verbose` | Add client addresses to log lines, and log watcher and SSE details. |
| `--list` | Print the resolved configuration and whether each port is free, then exit. |
| `-V, --version` / `-h, --help` | Print version / usage. |

**Exit codes:** `0` clean shutdown, `1` runtime or validation error (missing folder, port in use), `2` usage or config syntax error.

## Interactive TUI

The dashboard starts when stdin and stdout are both terminals. With `--no-tui`, `--quiet`, a pipe, or a redirect, localfs prints a startup banner and one line per request instead.

| Key | Action |
|---|---|
| `o` | Open the site(s) in the default browser |
| `c` | Clear the request stream |
| `r` | Reload configuration (re-reads `server.conf` and the original flags) |
| `t` | Cycle the colour theme |
| `p` / `Space` | Pause or resume the stream. New requests are counted (`PAUSED +12`) and shown on resume. |
| `s` | Show or cycle the LAN QR code panel |
| `↑` `↓` / `k` `j` | Scroll one line. The view stays anchored while you read. |
| `PgUp` `PgDn` | Scroll one page |
| `g` / `G` (`Home` / `End`) | Jump to the oldest / newest entry |
| `?` | Keyboard help overlay (`Esc` closes it) |
| `Ctrl+L` | Force a full redraw |
| `q` / `Ctrl+C` | Graceful shutdown. Press `Ctrl+C` twice to force quit. |

The layout has four parts:

- **Header:** one line per site with its local URL, LAN URL and folder, then the bound interfaces, enabled features and the watcher backend.
- **Stats line:** smoothed outbound bandwidth, active connections, total requests, bytes sent, and per-class status counters.
- **Request stream:** time, colour-coded status badge, method, path, response size and latency. Live-reload, config-reload and warning events are shown in the same timeline.
- **Footer:** hotkey hints, transient notifications, and a `LIVE` / `PAUSED` / `SCROLL` indicator.

The terminal state is always restored, including on `Ctrl+C`, `SIGTERM`, `Ctrl+Z` / `fg` (suspend and resume), and crashes. `SIGWINCH` re-lays out the screen immediately. `SIGHUP` reloads the configuration in both TUI and CLI mode.

## Themes

| Theme | Palette |
|---|---|
| `catppuccin` | Catppuccin Mocha (default) |
| `dracula` | Dracula |
| `nord` | Nord |
| `gruvbox` | Gruvbox Dark |
| `mono` | No colour; bold, dim and reverse video only ([NO_COLOR](https://no-color.org) compliant) |

Colours are defined once as 24-bit palettes keyed by semantic role (background, surface, text, accent, success, ...). They are emitted as TrueColor when the terminal advertises it (`COLORTERM=truecolor`, iTerm2, WezTerm, Ghostty, VS Code). Otherwise they are mapped to the nearest xterm-256 colour, which suits macOS Terminal.app. Output that isn't a terminal gets no escape codes at all.

## Configuration file

`server.conf` is read from the current directory automatically when no `--config FILE` or folder is given on the command line. Flags given on the command line are applied after the file and override it.

```ini
# Lines starting with # or ; are comments.
host    = 0.0.0.0                 # inline comments need whitespace before '#'
theme   = "dracula"
header  = "X-Frame-Options: DENY"
header  = "Content-Security-Policy: default-src 'self' # quoted '#' is kept"
auth    = 'admin:correct horse'   # single quotes are fully literal
spa                               # a bare boolean key means true
watch   = yes

folder  = ./site                  # starts a server block; paths are relative to this file
port    = 8080
route   = /assets=./shared-assets

folder  = ~/docs                  # ~ expands to $HOME
port    = 8081
dir_list = on
```

| Key | Value |
|---|---|
| `folder` (`root`) | Path. Starts a new server block. |
| `port` | 1–65535. Applies to the current block. |
| `route` | `/mount=path`. Applies to the current block. |
| `host` (`bind`) | Bind address or hostname. |
| `theme` | Theme name. |
| `auth` | `user:password` |
| `header` | `Name: value` (repeatable) |
| `max_conns` | Integer |
| `spa`, `watch` (`live_reload`), `dir_list`, `cors`, `cache`, `open`, `qr`, `quiet`, `verbose`, `tui`, `color` | Booleans: `true/false`, `yes/no`, `on/off`, `1/0`. A bare key means true. |

Syntax rules:

- Whitespace around `=` and at line ends is ignored. CRLF line endings and a UTF-8 BOM are accepted.
- Double-quoted values support `\"`, `\\`, `\n`, `\t` and `\#`. Single-quoted values are literal.
- Dashes and underscores in keys are interchangeable (`dir-list` = `dir_list`).

Errors give the file, line, column, a caret and a suggestion where possible. Nothing starts until the file is valid.

```
error: server.conf:2:8: unknown setting 'thme' (did you mean 'theme'?)
      thme = dracula
      ^
```

Press `r` in the TUI or send `SIGHUP` to reload. A reload that keeps the same address and ports swaps the configuration atomically without dropping a connection. If ports change, the listeners are re-bound, and the previous ones are restored if binding fails. An invalid file leaves the running configuration untouched and reports the error.

## Features in depth

### Live reload

With `--watch`, every HTML response (files, the SPA fallback, custom 404 pages and directory listings) gets a tiny script injected before `</body>`. The script opens an `EventSource` to the reserved endpoint `/__localfs/events`. When files change:

1. The watcher collects events, ignoring editor noise (`.swp`, `~`, `4913`, dotfiles, `node_modules`), and debounces bursts into a single batch (~90 ms).
2. The batch goes only to clients of the site whose files changed.
3. If the batch touched only `.css` files, `<link rel="stylesheet">` URLs are cache-busted in place, which keeps scroll position and app state. Anything else triggers `location.reload()`.
4. Each stream starts with a `hello` event carrying a per-process boot id. After localfs restarts, reconnecting tabs see a new id and reload themselves.

Watcher backends: `kqueue` (`EVFILT_VNODE` on every directory and file) on macOS and BSD, and `inotify` on Linux. Elsewhere, or if neither can start, the tree is polled every 500 ms. On macOS the watcher raises its open-file limit and reports if a very large tree exceeds it.

Injected responses get a distinct `ETag` (`…-lr"`) so cached copies with and without the script never mix, and they skip byte ranges.

### HTTP/1.1 behaviour

| Feature | Details |
|---|---|
| Persistent connections | HTTP/1.1 keep-alive by default (5 s idle timeout, 1,000 requests per connection). HTTP/1.0 needs `Connection: keep-alive`. Pipelined requests are answered in order. |
| Methods | `GET`, `HEAD`, `OPTIONS` (including `OPTIONS *`). Anything else gets `405` with an `Allow` header. |
| Conditional | Strong `ETag` (inode-size-mtime in ns). `If-None-Match` lists, `*` and weak comparison. `If-Modified-Since` is used only when there is no `If-None-Match`. |
| Ranges | A single `bytes=a-b`, `a-` or `-n` range gives `206` with `Content-Range`. Unsatisfiable ranges give `416` with `bytes */size`. Multi-range requests get the full `200`. `If-Range` is honoured. |
| Directories | `/dir` redirects to `/dir/` with `301`, keeping the query string. `index.html` is served if present, else the listing (`--dir-list`), else 404. |
| Errors | `404.html` in a site root is used for 404s. Built-in error pages adapt to light/dark mode. |
| Limits | 16 KB of request headers (`431`), 8 KB request target (`414`), 10 s to receive headers (`408`), a required `Host` header on HTTP/1.1 (`400`), `505` for HTTP/2+ request lines. |
| MIME | Over 80 types, including `.wasm`, `.mjs`, `.avif`, `.webp`, `.jxl`, `.svg`, `.json`, `.webmanifest`, `.woff2`, `.m3u8`, `.glb`. Text types carry `charset=utf-8`. |
| Always sent | `Date`, `Server`, `X-Content-Type-Options: nosniff`, `Connection`, plus any `--header` values. |

### Directory listing

`--dir-list` renders a responsive explorer page with:

- breadcrumbs and per-type SVG icons (folders, images, code, audio, video, archives, documents, fonts)
- human-readable sizes and modification dates
- light and dark mode that follows the OS
- columns that sort when you click their header
- instant filtering (press `/`)

File names are HTML-escaped and links are percent-encoded. The page uses no external resources.

### LAN QR code

With `--host 0.0.0.0` (or a specific LAN address), localfs picks the best interface (`en0` first, then other Ethernet/Wi-Fi, skipping VPN, bridge and AirDrop interfaces). It encodes `http://<lan-ip>:<port>/` with its own QR encoder (byte mode, ECC level M, automatic version and mask selection, verified bit-for-bit against a reference implementation). The code is drawn with Unicode half blocks, as black on white so it scans on dark terminals. In `mono` mode the light modules are drawn instead. `--qr` prints it at startup in CLI mode and opens the QR panel in the TUI. Press `s` to toggle or cycle it.

## Security model

localfs is a development server, but it is safe to point at any folder:

- **URL decoding is strict.** Malformed `%` escapes, `%00` and raw NUL bytes, and ASCII control characters are rejected with `400` before any file-system access.
- **Traversal is rejected, not normalised.** Any `..` path segment, including `%2e%2e` and `..%2f`, returns `400`. `.` and `//` segments are collapsed.
- **Symlink containment.** Every resolved path goes through `realpath(3)` and must stay inside the folder (or route source) it was served from. Symlinks pointing outside return `403`. Symlinks inside the folder work normally.
- **No blocking on special files.** Files are opened with `O_NONBLOCK` and checked with `fstat` before reading, so FIFOs and device nodes get `403` instead of hanging a worker.
- **Bounded resources.** Header, target and body-discard limits, per-read deadlines, `SO_SNDTIMEO` against stalled readers, and a connection cap.
- **Correct close behaviour.** Error responses sent while a client is still uploading use a lingering close (half-close, then drain), so the response isn't destroyed by a TCP RST.
- **Terminal-safe logging.** Request targets are reduced to printable ASCII before display, so a crafted URL can't inject escape sequences into your terminal.
- **Response splitting is impossible.** `--header` values are validated (token names, no CR/LF) and framing headers can't be overridden.
- **Auth.** Basic credentials are compared in constant time. CORS preflights are answered without credentials, as browsers require.

## Architecture

```
src/
├── main.c      orchestration: startup, signal self-pipe, select() main loop, CLI output, reload, browser launch
├── config.c    argv + server.conf parsing, validation, refcounted immutable Config snapshots
├── server.c    listeners, poll()-based acceptor, detached worker threads, fd registry, graceful drain
├── http.c      HTTP/1.1 parsing, static files, ranges, ETags, dir listing, SPA, auth, SSE endpoint
├── watch.c     kqueue / inotify / polling watchers and the live-reload hub (condvar broadcast)
├── tui.c       raw-mode dashboard with diff rendering, hotkeys, scrollback, QR panel
├── theme.c     palettes, TrueColor / xterm-256 escape precomputation, NO_COLOR
├── log.c       mutex-guarded event ring buffer, atomic traffic counters, coalescing wake pipe
├── qr.c        QR Code encoder (Reed–Solomon over GF(256), masking, penalty scoring) + renderer
├── utils.c     dynamic buffers, strict URL/path handling, HTTP dates, formatting, base64
└── platform.h  feature-test macros and OS shims (sendfile, mtime ns, kqueue vs inotify)
```

```
                 ┌──────────────┐   accept()   ┌───────────────────────────┐
  listeners ───▶ │  acceptor    │ ───────────▶ │ worker thread per client  │──▶ sendfile()
  (1 per site)   │  (poll)      │              │ keep-alive loop (http.c)  │
                 └──────────────┘              └─────────────┬─────────────┘
                                                             │ log_request()
   kqueue/inotify ──▶ watcher ──▶ hub (condvar) ──▶ SSE      ▼
                                                     ┌────────────────┐  wake pipe  ┌──────────────┐
   signals ──▶ self-pipe ──────────────────────────▶ │  main loop     │ ◀────────── │ event ring   │
   keyboard (raw termios) ─────────────────────────▶ │  (select)      │             └──────────────┘
                                                     └───────┬────────┘
                                                             ▼
                                                     TUI (diff render) / CLI printer
```

Key design decisions:

- **A single terminal writer.** Worker threads never touch stdout. They push fixed-size events into a ring buffer, and the main thread drains it. Producers wake the main loop through a pipe, but only the first producer after each drain makes the `write(2)`, so heavy load doesn't turn into a syscall storm.
- **Lock-free hot path for configuration.** Each request takes a reference to the current immutable `Config`. Reloads swap the pointer, and old snapshots are freed when their last request finishes.
- **No dangling fds on shutdown.** Workers unregister their socket *before* `close()`, so `server_stop()` can `shutdown(2)` every registered socket to wake blocked reads (idle keep-alives, SSE streams) without ever touching a recycled descriptor. Shutdown then waits on a condition variable, for up to 3 s, until every worker has exited.
- **Dynamic everything.** Sites, routes, headers, listeners, watch descriptors and directory entries are all heap-allocated. There are no fixed `MAX_SERVERS` or `MAX_ROUTES` limits.
- **Flicker-free rendering.** Each frame is composed into per-row buffers. Only rows that changed are rewritten, wrapped in a synchronized-update block (`CSI ? 2026`) and flushed with one `write(2)`. Redraws are capped at ~30 fps.
- **Portability.** `select()` is used for the TTY because macOS `poll(2)` doesn't support character devices. `accept()`-ed sockets are explicitly set back to blocking because BSD sockets inherit `O_NONBLOCK`. The soft `RLIMIT_NOFILE` is raised at startup because macOS defaults to 256.

## Testing

```bash
make test                                   # release build
make debug && LOCALFS_BIN=./localfs-debug bash tests/test.sh   # under ASan + UBSan
```

`tests/test.sh` is a self-contained bash + curl suite (148 checks) that builds fixtures in a temp dir and starts servers on free ports. It covers:

- **Serving:** content, `HEAD`, MIME types, encoded names, query strings
- **Caching:** `ETag`, `If-None-Match` lists and `*`, `If-Modified-Since`, `304`
- **Ranges:** single, suffix and open-ended ranges, `416`, multi-range, `If-Range`, and a byte-exact 5 MB download
- **Directories:** redirects, listings, HTML escaping, custom 404s, `405`, `OPTIONS`
- **Security:** traversal (raw, encoded, mixed), null bytes, bad escapes, control characters, symlink escapes, FIFOs, `414`, `431`, missing `Host`, `505`, obsolete line folding
- **Connections:** keep-alive reuse, pipelining, request-body skipping, and 400 concurrent requests
- **Modes:** SPA fallback, auth, custom headers, CORS preflights, route aliases
- **Live reload:** script injection, SSE `hello`/`reload` events, and shutdown with streams open
- **Process behaviour:** `SIGTERM`/`SIGINT` exit codes and prompt shutdown with idle connections
- **Configuration:** comments, quotes, relative paths, auto-loading, and error positions with carets and suggestions
- **CLI:** validation and exit codes, every theme, port-in-use errors, multiple sites, QR output

Any AddressSanitizer, UndefinedBehaviorSanitizer or ThreadSanitizer report in a server's output fails the suite.

## Platform notes

- **macOS** (primary target) uses `kqueue` for watching, Darwin `sendfile(2)`, `SO_NOSIGPIPE`, `pthread_cond_timedwait_relative_np`, `open` for `--open`, and `O_EVTONLY` watch descriptors that never block volume unmounts.
- **Linux** builds and passes the full suite unchanged, using `inotify`, Linux `sendfile(2)`, `MSG_NOSIGNAL` and `xdg-open`.
- Other POSIX systems fall back to `pread`/`send` and polling-based watching.

## License

MIT. See [LICENSE](LICENSE).
