#!/usr/bin/env bash
set -u
cd "$(dirname "$0")/.."

BIN=./httpd
PORT=${PORT:-18080}
URL="http://127.0.0.1:$PORT"
WORK=$(mktemp -d)
ROOT="$WORK/www"
LOG="$WORK/server.log"
PASS=0
FAIL=0

cleanup() {
    [ -n "${PID:-}" ] && kill "$PID" 2>/dev/null
    chmod -R u+rwX "$WORK" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

check() {
    if [ "$2" == "$3" ]; then
        printf '  \e[32mPASS\e[0m %s\n' "$1"; PASS=$((PASS + 1))
    else
        printf '  \e[31mFAIL\e[0m %s (expected "%s", got "%s")\n' "$1" "$2" "$3"; FAIL=$((FAIL + 1))
    fi
}

code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }

raw() {
    exec 3<>"/dev/tcp/127.0.0.1/$PORT"
    printf '%b' "$1" >&3
    head -n1 <&3 | tr -d '\r'
    exec 3<&-
}

rawall() {
    exec 3<>"/dev/tcp/127.0.0.1/$PORT"
    printf '%b' "$1" >&3
    timeout 5 cat <&3
    exec 3<&-
}

statuses() { grep -ao 'HTTP/1.1 [0-9]\{3\}' | cut -d' ' -f2 | paste -sd' '; }

slow_headers() {
    exec 4<>"/dev/tcp/127.0.0.1/$PORT"
    printf 'GET / HTTP/1.1\r\nHost: x\r\n' >&4
    local t0=$SECONDS
    timeout 20 cat <&4 >/dev/null
    echo $((SECONDS - t0)) > "$WORK/slow_headers"
    exec 4<&-
}

idle_keepalive() {
    exec 5<>"/dev/tcp/127.0.0.1/$PORT"
    printf 'GET /style.css HTTP/1.1\r\nHost: x\r\n\r\n' >&5
    local t0=$SECONDS
    timeout 20 cat <&5 >/dev/null
    echo $((SECONDS - t0)) > "$WORK/idle_keepalive"
    exec 5<&-
}

in_range() { [ "$1" -ge "$2" ] && [ "$1" -le "$3" ] && echo yes || echo "no ($1 s)"; }

wait_ready() {
    for _ in $(seq 50); do
        curl -s -o /dev/null "$URL/" && return
        sleep 0.1
    done
}

echo "Preparing document root in $ROOT"
cp -r www "$ROOT"
echo secret > "$ROOT/secret.txt" && chmod 000 "$ROOT/secret.txt"
echo hidden > "$ROOT/.hidden"
mkdir -p "$ROOT/empty_dir" "$ROOT/sub"
echo '<h1>sub</h1>' > "$ROOT/sub/index.html"
echo space > "$ROOT/a b.txt"
ln -s /etc/passwd "$ROOT/passwd_link"
mkfifo "$ROOT/pipe"
head -c $((128 * 1024 * 1024)) /dev/urandom > "$ROOT/big.bin"
head -c $((4 * 1024 * 1024)) /dev/zero > "$WORK/body.bin"

$BIN -p "$PORT" -r "$ROOT" -w 2 -l "$LOG" >/dev/null &
PID=$!
wait_ready

echo "Basic responses"
check "GET / -> 200"                   200 "$(code "$URL/")"
check "GET /style.css -> 200"          200 "$(code "$URL/style.css")"
check "Content-Type text/css"          "text/css; charset=utf-8" \
      "$(curl -s -o /dev/null -w '%{content_type}' "$URL/style.css")"
check "HEAD / -> 200"                  200 "$(code -I "$URL/")"
check "HEAD / has no body"             0 "$(curl -s -I -o /dev/null -w '%{size_download}' "$URL/")"
check "HEAD Content-Length = size"     "$(stat -c %s "$ROOT/index.html")" \
      "$(curl -s -I "$URL/" | tr -d '\r' | awk -F': ' 'tolower($1)=="content-length"{print $2}')"
check "GET /missing -> 404"            404 "$(code "$URL/missing.html")"
check "GET /sub -> 301"                301 "$(code "$URL/sub")"
check "GET /sub/ -> 200"               200 "$(code "$URL/sub/")"
check "query string ignored"           200 "$(code "$URL/index.html?x=1")"
check "%20 in file name -> 200"        200 "$(code "$URL/a%20b.txt")"
check "absolute-form target -> 200"    "HTTP/1.1 200 OK" "$(raw 'GET http://x/style.css HTTP/1.1\r\nHost: x\r\n\r\n')"
check "leading empty line ignored"     "HTTP/1.1 200 OK" "$(raw '\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n')"

echo "Methods"
check "POST -> 405"                    405 "$(code -X POST -d x "$URL/")"
check "DELETE -> 405"                  405 "$(code -X DELETE "$URL/")"
check "405 has Allow header"           "GET, HEAD" \
      "$(curl -s -D - -o /dev/null -X PUT "$URL/" | tr -d '\r' | awk -F': ' 'tolower($1)=="allow"{print $2}')"
