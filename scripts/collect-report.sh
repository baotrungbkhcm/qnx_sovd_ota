#!/usr/bin/env bash
# Build, deploy and test everything, and write a report for later analysis.
#
# Usage (development host, repository root, QNX SDP environment sourced):
#   scripts/collect-report.sh <target-ip> [x86_64|aarch64le]
#
# Environment:
#   SKIP_TARGET=1   only environment, host build/tests and the QNX build
#   SOVD_PORT       gateway port on the target (default 8080)
#
# Output: diag/<timestamp>/ — 00-summary.md plus one log per step. Every step is
# run even if an earlier one failed (target steps are skipped only when the
# target cannot be reached). Commit and push diag/ to share the results.
# The target is reset to factory state (/data/sovd/ota and packages/ are removed).
set -u

TARGET_IP=${1:-}
ARCH=${2:-x86_64}
PORT=${SOVD_PORT:-8080}
REPO=$(cd "$(dirname "$0")/.." && pwd)
STAMP=$(date +%Y%m%d-%H%M%S)
OUT=$REPO/diag/$STAMP
DEST=/data/sovd
SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new)
SUMMARY=$OUT/00-summary.md
N=0
FAILS=0

mkdir -p "$OUT"
cd "$REPO" || exit 1

tsh() { ssh "${SSH_OPTS[@]}" "root@$TARGET_IP" "$@"; }

# step <name> <command...>: run, log to NN-name.log, record the result
step() {
    local name=$1 log rc t0 t1
    shift
    N=$((N + 1))
    log=$(printf '%02d-%s.log' "$N" "$name")
    t0=$(date +%s)
    {
        echo "\$ $*"
        echo "# started $(date -Is)"
        "$@"
    } >"$OUT/$log" 2>&1
    rc=$?
    t1=$(date +%s)
    if [ $rc -eq 0 ]; then
        printf '| %02d | %s | PASS | %ss | [%s](%s) |\n' "$N" "$name" $((t1 - t0)) "$log" "$log" >>"$OUT/.steps"
    else
        FAILS=$((FAILS + 1))
        printf '| %02d | %s | **FAIL** (rc=%d) | %ss | [%s](%s) |\n' "$N" "$name" $rc $((t1 - t0)) "$log" "$log" >>"$OUT/.steps"
    fi
    printf '%-24s %s\n' "$name" "$([ $rc -eq 0 ] && echo PASS || echo "FAIL (rc=$rc)")"
    return $rc
}

skip() {
    N=$((N + 1))
    printf '| %02d | %s | skipped | | %s |\n' "$N" "$1" "$2" >>"$OUT/.steps"
    printf '%-24s skipped (%s)\n' "$1" "$2"
}

# ---------------------------------------------------------------- steps ----

env_info() {
    echo "== git"; git log -1 --format='%H %ad %s' 2>&1; git status --short 2>&1 | head -50
    echo "== host"; uname -a; (lsb_release -d 2>/dev/null || head -3 /etc/os-release 2>/dev/null)
    echo "== tools"; cmake --version | head -1; cc --version 2>&1 | head -1; python3 --version
    echo "== QNX"; echo "QNX_HOST=${QNX_HOST:-<unset>}"; echo "QNX_TARGET=${QNX_TARGET:-<unset>}"
    if [ -n "${QNX_HOST:-}" ]; then
        qcc -V 2>&1 | head -20
        echo "-- libraries and HAM in the SDP"
        find "$QNX_TARGET" "$QNX_HOST" \( -name 'libham*' -o -name 'ham' -o -name 'ham.h' -o -name 'libsecpol*' \
             -o -name 'libslog2*' -o -name 'libsocket*' \) 2>/dev/null | grep -E "/$ARCH/|/usr/include/|/x86_64/|/aarch64le/" | sort
        echo "-- installed packages mentioning ham"
        ls "$QNX_HOST/../../../.packages" 2>/dev/null | grep -i ham || true
    fi
    echo "== target"; echo "TARGET_IP=${TARGET_IP:-<none>} ARCH=$ARCH PORT=$PORT"
}

host_build() {
    cmake -S . -B build-host -DCMAKE_BUILD_TYPE=Debug && cmake --build build-host -j
}

host_tests() {
    ctest --test-dir build-host --output-on-failure
}

qnx_configure() {
    [ -n "${QNX_HOST:-}" ] || { echo "QNX_HOST not set: source qnxsdp-env.sh first"; return 1; }
    rm -rf "build-qnx-$ARCH"
    cmake -S . -B "build-qnx-$ARCH" -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-toolchain.cmake \
          -DQNX_ARCH="$ARCH" -DCMAKE_BUILD_TYPE=RelWithDebInfo
}

