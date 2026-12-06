#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# End-to-end test for /dev/throttled. Loads the module (needs sudo), checks
# that writes and reads are capped at the configured rate, that O_NONBLOCK
# gets EAGAIN, and that reconfiguration takes effect. Unloads on exit.
set -euo pipefail
cd "$(dirname "$0")"

DEV=/dev/throttled
SYS=/sys/class/misc/throttled
if [[ $EUID -eq 0 ]]; then SUDO=""; else SUDO=${SUDO-sudo}; fi
pass=0 fail=0

ok()   { echo "PASS: $*"; pass=$((pass + 1)); }
bad()  { echo "FAIL: $*"; fail=$((fail + 1)); }

# within PCT percent of expected?
near() { awk -v a="$1" -v e="$2" -v p="$3" 'BEGIN { d = a - e; if (d < 0) d = -d; exit !(d <= e * p / 100) }'; }

# elapsed seconds for a command
timeit() { local t0 t1; t0=$(date +%s.%N); "$@" >/dev/null 2>&1; t1=$(date +%s.%N); awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%.3f", b - a }'; }

cleanup() { $SUDO rmmod throttled 2>/dev/null || true; }
trap cleanup EXIT

[[ -f throttled.ko && -x thrbench && -x throttlectl ]] || make
lsmod | grep -q '^throttled ' && $SUDO rmmod throttled

# --- 1. default config: 10 KiB/s, burst 4 KiB ---------------------------------
$SUDO insmod throttled.ko rate=10240 burst=4096 tick_ms=10
for _ in 1 2 3 4 5; do [[ -c $DEV ]] && break; sleep 0.2; done
[[ -c $DEV ]] && ok "device node created" || { bad "no $DEV"; exit 1; }
./throttlectl get

# 4 KiB burst + 40 KiB at 10 KiB/s => 44 KiB should take ~4.0 s
t=$(timeit dd if=/dev/zero of=$DEV bs=1K count=44)
near "$t" 4.0 10 && ok "write 44 KiB took ${t}s (expect ~4.0)" || bad "write 44 KiB took ${t}s (expect ~4.0)"

# Same for reads; iflag=fullblock because reads return what the bucket holds.
t=$(timeit dd if=$DEV of=/dev/null bs=1K count=44 iflag=fullblock)
near "$t" 4.0 10 && ok "read 44 KiB took ${t}s (expect ~4.0)" || bad "read 44 KiB took ${t}s (expect ~4.0)"

# read returns zeros
if [[ $(head -c 512 $DEV | tr -d '\0' | wc -c) -eq 0 ]]; then ok "read returns zero bytes"; else bad "read returned non-zero data"; fi

# --- 2. steady-state throughput via thrbench ----------------------------------
out=$(./thrbench -w -b 4K -t 3 -q)
echo "$out"
kib=$(awk '/^TOTAL/ { print $2 }' <<<"$out")
# 3 s at 10 KiB/s plus at most one 4 KiB burst ~= 10-11.4 KiB/s
near "$kib" 10.6 12 && ok "thrbench write ${kib} KiB/s (expect ~10)" || bad "thrbench write ${kib} KiB/s (expect ~10)"

# --- 3. non-blocking: drained bucket gives EAGAIN, poll waits for tokens -----
out=$(./thrbench -w -n -b 64K -t 2 -q)
echo "$out"
eag=$(awk '/^TOTAL/ { for (i = 1; i <= NF; i++) if ($i == "eagain") print $(i-1) }' <<<"$out")
kib=$(awk '/^TOTAL/ { print $2 }' <<<"$out")
near "$kib" 11 25 && ok "O_NONBLOCK+poll write ${kib} KiB/s" || bad "O_NONBLOCK+poll write ${kib} KiB/s"
echo "  (poll-driven loop saw $eag EAGAINs)"

if python3 - <<'EOF'
import os, errno
fd = os.open("/dev/throttled", os.O_WRONLY | os.O_NONBLOCK)
got_eagain = False
for _ in range(100):
    try:
        os.write(fd, b"x" * 65536)
    except BlockingIOError:
        got_eagain = True
        break
os.close(fd)
raise SystemExit(0 if got_eagain else 1)
EOF
then ok "O_NONBLOCK write on empty bucket -> EAGAIN"; else bad "no EAGAIN on empty bucket"; fi

# --- 4. signal interrupts a blocked writer with partial progress -------------
$SUDO ./throttlectl set rate=1K burst=1K tick=10 >/dev/null
$SUDO ./throttlectl refill
rc=0; timeout -s INT 1 dd if=/dev/zero of=$DEV bs=1M count=1 2>/dev/null || rc=$?
[[ $rc -ne 0 ]] && ok "blocked 1 MiB write at 1 KiB/s interrupted by SIGINT" || bad "1 MiB write was not throttled"

# --- 5. reconfigure via sysfs + ioctl -----------------------------------------
echo 102400 | $SUDO tee $SYS/burst >/dev/null
echo 102400 | $SUDO tee $SYS/rate >/dev/null
[[ $(cat $SYS/rate) == 102400 ]] && ok "sysfs rate=100K" || bad "sysfs rate not applied"
$SUDO ./throttlectl refill
t=$(timeit dd if=/dev/zero of=$DEV bs=10K count=30)   # 100K burst + 200K at 100K/s
near "$t" 2.0 12 && ok "300 KiB at 100 KiB/s took ${t}s (expect ~2.0)" || bad "300 KiB at 100 KiB/s took ${t}s (expect ~2.0)"

if $SUDO ./throttlectl set rate=1M burst=10 tick=10 2>/dev/null; then
	bad "accepted burst smaller than one tick"
else
	ok "rejects burst < rate*tick"
fi
if $SUDO setpriv --reuid=65534 --regid=65534 --clear-groups ./throttlectl set rate=1K 2>/dev/null; then bad "unprivileged SET_CONFIG allowed"; else ok "unprivileged SET_CONFIG refused"; fi

$SUDO ./throttlectl set fill=0xAB >/dev/null
[[ $(head -c 64 $DEV | od -An -v -tx1 | tr -s ' \n' ' ' | xargs -n1 | sort -u) == ab ]] && ok "fill byte 0xab" || bad "fill byte not applied"

# unlimited
$SUDO ./throttlectl set rate=0 fill=0 >/dev/null
t=$(timeit dd if=/dev/zero of=$DEV bs=1M count=256)
awk -v t="$t" 'BEGIN { exit !(t < 1.0) }' && ok "rate=0 unlimited (256 MiB in ${t}s)" || bad "rate=0 still throttled (${t}s)"

./throttlectl stats
cat $SYS/stats

echo
echo "$pass passed, $fail failed"
[[ $fail -eq 0 ]]
