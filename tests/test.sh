#!/usr/bin/env bash
#
# localfs end-to-end test suite.
#
#   make test                      # builds ./localfs and runs this
#   LOCALFS_BIN=./localfs-debug tests/test.sh
#
# Requires: bash, curl. Every server runs with --no-tui on a random port.

set -u

BIN=${LOCALFS_BIN:-./localfs}
case "$BIN" in /*) ;; *) BIN="$PWD/$BIN" ;; esac
[ -x "$BIN" ] || { echo "localfs binary not found at $BIN (run make first)"; exit 1; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/localfs-test.XXXXXX")
PASS=0
FAIL=0
PID=""
PORT=0

if [ -t 1 ]; then C_OK=$'\e[32m' C_ERR=$'\e[31m' C_DIM=$'\e[2m' C_B=$'\e[1m' C_N=$'\e[0m'
else C_OK= C_ERR= C_DIM= C_B= C_N=; fi

cleanup() {
    [ -n "$PID" ] && kill -KILL "$PID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

ok()   { PASS=$((PASS + 1)); printf '  %s✓%s %s\n' "$C_OK" "$C_N" "$1"; }
bad()  { FAIL=$((FAIL + 1)); printf '  %s✗ %s%s\n' "$C_ERR" "$1" "$C_N"; [ $# -gt 1 ] && printf '      %s%s%s\n' "$C_DIM" "$2" "$C_N"; }
section() { printf '\n%s%s%s\n' "$C_B" "$1" "$C_N"; }

# expect NAME EXPECTED ACTUAL
expect() {
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "expected [$2] got [$3]"; fi
}
# expect_match NAME REGEX TEXT
expect_match() {
    if printf '%s' "$3" | grep -Eq -- "$2"; then ok "$1"; else bad "$1" "no match for /$2/ in: $(printf '%s' "$3" | head -c 300)"; fi
}
expect_no_match() {
    if printf '%s' "$3" | grep -Eq -- "$2"; then bad "$1" "unexpected match /$2/"; else ok "$1"; fi
}

url()    { printf 'http://127.0.0.1:%s%s' "$PORT" "$1"; }
status() { local p=$1; shift; curl -s -o /dev/null -w '%{http_code}' --max-time 5 "$@" "$(url "$p")"; }
hdrs()   { local p=$1; shift; curl -s -D - -o /dev/null --max-time 5 "$@" "$(url "$p")" | tr -d '\r'; }
body()   { local p=$1; shift; curl -s --max-time 5 "$@" "$(url "$p")"; }

# raw "REQUEST WITH \r\n ESCAPES" -> response text (reads until close/timeout)
raw() {
    exec 3<>"/dev/tcp/127.0.0.1/$PORT" || return 1
    printf '%b' "$1" >&3
    local out="" line=""
    while IFS= read -r -t 3 line <&3; do out+="$line"$'\n'; done
    out+="$line"
    exec 3<&- 3>&-
    printf '%s' "$out" | tr -d '\r'
}

# A port that localfs itself reports as bindable right now.
free_port() {
    local p i=0
    while [ $i -lt 50 ]; do
        p=$((20000 + (RANDOM % 30000)))
        if "$BIN" --list --port "$p" "$SITE" 2>/dev/null | grep -q "available"; then
            echo "$p"
            return 0
        fi
        i=$((i + 1))
    done
    echo $((20000 + (RANDOM % 30000)))
}

start() {
    stop
    local tries=0
    while [ $tries -lt 20 ]; do
        PORT=$(free_port)
        "$BIN" --no-tui --port "$PORT" "$@" >"$TMP/server.log" 2>&1 &
        PID=$!
        local i=0
        while [ $i -lt 50 ]; do
            if curl -s -o /dev/null --max-time 1 "$(url /)" 2>/dev/null; then return 0; fi
            kill -0 "$PID" 2>/dev/null || break
            sleep 0.1
            i=$((i + 1))
        done
        kill -KILL "$PID" 2>/dev/null
        wait "$PID" 2>/dev/null
        PID=""
        tries=$((tries + 1))
    done
    echo "could not start server: $(cat "$TMP/server.log")"
    exit 1
}

SAN_REPORTS=0
check_sanitizers() {
    if grep -Eq "AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|ThreadSanitizer|runtime error:" "$1" 2>/dev/null; then
        SAN_REPORTS=$((SAN_REPORTS + 1))
        bad "sanitizer report in server output" "$(grep -E -m3 "Sanitizer|runtime error:" "$1")"
        cp "$1" "${TMPDIR:-/tmp}/localfs-sanitizer-$SAN_REPORTS.log"
    fi
}

stop() {
    if [ -n "$PID" ]; then
        kill -TERM "$PID" 2>/dev/null
        wait "$PID" 2>/dev/null
        PID=""
        check_sanitizers "$TMP/server.log"
    fi
}

# ------------------------------------------------------------------ fixtures

SITE="$TMP/site"
mkdir -p "$SITE/sub dir" "$SITE/empty" "$SITE/nested/deep" "$TMP/secret" "$TMP/shared"
cat >"$SITE/index.html" <<'EOF'
<!doctype html><html><head><title>home</title><link rel="stylesheet" href="/style.css"></head>
<body><h1>hello localfs</h1></body></html>
EOF
echo 'body{color:red}'          >"$SITE/style.css"
echo 'export const x = 1;'      >"$SITE/app.mjs"
echo '{"ok":true}'              >"$SITE/data.json"
printf '\0asm\1\0\0\0'          >"$SITE/mod.wasm"
echo '<svg xmlns="http://www.w3.org/2000/svg"/>' >"$SITE/icon.svg"
printf 'RIFF....WEBP'           >"$SITE/photo.webp"
printf '....ftypavif'           >"$SITE/photo.avif"
echo 'spaces ok'                >"$SITE/sub dir/file with spaces.txt"
echo '<h1>custom not found</h1>' >"$SITE/404.html"
echo 'deep'                     >"$SITE/nested/deep/file.txt"
echo 'TOP SECRET'               >"$TMP/secret/passwd.txt"
echo 'export default 42;'       >"$TMP/shared/lib.js"
dd if=/dev/urandom of="$SITE/blob.bin" bs=1024 count=5120 2>/dev/null
ln -s "$TMP/secret" "$SITE/escape"
ln -s "$TMP/secret/passwd.txt" "$SITE/escape-file.txt"
ln -s "style.css" "$SITE/alias.css"
mkfifo "$SITE/pipe.fifo" 2>/dev/null || true

printf '%slocalfs test suite%s  %s(%s)%s\n' "$C_B" "$C_N" "$C_DIM" "$BIN" "$C_N"
printf '%s%s%s\n' "$C_DIM" "$(curl --version | head -1 | cut -d' ' -f1-2)" "$C_N"

# ------------------------------------------------------------------ basics

section "Core serving"
start "$SITE"
expect "GET / → 200" 200 "$(status /)"
expect_match "index.html body served" "hello localfs" "$(body /)"
H=$(hdrs / -I)
expect_match "HEAD / → 200" "^HTTP/1.1 200" "$H"
expect_match "HEAD has Content-Length" "^Content-Length: [0-9]+" "$H"
expect "HEAD has no body" "" "$(curl -s -I --max-time 3 "$(url /)" -o /dev/null -w '%{size_download}' | sed 's/^0$//')"
expect_match "Server header" "^Server: localfs/" "$H"
expect_match "nosniff header" "^X-Content-Type-Options: nosniff" "$H"
expect_match "default Cache-Control: no-cache" "^Cache-Control: no-cache" "$H"
expect "nested file" "deep" "$(body /nested/deep/file.txt)"
expect "URL-encoded filename" "spaces ok" "$(body '/sub%20dir/file%20with%20spaces.txt')"
expect "query string ignored" 200 "$(status '/style.css?v=123')"

section "MIME types"
for pair in "style.css|text/css" "app.mjs|text/javascript" "data.json|application/json" \
            "mod.wasm|application/wasm" "icon.svg|image/svg\\+xml" "photo.webp|image/webp" \
            "photo.avif|image/avif" "index.html|text/html"; do
    f=${pair%%|*}
    t=${pair#*|}
    expect_match "$f → $t" "^Content-Type: $t" "$(hdrs "/$f")"
done

section "Conditional requests"
ETAG=$(hdrs /style.css | sed -n 's/^ETag: //p')
LM=$(hdrs /style.css | sed -n 's/^Last-Modified: //p')
expect_match "strong ETag present" '^"[0-9a-f-]+"$' "$ETAG"
expect "If-None-Match → 304" 304 "$(status /style.css -H "If-None-Match: $ETAG")"
expect "If-None-Match list → 304" 304 "$(status /style.css -H "If-None-Match: \"nope\", $ETAG")"
expect "If-None-Match: * → 304" 304 "$(status /style.css -H 'If-None-Match: *')"
expect "stale ETag → 200" 200 "$(status /style.css -H 'If-None-Match: "stale"')"
expect "If-Modified-Since → 304" 304 "$(status /style.css -H "If-Modified-Since: $LM")"
expect "old If-Modified-Since → 200" 200 "$(status /style.css -H 'If-Modified-Since: Thu, 01 Jan 1970 00:00:00 GMT')"

section "Range requests"
expect_match "Accept-Ranges: bytes" "^Accept-Ranges: bytes" "$(hdrs /blob.bin)"
expect "bytes=0-99 → 206" 206 "$(status /blob.bin -H 'Range: bytes=0-99')"
expect_match "Content-Range header" "^Content-Range: bytes 0-99/5242880" "$(hdrs /blob.bin -H 'Range: bytes=0-99')"
curl -s --max-time 5 -H 'Range: bytes=1000-1999' "$(url /blob.bin)" >"$TMP/part"
dd if="$SITE/blob.bin" of="$TMP/expect" bs=1 skip=1000 count=1000 2>/dev/null
if cmp -s "$TMP/part" "$TMP/expect"; then ok "range bytes are correct"; else bad "range bytes are correct"; fi
expect "suffix range length" 500 "$(curl -s --max-time 5 -H 'Range: bytes=-500' "$(url /blob.bin)" | wc -c | tr -d ' ')"
expect "open-ended range length" 880 "$(curl -s --max-time 5 -H 'Range: bytes=5242000-' "$(url /blob.bin)" | wc -c | tr -d ' ')"
expect "unsatisfiable → 416" 416 "$(status /blob.bin -H 'Range: bytes=99999999-')"
expect_match "416 Content-Range */size" "^Content-Range: bytes \*/5242880" "$(hdrs /blob.bin -H 'Range: bytes=99999999-')"
expect "multi-range → 200 full" 200 "$(status /blob.bin -H 'Range: bytes=0-1,5-6')"
expect "If-Range mismatch → 200" 200 "$(status /blob.bin -H 'Range: bytes=0-9' -H 'If-Range: "other"')"
BETAG=$(hdrs /blob.bin | sed -n 's/^ETag: //p')
expect "If-Range match → 206" 206 "$(status /blob.bin -H 'Range: bytes=0-9' -H "If-Range: $BETAG")"
curl -s --max-time 10 "$(url /blob.bin)" -o "$TMP/full"
if cmp -s "$TMP/full" "$SITE/blob.bin"; then ok "5 MB file streams intact"; else bad "5 MB file streams intact"; fi

