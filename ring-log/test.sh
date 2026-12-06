#!/bin/sh
# End-to-end test for /dev/eventlog. Run as root from the build directory:
#   make && sudo ./test.sh
set -eu
cd "$(dirname "$0")"
CTL=./eventctl
pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; exit 1; }
cleanup() { rmmod eventlog 2>/dev/null || true; }
trap cleanup EXIT

[ "$(id -u)" -eq 0 ] || fail "run as root"
rmmod eventlog 2>/dev/null || true
insmod eventlog.ko ring_size=16
[ -c /dev/eventlog ] || fail "/dev/eventlog missing"
pass "module loaded, device node present"

# 1. startup event + write/read round trip
$CTL push hello world
out=$($CTL read)
echo "$out"
echo "$out" | grep -q "info eventlog started capacity=16" || fail "startup event"
echo "$out" | grep -q "user hello world"                  || fail "user event"
pass "write/read round trip"

# 2. empty non-blocking read
[ -z "$($CTL read)" ] || fail "buffer should be empty"
pass "non-blocking read on empty buffer"

# 3. drop-new mode: overfill 16-slot ring with 20 events -> 4 dropped
$CTL reset
i=0; while [ $i -lt 20 ]; do printf 'ev%d\n' $i > /dev/eventlog; i=$((i+1)); done
$CTL stats
$CTL stats | grep -qE '^dropped +4$'  || fail "expected 4 drops"
$CTL stats | grep -qE '^buffered +16 ' || fail "expected full buffer"
$CTL read | tail -1 | grep -q 'user ev15$' || fail "newest kept should be ev15"
pass "drop-new mode counts drops"

# 4. overwrite mode: oldest are evicted
$CTL mode overwrite
$CTL read >/dev/null; $CTL reset
i=0; while [ $i -lt 20 ]; do printf 'ow%d\n' $i > /dev/eventlog; i=$((i+1)); done
$CTL stats | grep -qE '^overwritten +[1-9]' || fail "expected overwrites"
$CTL read | tail -1 | grep -q 'user ow19$' || fail "newest should be ow19"
$CTL mode drop
pass "overwrite mode evicts oldest"

# 5. clear ioctl
printf 'a\nb\nc\n' > /dev/eventlog
$CTL clear
out=$($CTL read)
[ "$(echo "$out" | wc -l)" -eq 1 ] && echo "$out" | grep -q "buffer cleared discarded=" \
	|| fail "clear: $out"
pass "clear ioctl"

# 6. simulated telemetry producer
$CTL sim 20
sleep 0.3
$CTL sim 0
out=$($CTL read)
n=$(echo "$out" | grep -c telemetry || true)
[ "$n" -ge 5 ] || fail "expected telemetry events, got $n"
echo "$out" | grep telemetry | head -3
pass "simulated producer ($n events)"

# 7. blocking read wakes on new event
( sleep 0.3; $CTL push wakeup ) &
out=$(timeout 3 head -n1 /dev/eventlog || true)
wait
echo "$out" | grep -q "user wakeup" || fail "blocking read: '$out'"
pass "blocking read woken by producer"

# 8. module-notifier hook
if modprobe -q dummy 2>/dev/null; then
	modprobe -r dummy
	$CTL read | grep -q "module=dummy state=loading" || fail "module hook"
	pass "module load/unload hook"
else
	echo "SKIP: module hook (no 'dummy' module)"
fi

echo "All tests passed."
