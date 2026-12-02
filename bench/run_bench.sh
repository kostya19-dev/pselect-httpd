#!/usr/bin/env bash
set -u
cd "$(dirname "$0")/.."
make -s httpd bench/loadgen || exit 1

PORT=${PORT:-18090}
THREADS=${THREADS:-4}
REPEAT=${REPEAT:-3}
REPEAT_CONNS=${REPEAT_CONNS:-1}
ROOT="$HOME/httpd_bench_www"
OUT="bench/results/$(date +%Y%m%d_%H%M%S)"
mkdir -p "$ROOT" "$OUT"

echo "Preparing files in $ROOT"
cp www/* "$ROOT/"
for spec in 1k:1024 100k:102400 1m:1048576 10m:10485760 128m:134217728; do
    name=${spec%%:*}; size=${spec#*:}
    [ "$(stat -c %s "$ROOT/$name.bin" 2>/dev/null)" == "$size" ] ||
        head -c "$size" /dev/urandom > "$ROOT/$name.bin"
done

{
    echo "date:    $(date '+%Y-%m-%d %H:%M:%S')"
    echo "kernel:  $(uname -r)"
    echo "cpu:     $(lscpu | sed -n 's/^Model name: *//p'), $(nproc) logical CPUs"
    echo "memory:  $(free -m | awk '/Mem:/{print $2}') MiB"
    echo "server:  $(grep -o '"pselect-httpd[^"]*"' src/config.h | tr -d '"')"
    echo "loadgen: $THREADS threads, same machine (loopback)"
    echo "repeats: $REPEAT (throughput, scaling), $REPEAT_CONNS (max connections)"
} > "$OUT/env.txt"
cat "$OUT/env.txt"

SPID=
start_server() {
    ./httpd -p "$PORT" -r "$ROOT" -w "$1" -q -l "$OUT/server.log" >/dev/null &
    SPID=$!
    for _ in $(seq 50); do
        curl -s -o /dev/null "http://127.0.0.1:$PORT/" && return
        sleep 0.1
    done
    echo "server did not start"; exit 1
}
stop_server() { kill "$SPID"; wait "$SPID" 2>/dev/null; SPID=; }
trap '[ -n "$SPID" ] && kill "$SPID"' EXIT

HDR="workers,path,conns,threads,elapsed,interval,connected,served,waiting,connecting,failed,responses,non200,bytes,agg_MiBps,rps,pc_min,pc_median,pc_avg,pc_max,jain,lat_avg_ms,lat_max_ms"

run() {
    local csv=$1 w=$2; shift 2
    echo "--- workers=$w loadgen $*"
    ./bench/loadgen -p "$PORT" -t "$THREADS" "$@" | tee -a "$OUT/raw.txt" |
        grep -v '^CSV' | sed 's/^/    /'
    tail -n1 "$OUT/raw.txt" | sed "s/^CSV,/$w,/" >> "$csv"
    sleep 2
}

echo; echo "=== 1. Max simultaneous connections ==="
CSV1="$OUT/max_conns.csv"; echo "$HDR" > "$CSV1"
for r in $(seq "$REPEAT_CONNS"); do
    for cfg in "1:500 1000 2000" "2:2000 3000" "4:4000 5000" "8:4000 8000 10000 12000"; do
        w=${cfg%%:*}
        start_server "$w"
        for n in ${cfg#*:}; do
            run "$CSV1" "$w" -u /1k.bin -c "$n" -d 12 -i 1
        done
        stop_server
    done
done

echo; echo "=== 2. Throughput (8 workers), $REPEAT rounds ==="
CSV2="$OUT/throughput.csv"; echo "$HDR" > "$CSV2"
start_server 8
for r in $(seq "$REPEAT"); do
    echo "### round $r/$REPEAT"
    for f in 1k 1m 10m 128m; do
        for c in 1 10 100 500 1000; do
            run "$CSV2" 8 -u "/$f.bin" -c "$c" -d 10
        done
    done
done
stop_server

echo; echo "=== 3. Scaling by worker count (1m.bin, 100 conns), $REPEAT rounds ==="
CSV3="$OUT/scaling.csv"; echo "$HDR" > "$CSV3"
for r in $(seq "$REPEAT"); do
    echo "### round $r/$REPEAT"
    for w in 1 2 4 8; do
        start_server "$w"
        run "$CSV3" "$w" -u /1m.bin -c 100 -d 10
        stop_server
    done
done

bash bench/summarize.sh "$OUT" > "$OUT/summary.md"
echo; echo "Results: $OUT"
cat "$OUT/summary.md"