section "Directories & errors"
expect "dir without slash → 301" 301 "$(status '/sub%20dir')"
expect_match "redirect keeps encoding" "^Location: /sub%20dir/" "$(hdrs '/sub%20dir')"
expect_match "redirect keeps query" "^Location: /nested/\?a=1" "$(hdrs '/nested?a=1')"
expect "listing disabled → 404" 404 "$(status /empty/)"
expect "missing file → 404" 404 "$(status /nope.html)"
expect_match "custom 404.html" "custom not found" "$(body /nope.html)"
expect "POST → 405" 405 "$(status / -X POST -d x=1)"
expect_match "405 has Allow" "^Allow: GET, HEAD, OPTIONS" "$(hdrs / -X DELETE)"
expect "OPTIONS → 204" 204 "$(status / -X OPTIONS)"
expect "reserved namespace → 404" 404 "$(status /__localfs/secret)"
expect "SSE disabled without --watch → 404" 404 "$(status /__localfs/events)"

section "Security boundaries"
expect "../ traversal → 400" 400 "$(status /../../etc/passwd --path-as-is)"
# --path-as-is: newer curl normalises (percent-encoded) dot segments client-side.
expect "encoded %2e%2e → 400" 400 "$(status '/%2e%2e/%2e%2e/etc/passwd' --path-as-is)"
expect "mixed %2e. traversal → 400" 400 "$(status '/sub%20dir/%2e./%2e./etc/passwd' --path-as-is)"
expect "encoded slash traversal → 400" 400 "$(status '/..%2f..%2fetc%2fpasswd' --path-as-is)"
expect_match "raw %2e%2e on the wire → 400" "^HTTP/1.1 400" "$(raw 'GET /%2e%2e/%2E%2E/etc/passwd HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n')"
expect_match "raw ../ on the wire → 400" "^HTTP/1.1 400" "$(raw 'GET /sub/../../etc/passwd HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n')"
expect "null byte %00 → 400" 400 "$(status '/index.html%00.txt')"
expect "invalid escape → 400" 400 "$(status '/%zz')"
expect "truncated escape → 400" 400 "$(status '/abc%4')"
expect "control char %01 → 400" 400 "$(status '/a%01b')"
expect "symlinked dir escape → 403" 403 "$(status /escape/passwd.txt)"
expect "symlinked file escape → 403" 403 "$(status /escape-file.txt)"
expect_no_match "secret never leaks" "TOP SECRET" "$(body /escape/passwd.txt)$(body /escape-file.txt)"
expect "internal symlink allowed" 200 "$(status /alias.css)"
if [ -p "$SITE/pipe.fifo" ]; then
    expect "FIFO refused without hanging" 403 "$(status /pipe.fifo)"
