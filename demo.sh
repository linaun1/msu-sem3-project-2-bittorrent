#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TRACKER="$ROOT_DIR/tracker"
PEER="$ROOT_DIR/peer"

TMPDIR="$(mktemp -d)"
PIDS=()

cleanup() {
    for pid in "${PIDS[@]:-}"; do
        if kill -0 "$pid" 2>/dev/null; then
            kill -TERM "$pid" 2>/dev/null || true
        fi
    done
    sleep 0.2
    for pid in "${PIDS[@]:-}"; do
        if kill -0 "$pid" 2>/dev/null; then
            kill -KILL "$pid" 2>/dev/null || true
        fi
        wait "$pid" 2>/dev/null || true
    done
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

fail() {
    echo "[FAIL] $*" >&2
    exit 1
}

pass() {
    echo "[PASS] $*"
}

wait_port() {
    local port="$1"
    local pid="${2:-}"
    for _ in $(seq 1 100); do
        if [[ -n "$pid" ]] && ! kill -0 "$pid" 2>/dev/null; then
            fail "процесс (pid=$pid) завершился раньше открытия порта $port"
        fi
        if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
            exec 3>&-
            exec 3<&-
            return 0
        fi
        sleep 0.05
    done
    fail "порт $port не открылся вовремя"
}

send_tcp_line() {
    local port="$1"
    local line="$2"
    local reply=""
    exec 3<>"/dev/tcp/127.0.0.1/$port"
    printf "%s\n" "$line" >&3
    IFS= read -r -t 5 reply <&3 || true
    exec 3>&-
    exec 3<&-
    printf "%s" "${reply%$'\r'}"
}

stop_pid() {
    local pid="$1"
    if kill -0 "$pid" 2>/dev/null; then
        kill -TERM "$pid" 2>/dev/null || true
    fi
    wait "$pid" || fail "процесс pid=$pid завершился с ошибкой"
}

echo "=== Сборка проекта ==="
make -C "$ROOT_DIR" clean >/dev/null
make -C "$ROOT_DIR"

TRACKER_PORT=19200
"$TRACKER" "$TRACKER_PORT" >"$TMPDIR/tracker.log" 2>&1 &
TRACKER_PID=$!
PIDS+=("$TRACKER_PID")
wait_port "$TRACKER_PORT" "$TRACKER_PID"
echo "Трекер запущен на порту $TRACKER_PORT (pid=$TRACKER_PID)"

echo ""
echo "=== Сценарий 1: один раздающий, один качающий ==="
mkdir -p "$TMPDIR/s1_seed" "$TMPDIR/s1_dl"
dd if=/dev/urandom of="$TMPDIR/s1_seed/file1.bin" bs=1024 count=200 status=none
(cd "$TMPDIR/s1_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19201 file1.bin) >"$TMPDIR/s1_seed.log" 2>&1 &
S1_PID=$!
PIDS+=("$S1_PID")
wait_port 19201 "$S1_PID"
sleep 0.1

(cd "$TMPDIR/s1_dl" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 file1.bin) >"$TMPDIR/s1_dl.log" 2>&1
cmp "$TMPDIR/s1_seed/file1.bin" "$TMPDIR/s1_dl/file1.bin" || fail "Сценарий 1: файлы не совпали"
[[ ! -e "$TMPDIR/s1_dl/file1.bin.part" ]] || fail "Сценарий 1: остался .part"
pass "Сценарий 1: файл побайтово совпал с оригиналом"

echo ""
echo "=== Сценарий 2: два раздающих ==="
mkdir -p "$TMPDIR/s2_a" "$TMPDIR/s2_b" "$TMPDIR/s2_dl"
dd if=/dev/urandom of="$TMPDIR/s2_a/multi.bin" bs=1024 count=1024 status=none
cp "$TMPDIR/s2_a/multi.bin" "$TMPDIR/s2_b/multi.bin"

(cd "$TMPDIR/s2_a" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19202 multi.bin) >"$TMPDIR/s2_a.log" 2>&1 &
S2A_PID=$!
PIDS+=("$S2A_PID")
(cd "$TMPDIR/s2_b" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19203 multi.bin) >"$TMPDIR/s2_b.log" 2>&1 &
S2B_PID=$!
PIDS+=("$S2B_PID")
wait_port 19202 "$S2A_PID"
wait_port 19203 "$S2B_PID"
sleep 0.15

(cd "$TMPDIR/s2_dl" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 multi.bin) >"$TMPDIR/s2_dl.log" 2>&1
cmp "$TMPDIR/s2_a/multi.bin" "$TMPDIR/s2_dl/multi.bin" || fail "Сценарий 2: файлы не совпали"
grep -q "from 127.0.0.1:19202" "$TMPDIR/s2_dl.log" || fail "Сценарий 2: нет кусков от первого раздающего"
grep -q "from 127.0.0.1:19203" "$TMPDIR/s2_dl.log" || fail "Сценарий 2: нет кусков от второго раздающего"
stop_pid "$S2A_PID"
stop_pid "$S2B_PID"
pass "Сценарий 2: куски пришли от обоих раздающих, файл совпал"

echo ""
echo "=== Сценарий 3: качающий стал раздающим ==="
mkdir -p "$TMPDIR/s3_p2" "$TMPDIR/s3_p3"
(cd "$TMPDIR/s3_p2" && exec "$PEER" get 127.0.0.1 "$TRACKER_PORT" 19204 file1.bin) >"$TMPDIR/s3_p2.log" 2>&1 &
P2_PID=$!
PIDS+=("$P2_PID")
wait_port 19204 "$P2_PID"
sleep 0.15

# Останавливаем исходного раздающего S1_PID
stop_pid "$S1_PID"

(cd "$TMPDIR/s3_p3" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 file1.bin) >"$TMPDIR/s3_p3.log" 2>&1
cmp "$TMPDIR/s1_seed/file1.bin" "$TMPDIR/s3_p3/file1.bin" || fail "Сценарий 3: файлы не совпали"
grep -q "from 127.0.0.1:19204" "$TMPDIR/s3_p3.log" || fail "Сценарий 3: третий пир не скачал у второго"
stop_pid "$P2_PID"
pass "Сценарий 3: после остановки исходного сида третий пир скачал у второго"

echo ""
echo "=== Сценарий 4: один из раздающих завершён посреди загрузки ==="
mkdir -p "$TMPDIR/s4_a" "$TMPDIR/s4_b" "$TMPDIR/s4_dl"
dd if=/dev/urandom of="$TMPDIR/s4_a/big.bin" bs=1024 count=8192 status=none
cp "$TMPDIR/s4_a/big.bin" "$TMPDIR/s4_b/big.bin"

(cd "$TMPDIR/s4_a" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19205 big.bin) >"$TMPDIR/s4_a.log" 2>&1 &
S4A_PID=$!
PIDS+=("$S4A_PID")
(cd "$TMPDIR/s4_b" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19206 big.bin) >"$TMPDIR/s4_b.log" 2>&1 &
S4B_PID=$!
PIDS+=("$S4B_PID")
wait_port 19205 "$S4A_PID"
wait_port 19206 "$S4B_PID"
sleep 0.15

(cd "$TMPDIR/s4_dl" && exec "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 big.bin) >"$TMPDIR/s4_dl.log" 2>&1 &
DL4_PID=$!
PIDS+=("$DL4_PID")

# Дожидаемся первых кусков от s4_a и жёстко убиваем его посреди загрузки
for _ in $(seq 1 200); do
    if grep -q "from 127.0.0.1:19205" "$TMPDIR/s4_dl.log" 2>/dev/null; then
        kill -KILL "$S4A_PID" 2>/dev/null || true
        break
    fi
    if ! kill -0 "$DL4_PID" 2>/dev/null; then
        break
    fi
    sleep 0.01
done
wait "$S4A_PID" 2>/dev/null || true
wait "$DL4_PID" || fail "Сценарий 4: загрузка не завершилась после падения сида"
cmp "$TMPDIR/s4_b/big.bin" "$TMPDIR/s4_dl/big.bin" || fail "Сценарий 4: файл не совпал"
stop_pid "$S4B_PID"
pass "Сценарий 4: загрузка успешно завершилась за счёт оставшегося сида"

echo ""
echo "=== Сценарий 5: файл 0 байт и файл некратного размера ==="
mkdir -p "$TMPDIR/s5_seed" "$TMPDIR/s5_dl"
: > "$TMPDIR/s5_seed/empty.bin"
dd if=/dev/urandom of="$TMPDIR/s5_seed/odd.bin" bs=1 count=50000 status=none

(cd "$TMPDIR/s5_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19207 empty.bin) >"$TMPDIR/s5_e.log" 2>&1 &
S5E_PID=$!
PIDS+=("$S5E_PID")
(cd "$TMPDIR/s5_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19208 odd.bin) >"$TMPDIR/s5_o.log" 2>&1 &
S5O_PID=$!
PIDS+=("$S5O_PID")
wait_port 19207 "$S5E_PID"
wait_port 19208 "$S5O_PID"
sleep 0.15

(cd "$TMPDIR/s5_dl" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 empty.bin) >"$TMPDIR/s5_dl_e.log" 2>&1
(cd "$TMPDIR/s5_dl" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 odd.bin) >"$TMPDIR/s5_dl_o.log" 2>&1
cmp "$TMPDIR/s5_seed/empty.bin" "$TMPDIR/s5_dl/empty.bin" || fail "Сценарий 5: empty.bin не совпал"
cmp "$TMPDIR/s5_seed/odd.bin" "$TMPDIR/s5_dl/odd.bin" || fail "Сценарий 5: odd.bin не совпал"
stop_pid "$S5E_PID"
stop_pid "$S5O_PID"
pass "Сценарий 5: файлы 0 байт и 50000 байт переданы корректно"

echo ""
echo "=== Сценарий 6: отклонение ../etc/passwd и NOFILE ==="
mkdir -p "$TMPDIR/s6_seed"
printf "safe content\n" > "$TMPDIR/s6_seed/safe.txt"
(cd "$TMPDIR/s6_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19209 safe.txt) >"$TMPDIR/s6_seed.log" 2>&1 &
S6_PID=$!
PIDS+=("$S6_PID")
wait_port 19209 "$S6_PID"
sleep 0.1

R_TR_BAD="$(send_tcp_line "$TRACKER_PORT" "GET ../etc/passwd")"
[[ "$R_TR_BAD" == ERR* ]] || fail "Сценарий 6: трекер не отклонил ../etc/passwd ($R_TR_BAD)"

R_TR_MISS="$(send_tcp_line "$TRACKER_PORT" "GET nonexistent.bin")"
[[ "$R_TR_MISS" == "NOFILE" ]] || fail "Сценарий 6: ожидался NOFILE, получено: $R_TR_MISS"

R_PEER_BAD="$(send_tcp_line 19209 "PIECE ../etc/passwd 0")"
[[ "$R_PEER_BAD" == "ERR" ]] || fail "Сценарий 6: раздающий не отклонил ../etc/passwd ($R_PEER_BAD)"

stop_pid "$S6_PID"
pass "Сценарий 6: ../etc/passwd отклонён на трекере и пире, несуществующий файл дал NOFILE"

echo ""
echo "=== Сценарий 7: раздающий отдаёт испорченные данные ==="
mkdir -p "$TMPDIR/s7_seed" "$TMPDIR/s7_dl"
dd if=/dev/zero of="$TMPDIR/s7_seed/corrupt.bin" bs=1024 count=64 status=none
(cd "$TMPDIR/s7_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19210 corrupt.bin) >"$TMPDIR/s7_seed.log" 2>&1 &
S7_PID=$!
PIDS+=("$S7_PID")
wait_port 19210 "$S7_PID"
sleep 0.15

# Портим байт на диске раздающего уже после ANNOUNCE
printf '\xff' | dd of="$TMPDIR/s7_seed/corrupt.bin" bs=1 seek=20000 count=1 conv=notrunc status=none

if (cd "$TMPDIR/s7_dl" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 corrupt.bin) >"$TMPDIR/s7_dl.log" 2>&1; then
    fail "Сценарий 7: загрузка битого файла не должна была завершиться успешно"
fi
grep -q "hash mismatch" "$TMPDIR/s7_dl.log" || fail "Сценарий 7: в логе нет сообщения о несовпадении хеша"
[[ ! -e "$TMPDIR/s7_dl/corrupt.bin" ]] || fail "Сценарий 7: битый файл не был отброшен"
[[ ! -e "$TMPDIR/s7_dl/corrupt.bin.part" ]] || fail "Сценарий 7: остался .part от битого файла"
stop_pid "$S7_PID"
pass "Сценарий 7: битый файл отклонён по хешу и удалён"

echo ""
echo "=== Сценарий 8: 20 одновременных клиентов на трекере и на пире ==="
mkdir -p "$TMPDIR/s8_seed"
dd if=/dev/urandom of="$TMPDIR/s8_seed/load.bin" bs=1024 count=128 status=none
(cd "$TMPDIR/s8_seed" && exec "$PEER" seed 127.0.0.1 "$TRACKER_PORT" 19211 load.bin) >"$TMPDIR/s8_seed.log" 2>&1 &
S8_PID=$!
PIDS+=("$S8_PID")
wait_port 19211 "$S8_PID"
sleep 0.15

# 20 параллельных запросов к трекеру
TR_PIDS=()
for i in $(seq 1 20); do
    (
        resp="$(send_tcp_line "$TRACKER_PORT" "GET load.bin")"
        [[ "$resp" == FILE* ]] || exit 1
    ) &
    TR_PIDS+=("$!")
done
for pid in "${TR_PIDS[@]}"; do
    wait "$pid" || fail "Сценарий 8: один из 20 клиентов трекера завершился с ошибкой"
done

# 20 параллельных скачиваний с одного раздающего пира
DL_PIDS=()
for i in $(seq 1 20); do
    mkdir -p "$TMPDIR/s8_c_$i"
    (cd "$TMPDIR/s8_c_$i" && "$PEER" get 127.0.0.1 "$TRACKER_PORT" 0 load.bin) >"$TMPDIR/s8_c_$i.log" 2>&1 &
    DL_PIDS+=("$!")
done
for i in $(seq 1 20); do
    wait "${DL_PIDS[$((i - 1))]}" || fail "Сценарий 8: клиент #$i не смог скачать файл"
    cmp "$TMPDIR/s8_seed/load.bin" "$TMPDIR/s8_c_$i/load.bin" || fail "Сценарий 8: файл клиента #$i не совпал"
done
stop_pid "$S8_PID"
pass "Сценарий 8: 20 одновременных клиентов на трекере и на пире прошли без сбоев"

# Штатно останавливаем основной трекер
stop_pid "$TRACKER_PID"

if command -v valgrind >/dev/null 2>&1; then
    echo ""
    echo "=== Проверка Valgrind (память и дескрипторы) ==="
    VG_TR_PORT=19220
    VG_SEED_PORT=19221
    mkdir -p "$TMPDIR/vg_seed" "$TMPDIR/vg_dl"
    dd if=/dev/urandom of="$TMPDIR/vg_seed/vg.bin" bs=1024 count=64 status=none

    valgrind --leak-check=full --show-leak-kinds=all --track-fds=yes --error-exitcode=42 \
        "$TRACKER" "$VG_TR_PORT" >"$TMPDIR/vg_tr.log" 2>&1 &
    VG_TR_PID=$!
    PIDS+=("$VG_TR_PID")
    wait_port "$VG_TR_PORT" "$VG_TR_PID"

    (cd "$TMPDIR/vg_seed" && exec valgrind --leak-check=full --show-leak-kinds=all --track-fds=yes --error-exitcode=42 \
        "$PEER" seed 127.0.0.1 "$VG_TR_PORT" "$VG_SEED_PORT" vg.bin) >"$TMPDIR/vg_seed.log" 2>&1 &
    VG_SEED_PID=$!
    PIDS+=("$VG_SEED_PID")
    wait_port "$VG_SEED_PORT" "$VG_SEED_PID"
    sleep 0.3

    (cd "$TMPDIR/vg_dl" && valgrind --leak-check=full --show-leak-kinds=all --track-fds=yes --error-exitcode=42 \
        "$PEER" get 127.0.0.1 "$VG_TR_PORT" 0 vg.bin) >"$TMPDIR/vg_dl.log" 2>&1 \
        || fail "Valgrind выявил ошибку в downloader (см. $TMPDIR/vg_dl.log)"

    cmp "$TMPDIR/vg_seed/vg.bin" "$TMPDIR/vg_dl/vg.bin" || fail "Valgrind: файлы не совпали"
    stop_pid "$VG_SEED_PID"
    stop_pid "$VG_TR_PID"
    pass "Valgrind: 0 утечек памяти и дескрипторов (tracker, seeder, downloader)"
fi

echo ""
echo "=== ВСЕ ПРИЁМОЧНЫЕ СЦЕНАРИИ УСПЕШНО ПРОЙДЕНЫ ==="
