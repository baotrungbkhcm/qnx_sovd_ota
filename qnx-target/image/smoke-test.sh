#!/bin/sh
# Week-1 smoke test on the QNX target (run as root after start-ecus.sh):
#   1. JSON data path and text commands through /dev/ecu/<app>
#   2. VCU safety interlock (no Park while moving)
#   3. Zero-disconnect hot swap of bms to the inactive slot and back, with state handover

ROOT=${1:-${SOVD_ROOT:-/data/sovd}}
BIN=$ROOT/bin
ETC=$ROOT/etc/ecu
PATH=$BIN:$PATH
FAILED=0

step() { echo; echo "=== $*"; }
fail() { echo "FAIL: $*"; FAILED=1; }
json_value() {  # json_value <signal> : read value from JSON on stdin
    sed -n "s/.*\"$1\":{\"value\":\([-0-9.e+]*\).*/\1/p"
}
meta_field() {  # meta_field <app> <field>
    ecuctl meta "$1" | tr ' ' '\n' | sed -n "s/^$2=//p"
}

step "1. read all apps"
for app in vcu adas bms hvac; do
    cat /dev/ecu/$app || fail "read /dev/ecu/$app"
done

step "1b. text command: drive at 50 km/h"
echo "target_speed_kph=50; gear=D" > /dev/ecu/vcu || fail "write /dev/ecu/vcu"
sleep 6
speed=$(cat /dev/ecu/vcu | json_value speed_kph)
echo "speed_kph=$speed"
awk -v s="$speed" 'BEGIN { exit !(s > 45) }' || fail "vehicle did not accelerate"

step "2. interlock: Park while moving must be rejected"
if ecuctl set vcu gear=P 2>/dev/null; then
    fail "gear=P accepted while moving"
else
    echo "rejected as expected"
fi
echo "gear=N" > /dev/ecu/vcu
sleep 5
ecuctl set vcu gear=P || fail "gear=P rejected while stopped"
ecuctl data vcu

step "3. zero-disconnect hot swap of bms to the other slot and back (proxy level, ota-core state untouched)"
cur=$(meta_field bms slot)
if [ "$cur" = "A" ]; then other=B; else other=A; fi
ecuctl watch bms 20 300 > /tmp/bms-watch.log &
watch_pid=$!
sleep 1

ecuctl control bms $cur freeze || fail "freeze $cur"
energy_a=$(ecuctl data bms | json_value energy_used_wh)
ecu-worker --config="$ETC/bms.conf" --slot=$other --role=trial &
trial_pid=$!
sleep 1
ecuctl switch bms $other || fail "switch to $other"
sleep 1
energy_b=$(ecuctl data bms | json_value energy_used_wh)
echo "energy before freeze=$energy_a after switch=$energy_b"
awk -v a="$energy_a" -v b="$energy_b" 'BEGIN { exit !(b >= a && a > 0) }' || fail "state not handed over"
[ "$(meta_field bms slot)" = "$other" ] || fail "proxy not on slot $other"
ecuctl selftest bms || fail "selftest $other"
ecuctl status bms

ecuctl switch bms $cur || fail "switch back to $cur"
ecuctl control bms $cur resume || fail "resume $cur"
kill $trial_pid

wait $watch_pid
cat /tmp/bms-watch.log
grep -q "errors=0 " /tmp/bms-watch.log || fail "client saw errors during swap"
grep -q "slot_changes=2" /tmp/bms-watch.log || fail "client did not observe both swaps"

step "4. OTA through the SOVD gateway: see README (dashboard or curl)"

echo
if [ $FAILED -eq 0 ]; then echo "SMOKE TEST PASSED"; else echo "SMOKE TEST FAILED"; fi
exit $FAILED
