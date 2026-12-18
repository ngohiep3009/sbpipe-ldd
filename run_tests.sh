#!/usr/bin/env bash
set -u
cd "$(dirname "$0")"

KO="${1:-./sbpipe.ko}"
export STRESS_SECS="${STRESS_SECS:-60}"
ONLY="${ONLY:-}"
BAD_RE='\bBUG\b|\bOops\b|\bWARNING\b|Call Trace|KASAN|lockdep|possible .*deadlock|inconsistent lock|sleeping function|general protection|NULL pointer|soft lockup|hung task|RCU stall'

if [ "$(id -u)" -ne 0 ]; then echo "Cần quyền root: sudo $0"; exit 2; fi
[ -f "$KO" ] || { echo "Không thấy $KO (chạy 'make' trước)"; exit 2; }
[ -x ./sbpipe_test ] || { echo "Chưa có ./sbpipe_test (chạy 'make test' trước)"; exit 2; }

mkdir -p logs
TS=$(date +%Y%m%d_%H%M%S)
LOG="logs/run_$TS.log"
DMLOG="logs/dmesg_$TS.log"
exec > >(tee -a "$LOG") 2>&1

PASS=0; FAIL=0; SUMMARY=()

want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }

record() {
    if [ "$2" = PASS ]; then PASS=$((PASS+1)); else FAIL=$((FAIL+1)); fi
    SUMMARY+=("$(printf '%-10s %-5s %s' "$1" "$2" "${3:-}")")
    echo ">>> $1: $2 ${3:-}"
    echo
}

reload() {
    rmmod sbpipe 2>/dev/null
    insmod "$KO" "$@" || return 1
    udevadm settle 2>/dev/null
    for _ in $(seq 50); do [ -e /dev/sbpipe1 ] && break; sleep 0.1; done
    chmod 666 /dev/sbpipe0 /dev/sbpipe1 2>/dev/null
    return 0
}

dmesg_after() { dmesg | awk -v m="$1" 'f{print} index($0,m){f=1}'; }