check "garbage -> 400"                 "HTTP/1.1 400 Bad Request" "$(raw 'garbage\r\n\r\n')"
check "HTTP/1.1 without Host -> 400"   "HTTP/1.1 400 Bad Request" "$(raw 'GET / HTTP/1.1\r\n\r\n')"
check "HTTP/2.0 -> 505"                "HTTP/1.1 505 HTTP Version Not Supported" "$(raw 'GET / HTTP/2.0\r\n\r\n')"
check "HTTP/1.0 -> 200"                "HTTP/1.1 200 OK" "$(raw 'GET / HTTP/1.0\r\n\r\n')"
check "POST 4 MiB body: 405 delivered" 405 "$(code -H 'Expect:' --data-binary @"$WORK/body.bin" "$URL/")"
check "HEAD with error has no body"    0 "$(rawall 'HEAD / HTTP/1.1\r\n\r\n' | grep -c '<html')"

echo "Security"
check "no read permission -> 403"      403 "$(code "$URL/secret.txt")"
check "dir without index -> 403"       403 "$(code "$URL/empty_dir/")"
check "../ traversal -> 403"           403 "$(code --path-as-is "$URL/../../etc/passwd")"
check "%2e%2e traversal -> 403"        403 "$(code --path-as-is "$URL/%2e%2e/%2e%2e/etc/passwd")"
check "%2f-encoded traversal -> 403"   403 "$(code --path-as-is "$URL/..%2f..%2fetc%2fpasswd")"
check "symlink outside root -> 403"    403 "$(code "$URL/passwd_link")"
check "hidden file -> 403"             403 "$(code "$URL/.hidden")"
check "%00 in path -> 400"             400 "$(code --path-as-is "$URL/index.html%00.txt")"
check "huge headers -> 431"            "HTTP/1.1 431 Request Header Fields Too Large" \
      "$(raw "GET / HTTP/1.1\r\nHost: x\r\nX-Big: $(head -c 9000 /dev/zero | tr '\0' a)\r\n\r\n")"
check "FIFO in root -> 403, no hang"   403 "$(code -m 3 "$URL/pipe")"
check "server alive after FIFO"        200 "$(code -m 3 "$URL/")"
check "invalid Content-Length -> 400, no smuggling" "400" \
      "$(rawall 'GET / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\nGET /x HTTP/1.1\r\nHost: x\r\n\r\n' | statuses)"
check "duplicate Host -> 400"          "HTTP/1.1 400 Bad Request" "$(raw 'GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n')"
check "space before colon -> 400"      "HTTP/1.1 400 Bad Request" "$(raw 'GET / HTTP/1.1\r\nHost : a\r\n\r\n')"

echo "Keep-alive"
check "2 requests over 1 connection"   "1 0" \
      "$(curl -s -o /dev/null -o /dev/null -w '%{num_connects}\n' "$URL/" "$URL/style.css" | paste -sd' ')"
check "3 pipelined requests"           "200 200 404" \
      "$(rawall 'GET /style.css HTTP/1.1\r\nHost: x\r\n\r\nHEAD / HTTP/1.1\r\nHost: x\r\n\r\nGET /no HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n' | statuses)"

echo "Timeouts (checked in background, ~10 s)"
slow_headers &
idle_keepalive &

echo "Large file (128 MiB)"
check "big.bin Content-Length"         134217728 \
      "$(curl -s -I "$URL/big.bin" | tr -d '\r' | awk -F': ' 'tolower($1)=="content-length"{print $2}')"
curl -s -o "$WORK/dl.bin" "$URL/big.bin"
check "big.bin content matches"        ok "$(cmp -s "$ROOT/big.bin" "$WORK/dl.bin" && echo ok || echo diff)"

echo "Parallel downloads (8 x 128 MiB, 2 workers)"
EXPECTED=$(sha256sum < "$ROOT/big.bin" | cut -d' ' -f1)
for i in $(seq 8); do
    curl -s "$URL/big.bin" | sha256sum | cut -d' ' -f1 > "$WORK/p$i.sha" &
done
wait $(jobs -p | grep -v "^$PID$") 2>/dev/null
OK=0
for i in $(seq 8); do [ "$(cat "$WORK/p$i.sha")" == "$EXPECTED" ] && OK=$((OK + 1)); done
check "all 8 downloads intact"         8 "$OK"
check "slow headers closed in ~10 s"   yes "$(in_range "$(cat "$WORK/slow_headers")" 9 12)"
check "idle keep-alive closed in ~10 s" yes "$(in_range "$(cat "$WORK/idle_keepalive")" 9 12)"

echo "Process management"
WPID=$(pgrep -P "$PID" | head -n1)
kill -9 "$WPID"
sleep 0.5
check "crashed worker respawned"       2 "$(pgrep -P "$PID" | wc -l)"
check "server still answers"           200 "$(code "$URL/")"

echo "Logging"
check "access log written"             yes "$(grep -q '\[ACCESS\].*"GET / HTTP/1.1" 200' "$LOG" && echo yes || echo no)"
check "traversal attempt logged"       yes "$(grep -q 'forbidden path rejected' "$LOG" && echo yes || echo no)"

echo "Graceful shutdown"
kill -TERM "$PID"
wait "$PID"
check "exit code 0 on SIGTERM"         0 "$?"
check "no processes left"              0 "$(pgrep -f "$BIN -p $PORT" | wc -l)"
PID=

echo "Master process killed with SIGKILL"
$BIN -p "$PORT" -r "$ROOT" -w 2 -l "$LOG" >/dev/null &
PID=$!
wait_ready
kill -9 "$PID"
wait "$PID" 2>/dev/null
sleep 1
check "workers exit with the master"   0 "$(pgrep -f "$BIN -p $PORT" | wc -l)"
PID=

echo
echo "Passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
