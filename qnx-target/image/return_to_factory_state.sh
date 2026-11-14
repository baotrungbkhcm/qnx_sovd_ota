#!/bin/sh
# Return the vehicle computer to factory state and start it again:
#   1. stop sovd-gateway, service-proxy, ota-core and every ecu-worker
#   2. delete the update state (<root>/ota: slots, commit pointers, anti-rollback
#      counters, audit.log) and the offered packages (<root>/packages/*)
#   3. start-ecus.sh: every app runs version 1.0.0 from slot A
# demo-packages/ is kept; offer a package again with cp <root>/demo-packages/<id>.vpkg <root>/packages/
#
# Usage (on the QNX target, as root): return_to_factory_state.sh [install-root]   (default /data/sovd)
# The environment of start-ecus.sh applies (SOVD_PORT, SOVD_TOKEN_FILE, SOVD_SECPOL).

ROOT=${1:-${SOVD_ROOT:-/data/sovd}}
BIN=$ROOT/bin

if [ ! -x "$BIN/start-ecus.sh" ]; then
    echo "no installation in $ROOT ($BIN/start-ecus.sh not found)" >&2
    exit 1
fi

# slay -f: no confirmation prompt when several processes share a name.
for p in sovd-gateway service-proxy ota-core ecu-worker; do
    slay -f -Q "$p" >/dev/null 2>&1
done

# ota-core must be gone before its state is deleted, and the proxies before new ones attach.
n=0
while { [ -e /dev/name/local/ota-core ] || [ -n "$(ls /dev/ecu 2>/dev/null)" ]; } && [ $n -lt 50 ]; do
    sleep 0.1
    n=$((n + 1))
done
if [ -e /dev/name/local/ota-core ] || [ -n "$(ls /dev/ecu 2>/dev/null)" ]; then
    echo "services did not stop; check with: pidin -f a_n" >&2
    exit 1
fi

rm -rf "$ROOT/ota" "$ROOT/packages"/*
# Handover state (battery SoC, energy, ...) would otherwise survive the restart.
rm -f /dev/shmem/ecu_*_A /dev/shmem/ecu_*_B /dev/shmem/ecu_*_state   # *_state: layout before per-slot objects
echo "factory state: update state, handover state and offered packages removed"

exec "$BIN/start-ecus.sh" "$ROOT"
