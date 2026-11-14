#!/bin/sh
# Start the vehicle computer services:
#   0. ham           QNX High Availability Manager, if the image has it (optional)
#   1. ota-core      recovers interrupted updates and starts every worker from its committed slot
#   2. service-proxy one per app, attached to /dev/ecu/<app>, pointing at the committed slot
#   3. sovd-gateway  SOVD REST API + dashboard
#
# Usage (on the QNX target): start-ecus.sh [install-root]   (default /data/sovd)
# Environment: SOVD_PORT (default 8080), SOVD_TOKEN_FILE (bearer token for PUT/DELETE, optional),
#              SOVD_SECPOL (1: start with security policy types, 0: without; default: auto-detect)

ROOT=${1:-${SOVD_ROOT:-/data/sovd}}
BIN=$ROOT/bin
APPS="vcu adas bms hvac"

mkdir -p "$ROOT/packages" "$ROOT/ota"

# With a security policy every long-lived process needs its type (etc/security/sovd.policy);
# ota-core gives the workers theirs when it spawns them.
if [ -z "$SOVD_SECPOL" ]; then
    if [ -e /proc/boot/secpol.bin ] || [ -d /dev/secpolgenerate ]; then SOVD_SECPOL=1; else SOVD_SECPOL=0; fi
fi
typed() {   # typed <type> <command...>
    t=$1; shift
    if [ "$SOVD_SECPOL" = 1 ]; then on -T "$t" "$@"; else "$@"; fi
}
[ "$SOVD_SECPOL" = 1 ] && echo "security policy: starting services with their types"
# HAM must run before the workers attach themselves (ham_attach_self()).
if [ ! -e /proc/ham ] && command -v ham >/dev/null 2>&1; then
    ham
    n=0
    while [ ! -e /proc/ham ] && [ $n -lt 20 ]; do
        sleep 0.1
        n=$((n + 1))
    done
fi
[ -e /proc/ham ] && echo "HAM running" || echo "HAM not available: supervision by ota-core only"
if [ -e /dev/name/local/ota-core ]; then
    echo "ota-core already running"
else
    typed ota_core_t "$BIN/ota-core" --root="$ROOT" &
fi

# Wait until every committed worker is up (ota-core starts them).
for app in $APPS; do
    slot=$(cat "$ROOT/ota/$app/active" 2>/dev/null || echo A)
    n=0
    while [ ! -e /dev/name/local/ecu/$app/$slot ] && [ $n -lt 50 ]; do
        sleep 0.1
        n=$((n + 1))
    done
    if [ -e /dev/ecu/$app ]; then
        echo "$app: proxy already running"
    else
        # The proxy must point at the committed slot (B after a committed update); the app
        # config gives it the uid its workers must run as.
        typed "ecu_proxy_${app}_t" "$BIN/service-proxy" --config="$ROOT/etc/ecu/$app.conf" --app="$app" --slot="$slot" &
    fi
done

sleep 1
ls /dev/ecu

PORT=${SOVD_PORT:-8080}
TOKEN_ARG=""
[ -n "$SOVD_TOKEN_FILE" ] && TOKEN_ARG="--token-file=$SOVD_TOKEN_FILE"
# Exits with "cannot listen" if a gateway already owns the port.
typed sovd_gateway_t "$BIN/sovd-gateway" --port="$PORT" --www="$ROOT/share/dashboard" $TOKEN_ARG &
sleep 1
echo "SOVD API:  http://<target-ip>:$PORT/sovd/v1/apps"
echo "Dashboard: http://<target-ip>:$PORT/"
echo "Updates:   copy <id>.vpkg into $ROOT/packages, then PUT /sovd/v1/updates/<id>/automated"