fi
expect "URI > 8 KB → 414" 414 "$(status "/$(head -c 9000 /dev/zero | tr '\0' a)")"
expect_match "headers > 16 KB → 431" "^HTTP/1.1 431" "$(raw "GET / HTTP/1.1\r\nHost: x\r\nX-Big: $(head -c 17000 /dev/zero | tr '\0' a)\r\n\r\n")"
expect_match "missing Host (HTTP/1.1) → 400" "^HTTP/1.1 400" "$(raw 'GET / HTTP/1.1\r\n\r\n')"
expect_match "HTTP/2.0 request line → 505" "^HTTP/1.1 505" "$(raw 'GET / HTTP/2.0\r\nHost: x\r\n\r\n')"
expect_match "garbage request → 400" "^HTTP/1.1 400" "$(raw 'NOT A REQUEST\r\n\r\n')"
expect_match "raw control byte in target → 400" "^HTTP/1.1 400" "$(raw 'GET /a\x01b HTTP/1.1\r\nHost: x\r\n\r\n')"
expect_match "obsolete line folding → 400" "^HTTP/1.1 400" "$(raw 'GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n  folded\r\n\r\n')"
expect_match "absolute-form target works" "^HTTP/1.1 200" "$(raw "GET http://localhost:$PORT/style.css HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")"
expect_match "HTTP/1.0 closes by default" "Connection: close" "$(raw 'GET /style.css HTTP/1.0\r\n\r\n')"

