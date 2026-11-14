#!/usr/bin/env bash
# Create the signing key (once) and the signed demo update packages.
#
# Usage: scripts/make-demo-packages.sh <ota-pack> <out-dir> [<qnx-stage-dir>]
#
#   <ota-pack>       host tool, e.g. build-host/ota-pack
#   <out-dir>        receives <id>.vpkg files (copy them to <root>/packages on the target)
#   <qnx-stage-dir>  staged QNX build (contains bin/ecu-worker-*): real worker binaries.
#                    Without it the payloads are marker files for sovd-gateway-sim.
#
# The key pair lives in keys/ (git-ignored): keys/ota.key (secret), keys/ota.pub.
set -euo pipefail

PACK=${1:?usage: $0 <ota-pack> <out-dir> [<qnx-stage-dir>]}
OUT=${2:?usage: $0 <ota-pack> <out-dir> [<qnx-stage-dir>]}
STAGE=${3:-}
REPO=$(cd "$(dirname "$0")/.." && pwd)
KEYS=$REPO/keys
mkdir -p "$KEYS" "$OUT"
[[ -f $KEYS/ota.key ]] || "$PACK" keygen "$KEYS/ota.key" "$KEYS/ota.pub"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# worker <name> <sim-version> <sim-inject>: path of the payload to use
worker() {
    if [[ -n $STAGE ]]; then
        echo "$STAGE/bin/$1"
    else
        printf 'ECU_SIM_VERSION=%s\nECU_SIM_INJECT=%s\nECU_SIM_INJECT_AFTER_MS=3000\n' "$2" "$3" > "$TMP/$1"
        echo "$TMP/$1"
    fi
}

build() {   # build <id> <app> <version> <security-version> <worker-file> [health-window]
    "$PACK" build --key="$KEYS/ota.key" --id="$1" --app="$2" --version="$3" \
        --security-version="$4" --health-window="${6:-10}" --file="$5:ecu-worker" -o "$OUT/$1.vpkg"
}

GOOD=$(worker ecu-worker-v2 1.1.0 none)
build hvac-1.1.0          hvac 1.1.0 2 "$GOOD"
build bms-1.1.0           bms  1.1.0 2 "$GOOD"
build vcu-1.1.0           vcu  1.1.0 2 "$GOOD"
build adas-1.1.0-segv     adas 1.1.0 2 "$(worker ecu-worker-segv 1.1.0 segv)"
build adas-1.1.0-hang     adas 1.1.0 2 "$(worker ecu-worker-hang 1.1.0 hang)"
build adas-1.1.0-latency  adas 1.1.0 2 "$(worker ecu-worker-latency 1.1.0 latency)"
build adas-1.1.0-leak     adas 1.1.0 2 "$(worker ecu-worker-leak 1.1.0 leak)"
build adas-1.1.0-malicious adas 1.1.0 2 "$(worker ecu-worker-malicious 1.1.0 malicious)"
# Security demo: below the factory security baseline (always rejected), and a tampered copy.
build hvac-1.0.9-old      hvac 1.0.9 0 "$GOOD"
cp "$OUT/hvac-1.1.0.vpkg" "$OUT/hvac-1.1.0-tampered.vpkg"
python3 - "$OUT/hvac-1.1.0-tampered.vpkg" <<'PY'
import sys, tarfile
p = sys.argv[1]
with tarfile.open(p) as t:
    m = t.getmember("payload/ecu-worker")
d = bytearray(open(p, "rb").read())
d[m.offset_data + m.size // 2] ^= 0x01      # flip one byte inside the signed payload
open(p, "wb").write(bytes(d))
PY
echo "public key: $KEYS/ota.pub"
ls -l "$OUT"