qnx_build() {
    # -k: keep going so that every compile error is reported, not only the first one
    cmake --build "build-qnx-$ARCH" -j -- -k
}

deploy() {
    scripts/deploy.sh "$TARGET_IP" "$ARCH"
}

target_reachable() {
    tsh 'uname -a; echo ok'
}

target_start() {
    # Factory reset, then start everything. Output of the services goes to a file on the
    # target so that ssh does not wait for the background processes.
    tsh "for p in sovd-gateway service-proxy ota-core ecu-worker; do slay -f \$p >/dev/null 2>&1; done
         sleep 1
         rm -rf $DEST/ota $DEST/packages/*
         rm -f /dev/shmem/ecu_*_A /dev/shmem/ecu_*_B /dev/shmem/ecu_*_state
         $DEST/bin/start-ecus.sh </dev/null >/tmp/start-ecus.log 2>&1 &
         sleep 10
         cat /tmp/start-ecus.log
         echo '== /dev/ecu'; ls /dev/ecu
         [ \$(ls /dev/ecu | wc -l) -eq 4 ]"
}

target_smoke() {
    tsh "$DEST/bin/smoke-test.sh"
}

offer_packages() {
    tsh "cp $DEST/demo-packages/*.vpkg $DEST/packages/ && ls -l $DEST/packages" && sleep 2
}

scenarios() {
    python3 scripts/diag_scenarios.py "http://$TARGET_IP:$PORT/sovd/v1" --out="$OUT/scenarios-trace.json"
}

json_get() {   # json_get <path> <python expression on js>
    python3 - "http://$TARGET_IP:$PORT/sovd/v1$1" "$2" <<'PY'
import json, sys, urllib.request
js = json.load(urllib.request.urlopen(sys.argv[1], timeout=10))
print(eval(sys.argv[2], {"js": js}))
PY
}

self_healing() {
    local pid pid2 codes
    pid=$(json_get /apps/hvac/data/pid 'int(js["data"])') || return 1
    echo "hvac pid $pid: SIGSEGV"
    tsh "kill -SEGV $pid"
    sleep 3
    codes=$(json_get /apps/hvac/faults '" ".join(sorted(f["code"] for f in js["items"]))')
    pid2=$(json_get /apps/hvac/data/pid 'int(js["data"])')
    echo "faults: $codes, new pid $pid2"
    [[ $codes == *OTA-0026* && $pid2 != "$pid" ]] || { echo "FAIL: no restart after crash"; return 1; }
    echo "hvac pid $pid2: SIGSTOP (hang)"
    tsh "kill -STOP $pid2"
    sleep 4
    codes=$(json_get /apps/hvac/faults '" ".join(sorted(f["code"] for f in js["items"]))')
    echo "faults: $codes, pid now $(json_get /apps/hvac/data/pid 'int(js["data"])')"
    [[ $codes == *OTA-0027* ]] || { echo "FAIL: no restart after hang"; return 1; }
}

target_state() {
    tsh "echo '== uname'; uname -a
         echo '== processes'; pidin -p ecu-worker; pidin -p service-proxy; pidin -p ota-core; pidin -p sovd-gateway
         echo '== arguments'; pidin arg | grep -E 'ecu-worker|service-proxy|ota-core|sovd-gateway|ham'
         echo '== security types (pidin -f a_n)'; pidin -f a_n 2>&1 | grep -E 'ecu-worker|service-proxy|ota-core|sovd-gateway|ham'
         echo '== users'; pidin -f anu 2>&1 | grep -E 'ecu-worker|service-proxy|ota-core|sovd-gateway'
         echo '== /dev/ecu'; ls -l /dev/ecu
         echo '== /dev/name/local'; ls -lR /dev/name/local
         echo '== HAM'; ls -l /proc/ham 2>&1
         echo '== security policy'; ls -l /proc/boot/secpol.bin /dev/secpolgenerate 2>&1
         echo '== ota state'; for f in $DEST/ota/*/state.json $DEST/ota/*/active; do echo \"-- \$f\"; cat \$f; echo; done
         echo '== slots'; ls -lR $DEST/ota
         echo '== shared memory'; ls -l /dev/shmem | grep -E 'ecu_|slogger2' ; ls -l /dev/shmem/slogger2 2>&1 | head -40
         echo '== cpus'; pidin info 2>&1 | head -20"
}

target_logs() {
    tsh "slog2info 2>&1 | tail -n 3000"
}

target_audit() {
    tsh "cat $DEST/ota/audit.log"
}

sovd_state() {
    python3 - "http://$TARGET_IP:$PORT/sovd/v1" >"$OUT/sovd-state.json" <<'PY'
import json, sys, urllib.request
base = sys.argv[1]
def get(p):
    try:
        return json.load(urllib.request.urlopen(base + p, timeout=10))
    except Exception as e:
        return {"error": str(e)}
out = {"components": get("/components/hpc/data"), "updates": {}, "apps": {}}
for a in ("vcu", "adas", "bms", "hvac"):
    out["apps"][a] = {"snapshot": get(f"/apps/{a}/x-qnx-snapshot"), "faults": get(f"/apps/{a}/faults")}
for u in get("/updates").get("items", []):
    out["updates"][u] = get(f"/updates/{u}/status")
out["audit"] = get("/x-qnx-audit")
print(json.dumps(out, indent=1))
PY
    echo "written sovd-state.json"
}

# ------------------------------------------------------------------ main ----

echo "Report directory: diag/$STAMP"
: >"$OUT/.steps"
step env env_info
if step host-build host_build; then
    step host-tests host_tests
else
    skip host-tests "host build failed"
fi
QNX_OK=0
if step qnx-configure qnx_configure; then
    step qnx-build qnx_build && QNX_OK=1
else
    skip qnx-build "configure failed"
fi

TARGET_OK=0
if [ -n "${SKIP_TARGET:-}" ] || [ -z "$TARGET_IP" ]; then
    skip target "no target IP or SKIP_TARGET set"
elif step target-reachable target_reachable; then
    TARGET_OK=1
fi
if [ $TARGET_OK -eq 1 ] && [ $QNX_OK -eq 1 ]; then
    if step deploy deploy && step target-start target_start; then
        step smoke-test target_smoke
        step offer-packages offer_packages
        step scenarios scenarios
        step self-healing self_healing
    else
        skip scenarios "deploy or start failed"
    fi
fi
if [ $TARGET_OK -eq 1 ]; then
    step target-state target_state
    step sovd-state sovd_state
    step slog2 target_logs
    step audit target_audit
fi

# ---------------------------------------------------------------- summary ---
{
    echo "# Diagnostic report $STAMP"
    echo
    echo "- Commit: \`$(git log -1 --format='%h %s' 2>/dev/null)\`"
    echo "- Host: \`$(uname -srm)\`, QNX_HOST: \`${QNX_HOST:-unset}\`"
    echo "- Target: \`${TARGET_IP:-none}\` ($ARCH), failed steps: **$FAILS**"
    echo
    echo "| # | Step | Result | Time | Log |"
    echo "|---|---|---|---|---|"
    cat "$OUT/.steps"
    echo
    for f in "$OUT"/*-qnx-configure.log; do
        [ -f "$f" ] || continue
        echo "## QNX configuration"
        echo '```'
        grep -E 'HAM supervision|secpol spawn|Check for working C compiler|CMAKE_C_COMPILER|Error' "$f" | head -20 \
            || tail -n 15 "$f"
        echo '```'
    done
    for f in "$OUT"/*-qnx-build.log; do
        [ -f "$f" ] || continue
        echo "## QNX build: $(grep -c 'error:' "$f") error(s), $(grep -c 'warning:' "$f") warning(s)"
        echo '```'
        grep -E 'error:|warning:|undefined reference|cannot find -l' "$f" | sort -u | head -80
        echo '```'
    done
    for f in "$OUT"/*-smoke-test.log "$OUT"/*-scenarios.log "$OUT"/*-self-healing.log; do
        [ -f "$f" ] || continue
        echo "## $(basename "$f" .log)"
        echo '```'
        grep -E 'FAIL|PASS|checks passed|===' "$f" | head -80
        echo '```'
    done
    for f in "$OUT"/*-slog2.log; do
        [ -f "$f" ] || continue
        echo "## slog2: warnings and errors (last 60)"
        echo '```'
        grep -iE 'warn|err|crit|fatal|security:|OTA-|SEC-' "$f" | tail -n 60
        echo '```'
    done
} >"$SUMMARY"
rm -f "$OUT/.steps"

echo
echo "Summary: diag/$STAMP/00-summary.md ($FAILS failed step(s))"
echo "Share it:  git add diag/$STAMP && git commit -m \"diag: $STAMP\" && git push"
[ $FAILS -eq 0 ]