run_c() {
    local id="$1" tmo="$2"; shift 2
    local label="$id"; [ $# -gt 0 ] && label="$id@$*"
    want "$id" || return 0
    echo "=== $label ==="
    if ! reload "$@"; then record "$label" FAIL "insmod thất bại"; return; fi
    local mark="SBTEST_${id}_$$_$RANDOM"
    echo "$mark" > /dev/kmsg
    timeout -s KILL "$tmo" ./sbpipe_test "$id"
    local rc=$?
    local bad; bad=$(dmesg_after "$mark" | grep -E "$BAD_RE" | grep -v "$mark")
    if [ $rc -ne 0 ]; then
        record "$label" FAIL "exit=$rc (1=assert, 137/142=treo/timeout)"
    elif [ -n "$bad" ]; then
        echo "$bad"; record "$label" FAIL "dmesg có oops/BUG/WARNING"
    else
        record "$label" PASS
    fi
}

echo "##### sbpipe test run $TS"
echo "kernel : $(uname -r)"
echo "cpus   : $(nproc)"
echo "module : $KO  ($(modinfo -F vermagic "$KO" 2>/dev/null))"
echo "stress : ${STRESS_SECS}s"
[ "$(nproc)" -ge 2 ] || echo "!!! CẢNH BÁO: chỉ 1 CPU, race condition khó xuất hiện"
echo

echo "SBTEST_RUN_START_$TS" > /dev/kmsg

for id in TC01 TC02 TC03 TC04 TC05 TC06 TC07 TC08; do run_c "$id" 60; done
run_c TC09 $(( ${TC09_SECS:-10} + 90 ))
for id in TC10 TC11 TC12 TC13 TC14 TC15 TC16 TC17 TC18; do run_c "$id" 60; done
run_c TC19 120
run_c TC21 60
run_c TC21 60 capacity=1000
run_c TC21 60 capacity=64
run_c TC19 120 capacity=1000
run_c TC20 $(( STRESS_SECS + 150 ))

tm01() {
    want TM01 || return 0
    echo "=== TM01 ==="
    reload || { record TM01 FAIL "insmod"; return; }
    exec 3<>/dev/sbpipe0
    local out rc refcnt
    out=$(rmmod sbpipe 2>&1); rc=$?
    refcnt=$(cat /sys/module/sbpipe/refcnt 2>/dev/null)
    echo "rmmod rc=$rc, msg='$out', refcnt=$refcnt"
    local still; still=$(lsmod | grep -c '^sbpipe ')
    exec 3>&-
    if [ $rc -ne 0 ] && echo "$out" | grep -qi "in use" && [ "${refcnt:-0}" -gt 0 ] && [ "$still" -eq 1 ]; then
        record TM01 PASS
    else
        record TM01 FAIL "rmmod không bị từ chối khi còn file mở"
    fi
}

gone() {
    ! grep -q ' sbpipe$' /proc/devices && ! ls /dev/sbpipe* >/dev/null 2>&1 \
        && [ ! -e /sys/class/sbpipe ] && ! lsmod | grep -q '^sbpipe ' \
        && [ ! -e /sys/module/sbpipe ]
}

tm02() {
    want TM02 || return 0
    echo "=== TM02 ==="
    local mark="SBTEST_TM02_$$_$RANDOM"
    echo "$mark" > /dev/kmsg
    reload || { record TM02 FAIL "insmod"; return; }
    echo "hello" > /dev/sbpipe0; echo "x" > /dev/sbpipe1
    exec 3<>/dev/sbpipe0; exec 3>&-
    if ! rmmod sbpipe; then record TM02 FAIL "rmmod thất bại sau khi đóng hết file"; return; fi
    gone || { record TM02 FAIL "còn sót /proc/devices, /dev, /sys/class hoặc lsmod"; return; }
    for i in $(seq 30); do
        insmod "$KO" || { record TM02 FAIL "insmod lần $i"; return; }
        udevadm settle 2>/dev/null
        rmmod sbpipe || { record TM02 FAIL "rmmod lần $i"; return; }
        gone || { record TM02 FAIL "còn sót sau vòng $i"; return; }
    done
    local bad; bad=$(dmesg_after "$mark" | grep -E "$BAD_RE" | grep -v "$mark")
    if [ -n "$bad" ]; then echo "$bad"; record TM02 FAIL "dmesg có cảnh báo"; else record TM02 PASS; fi
}

tm03() {
    want TM03 || return 0
    echo "=== TM03 ==="
    rmmod sbpipe 2>/dev/null
    local v ok=1
    for v in 0 63 2000000; do
        if insmod "$KO" capacity=$v 2>/dev/null; then
            echo "capacity=$v lẽ ra phải bị từ chối"; rmmod sbpipe; ok=0
        elif ! gone; then
            echo "capacity=$v thất bại nhưng còn sót tài nguyên"; ok=0
        else
            echo "capacity=$v bị từ chối đúng, không còn gì sót"
        fi
    done
    [ $ok -eq 1 ] && record TM03 PASS || record TM03 FAIL "xử lý tham số sai"
}

tm01; tm02; tm03

rmmod sbpipe 2>/dev/null
dmesg | awk -v m="SBTEST_RUN_START_$TS" 'f{print} index($0,m){f=1}' > "$DMLOG"
BAD=$(grep -E "$BAD_RE" "$DMLOG" | grep -v SBTEST_)
if [ -n "$BAD" ]; then echo "$BAD"; PASS=$PASS; FAIL=$((FAIL+1)); SUMMARY+=("$(printf '%-10s %-5s %s' TM04 FAIL 'dmesg toàn bộ có oops/BUG/WARNING')")
else PASS=$((PASS+1)); SUMMARY+=("$(printf '%-10s %-5s %s' TM04 PASS 'dmesg toàn bộ sạch')"); fi

echo
echo "TỔNG KẾT ($KO, kernel $(uname -r), $(nproc) CPU)"
printf '%s\n' "${SUMMARY[@]}"
echo "PASS=$PASS FAIL=$FAIL"
echo "log: $LOG   dmesg: $DMLOG"
[ $FAIL -eq 0 ]