section "Connections"
KA=$(curl -sv --max-time 5 "$(url /style.css)" "$(url /data.json)" 2>&1 >/dev/null)
expect_match "keep-alive connection reused" "Re-using|Reusing" "$KA"
P=$(raw "GET /style.css HTTP/1.1\r\nHost: x\r\n\r\nGET /data.json HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
expect "pipelined requests both answered" 2 "$(printf '%s' "$P" | grep -c '^HTTP/1.1 200')"
P=$(raw "GET /style.css HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhelloGET /data.json HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
expect "request body skipped before next request" 2 "$(printf '%s' "$P" | grep -c '^HTTP/1.1 200')"
CODES=$(seq 1 400 | xargs -P 64 -I{} curl -s -o /dev/null --max-time 10 -w '%{http_code}\n' "$(url '/style.css?n={}')" | sort | uniq -c | tr -s ' ')
expect "400 concurrent requests all 200" " 400 200" "$CODES"
expect "server still healthy after load" 200 "$(status /)"
stop

section "Directory listing (--dir-list)"
start "$SITE" --dir-list
L=$(body /empty/)
expect "empty dir listed → 200" 200 "$(status /empty/)"
expect_match "listing shows empty state" "This folder is empty" "$L"
L=$(body /sub%20dir/)
expect_match "listing contains entry" "file with spaces.txt" "$L"
expect_match "listing hrefs are encoded" 'href="file%20with%20spaces.txt"' "$L"
expect_match "listing has dark mode" "prefers-color-scheme:dark" "$L"
expect_match "listing has size column" "data-size=" "$L"
expect "index.html still preferred" "hello localfs" "$(body / | grep -o 'hello localfs')"
mkdir -p "$TMP/xss/<img src=x onerror=alert(1)>"
stop
start "$TMP/xss" --dir-list
expect_no_match "listing escapes HTML in names" "<img src=x" "$(body /)"
stop

section "SPA mode (--spa)"
start "$SITE" --spa
expect "deep route → 200" 200 "$(status /dashboard/settings)"
expect_match "deep route serves index.html" "hello localfs" "$(body /dashboard/settings)"
expect "missing asset still 404" 404 "$(status /missing.js)"
expect "real files unaffected" "body{color:red}" "$(body /style.css)"
stop

section "Auth, headers, CORS"
start "$SITE" --auth 'admin:s3cr3t' --header 'X-Frame-Options: DENY' --header 'X-Test: yes' --cors
expect "no credentials → 401" 401 "$(status /)"
expect_match "WWW-Authenticate challenge" '^WWW-Authenticate: Basic realm="localfs"' "$(hdrs /)"
expect "wrong password → 401" 401 "$(status / -u admin:wrong)"
expect "correct credentials → 200" 200 "$(status / -u admin:s3cr3t)"
H=$(hdrs / -u admin:s3cr3t)
expect_match "custom header 1" "^X-Frame-Options: DENY" "$H"
expect_match "custom header 2" "^X-Test: yes" "$H"
expect_match "CORS origin header" "^Access-Control-Allow-Origin: \*" "$H"
H=$(hdrs / -X OPTIONS -H 'Origin: http://x' -H 'Access-Control-Request-Method: GET' -H 'Access-Control-Request-Headers: x-custom')
expect_match "preflight bypasses auth (204)" "^HTTP/1.1 204" "$H"
expect_match "preflight allow-methods" "^Access-Control-Allow-Methods: GET, HEAD, OPTIONS" "$H"
expect_match "preflight echoes headers" "^Access-Control-Allow-Headers: x-custom" "$H"
stop

section "Route aliases"
start "$SITE" --route /assets="$TMP/shared"
expect "route serves aliased file" "export default 42;" "$(body /assets/lib.js)"
expect "route traversal blocked" 400 "$(status /assets/../../secret/passwd.txt --path-as-is)"
expect "site root still served" 200 "$(status /style.css)"
stop

section "Live reload (--watch)"
start "$SITE" --watch
expect_match "script injected into HTML" "data-localfs-live-reload" "$(body /)"
expect_match "injected before </body>" "</script>[[:space:]]*</body>" "$(body / | tr -d '\n')"
expect_match "injected ETag differs" '^ETag: ".*-lr"' "$(hdrs /)"
expect_no_match "CSS untouched" "localfs-live-reload" "$(body /style.css)"
curl -s -N --max-time 4 "$(url /__localfs/events)" >"$TMP/sse.txt" &
SSE=$!
sleep 0.7
echo 'body{color:blue}' >"$SITE/style.css"
sleep 0.6
echo '<!doctype html><body>changed</body>' >"$SITE/nested/page.html"
wait $SSE 2>/dev/null
S=$(cat "$TMP/sse.txt")
expect_match "SSE hello event" "event: hello" "$S"
expect_match "SSE reload event for CSS" "data: /?style.css" "$S"
expect_match "SSE reload event for HTML" "data: /?nested/page.html" "$S"
expect_match "reload logged" "live" "$(cat "$TMP/server.log")"
curl -s -N --max-time 30 "$(url /__localfs/events)" >/dev/null &
SSE=$!
sleep 0.3
T0=$(date +%s)
stop
T1=$(date +%s)
kill $SSE 2>/dev/null
wait $SSE 2>/dev/null
if [ $((T1 - T0)) -le 4 ]; then ok "graceful shutdown with open SSE stream ($((T1 - T0))s)"; else bad "graceful shutdown with open SSE stream" "took $((T1 - T0))s"; fi

section "Signals & lifecycle"
start "$SITE"
exec 4<>"/dev/tcp/127.0.0.1/$PORT"   # idle keep-alive connection
kill -TERM "$PID"
T0=$(date +%s)
wait "$PID"
RC=$?
T1=$(date +%s)
PID=""
exec 4<&- 4>&-
expect "SIGTERM exits 0" 0 "$RC"
check_sanitizers "$TMP/server.log"
if [ $((T1 - T0)) -le 4 ]; then ok "shutdown with idle connection is prompt"; else bad "shutdown is prompt" "$((T1 - T0))s"; fi
start "$SITE"
kill -INT "$PID"
wait "$PID"
expect "SIGINT exits 0" 0 "$?"
PID=""
check_sanitizers "$TMP/server.log"
expect_match "shutdown summary printed" "stopped" "$(cat "$TMP/server.log")"

section "Configuration file"
CONF="$TMP/conf"
mkdir -p "$CONF/www"
echo 'conf site' >"$CONF/www/index.html"
cat >"$CONF/server.conf" <<'EOF'
# full-line comment
; semicolon comment
host = 127.0.0.1          # inline comment
theme = "nord"
header = "X-Quoted: has # hash"
header = 'X-Single: literal \n'
cors
folder = ./www            # relative to this file
port = 18555
dir-list = yes
EOF
OUT=$("$BIN" --config "$CONF/server.conf" --list 2>&1)
expect "valid config → exit 0" 0 "$?"
expect_match "theme from config" "theme +nord" "$OUT"
expect_match "quoted value keeps #" "X-Quoted: has # hash" "$OUT"
expect_match "single quotes are literal" 'X-Single: literal \\n' "$OUT"
# Resolve symlinks (macOS: /var -> /private/var) and doubled slashes from $TMPDIR.
CONF_REAL=$(cd "$CONF" && pwd -P)
expect_match "folder relative to config dir" "folder +$CONF_REAL/www\$" "$OUT"
expect_match "port from config" ":18555/" "$OUT"
expect_match "bare boolean key" "cors" "$OUT"
OUT=$(cd "$CONF" && "$BIN" --list 2>&1)
expect_match "./server.conf auto-loaded" "server.conf" "$OUT"

printf 'folder = ./www\nport = 80800\n' >"$CONF/bad1.conf"
OUT=$("$BIN" --config "$CONF/bad1.conf" --list 2>&1)
RC=$?
expect "invalid port → exit 2" 2 "$RC"
expect_match "error has file:line:col" "bad1.conf:2:8: invalid port" "$OUT"
expect_match "error shows caret" "\^" "$OUT"
printf 'folder = ./www\nthme = dracula\n' >"$CONF/bad2.conf"
expect_match "unknown key suggestion" "did you mean 'theme'" "$("$BIN" --config "$CONF/bad2.conf" --list 2>&1)"
printf 'header = "unterminated\n' >"$CONF/bad3.conf"
expect_match "unterminated quote" "bad3.conf:1:10: unterminated quoted string" "$("$BIN" --config "$CONF/bad3.conf" --list 2>&1)"
printf 'folder ./www\n' >"$CONF/bad4.conf"
expect_match "missing '='" "bad4.conf:1:8: expected '='" "$("$BIN" --config "$CONF/bad4.conf" --list 2>&1)"
printf 'spa = maybe\n' >"$CONF/bad5.conf"
expect_match "bad boolean" "bad5.conf:1:7: expected a boolean" "$("$BIN" --config "$CONF/bad5.conf" --list 2>&1)"

section "CLI validation"
"$BIN" --theme nope --list >/dev/null 2>&1
expect "unknown theme → exit 2" 2 "$?"
"$BIN" --bogus >/dev/null 2>&1
expect "unknown flag → exit 2" 2 "$?"
"$BIN" "$TMP/does-not-exist" --list >/dev/null 2>&1
expect "missing folder → exit 1" 1 "$?"
"$BIN" "$SITE" -p 18600 "$SITE" -p 18600 --list >/dev/null 2>&1
expect "duplicate ports → exit 1" 1 "$?"
"$BIN" --header 'Content-Length: 5' --list >/dev/null 2>&1
expect "managed header rejected" 2 "$?"
"$BIN" --header $'X-Bad: a\rb' --list >/dev/null 2>&1
expect "CR in header rejected" 2 "$?"
expect_match "--version" "^localfs [0-9]+\.[0-9]+\.[0-9]+" "$("$BIN" --version)"
expect_match "--help lists hotkeys" "TUI HOTKEYS" "$("$BIN" --help)"
for t in catppuccin dracula nord gruvbox mono; do
    expect_match "theme '$t' accepted" "theme +$t" "$("$BIN" --theme "$t" "$SITE" --list)"
done
start "$SITE"
"$BIN" --no-tui "$SITE" --port "$PORT" >"$TMP/busy.log" 2>&1
expect "port in use → exit 1" 1 "$?"
expect_match "port-in-use message" "cannot bind" "$(cat "$TMP/busy.log")"
stop

section "Multiple sites"
"$BIN" --no-tui "$SITE" --port 0 >/dev/null 2>&1
expect "port 0 rejected" 2 "$?"
start "$SITE" "$CONF/www"
SECOND=$((PORT + 1))
expect "second site on next port" "conf site" "$(curl -s --max-time 3 "http://127.0.0.1:$SECOND/")"
stop

section "LAN QR code (--qr)"
OUT=$(NO_COLOR=1 "$BIN" --no-tui --qr --host 0.0.0.0 --port "$(free_port)" "$SITE" 2>&1 & sleep 1; kill -TERM $! 2>/dev/null; wait)
if printf '%s' "$OUT" | grep -q "Scan to open"; then
    expect_match "QR rendered with block glyphs" "[▀▄█]" "$OUT"
else
    expect_match "QR explains missing LAN address" "no LAN interface" "$OUT"
fi
OUT=$("$BIN" --no-tui --qr --port "$(free_port)" "$SITE" 2>&1 & sleep 0.7; kill -TERM $! 2>/dev/null; wait)
expect_match "QR on loopback explains --host" "host 0.0.0.0" "$OUT"

# ------------------------------------------------------------------ summary

TOTAL=$((PASS + FAIL))
printf '\n'
if [ "$FAIL" -eq 0 ]; then
    printf '%s%s✓ all %d tests passed%s\n' "$C_OK" "$C_B" "$TOTAL" "$C_N"
    exit 0
fi
printf '%s%s✗ %d of %d tests failed%s\n' "$C_ERR" "$C_B" "$FAIL" "$TOTAL" "$C_N"
exit 1
