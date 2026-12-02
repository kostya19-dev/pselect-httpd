#!/usr/bin/env bash
set -euo pipefail

out=${1:?usage: summarize.sh RESULTS_DIR}

read -r -d '' TABLE_AWK <<'AWK' || true
function value(key, index_, name,   parts) {
    split(rows[key, index_], parts, ",")
    return parts[column[name]] + 0
}

function text(line, name,   parts) {
    split(line, parts, ",")
    return parts[column[name]]
}

function number(line, name) {
    return text(line, name) + 0
}

function sortRuns(key, name,   n, i, j, moving) {
    n = count[key]
    for (i = 1; i <= n; i++) {
        sorted[i] = i
    }
    for (i = 2; i <= n; i++) {
        moving = sorted[i]
        j = i - 1
        while (j >= 1 && value(key, sorted[j], name) > value(key, moving, name)) {
            sorted[j + 1] = sorted[j]
            j--
        }
        sorted[j + 1] = moving
    }
    return n
}

function medianRun(key, name,   n) {
    n = sortRuns(key, name)
    return rows[key, sorted[int((n - 1) / 2) + 1]]
}

function median(key, name,   n) {
    n = sortRuns(key, name)
    if (n % 2) {
        return value(key, sorted[(n + 1) / 2], name)
    }
    return (value(key, sorted[n / 2], name) + value(key, sorted[n / 2 + 1], name)) / 2
}

function spread(key, name, format,   middle, n) {
    middle = sprintf(format, median(key, name))
    n = sortRuns(key, name)
    if (n == 1) {
        return middle
    }
    return middle " (" sprintf(format, value(key, sorted[1], name)) "–" sprintf(format, value(key, sorted[n], name)) ")"
}

function variation(key, name,   n, i, sum, mean, squares) {
    n = count[key]
    if (n < 2) {
        return "—"
    }
    for (i = 1; i <= n; i++) {
        sum += value(key, i, name)
    }
    mean = sum / n
    if (mean == 0) {
        return "—"
    }
    for (i = 1; i <= n; i++) {
        squares += (value(key, i, name) - mean) ^ 2
    }
    return sprintf("%.0f%%", sqrt(squares / (n - 1)) / mean * 100)
}

function connections(key,   run, workers) {
    run = medianRun(key, "served")
    workers = int(number(run, "workers"))
    printf "| %d | %d | %d | %s | %.0f | %.0f | %.0f | %.0f | %d |\n", workers, workers * 1016,
        int(number(run, "conns")), spread(key, "served", "%.0f"), number(run, "waiting"),
        number(run, "connecting"), number(run, "failed"), number(run, "rps"), count[key]
}

function throughput(key,   run) {
    run = medianRun(key, "agg_MiBps")
    printf "| %s | %d | %s | %s | %.0f | %.2f / %.2f / %.2f | %.3f | %.2f | %d |\n", text(run, "path"),
        int(number(run, "conns")), spread(key, "agg_MiBps", "%.1f"), variation(key, "agg_MiBps"),
        median(key, "rps"), number(run, "pc_min"), number(run, "pc_median"), number(run, "pc_max"),
        number(run, "jain"), number(run, "lat_avg_ms"), count[key]
}

function scaling(key,   run) {
    run = medianRun(key, "agg_MiBps")
    printf "| %d | %s | %s | %.0f | %.2f | %.3f | %d |\n", int(number(run, "workers")),
        spread(key, "agg_MiBps", "%.1f"), variation(key, "agg_MiBps"), median(key, "rps"),
        number(run, "pc_median"), number(run, "jain"), count[key]
}

NR == 1 {
    for (i = 1; i <= NF; i++) {
        column[$i] = i
    }
    next
}

{
    key = ($column["workers"] + 0) SUBSEP $column["path"] SUBSEP ($column["conns"] + 0) SUBSEP ($column["interval"] + 0)
    if (!(key in count)) {
        order[++groups] = key
        count[key] = 0
    }
    rows[key, ++count[key]] = $0
}

END {
    for (g = 1; g <= groups; g++) {
        if (mode == "connections") {
            connections(order[g])
        } else if (mode == "throughput") {
            throughput(order[g])
        } else {
            scaling(order[g])
        }
    }
}
AWK

table() {
    local csv=$1 mode=$2
    if [ -f "$csv" ]; then
        LC_ALL=C awk -F, -v mode="$mode" "$TABLE_AWK" "$csv"
    fi
}

cat <<EOF
# Результаты нагрузочного тестирования

\`\`\`
$(cat "$out/env.txt")
\`\`\`

Формат «медиана (min–max)» — по повторам одного замера; КВ — коэффициент вариации (стандартное отклонение / среднее).

## 1. Максимальное число одновременно обслуживаемых соединений

Каждое соединение отправляет запрос /1k.bin раз в секунду в течение 12 с.

| Процессов | Предел (N×1016) | Открыто | Обслужено | Ждут ответа | Не подключены | Ошибки | Запросов/с | Повторов |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
EOF
table "$out/max_conns.csv" connections

cat <<'EOF'

## 2. Скорость отдачи (8 процессов, 10 с на замер)

| Файл | Соединений | Совокупно, MiB/s | КВ | Запросов/с | На соединение: min / медиана / max, MiB/s | Джайн | Задержка ср., мс | Повторов |
|---|---:|---:|---:|---:|---|---:|---:|---:|
EOF
table "$out/throughput.csv" throughput

cat <<'EOF'

## 3. Масштабирование по числу процессов (/1m.bin, 100 соединений)

| Процессов | Совокупно, MiB/s | КВ | Запросов/с | На соединение (медиана), MiB/s | Джайн | Повторов |
|---:|---:|---:|---:|---:|---:|---:|
EOF
table "$out/scaling.csv" scaling
