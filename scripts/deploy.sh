#!/usr/bin/env bash
# Build for QNX, create signed demo packages and copy everything to a running target
# (QEMU image from mkqnximage or Raspberry Pi 4).
# Usage: scripts/deploy.sh <target-ip> [x86_64|aarch64le]
set -euo pipefail

TARGET_IP=${1:?usage: $0 <target-ip> [x86_64|aarch64le]}
ARCH=${2:-x86_64}
REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=$REPO/build-qnx-$ARCH
STAGE=$BUILD/stage
HOST_BUILD=$REPO/build-host
DEST=/data/sovd

if [[ -z "${QNX_HOST:-}" ]]; then
    echo "QNX_HOST not set: source qnxsdp-env.sh first" >&2
    exit 1
fi

# Target binaries
cmake -S "$REPO" -B "$BUILD" -DCMAKE_TOOLCHAIN_FILE="$REPO/cmake/qnx-toolchain.cmake" \
      -DQNX_ARCH="$ARCH" -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "$BUILD" -j
rm -rf "$STAGE"
cmake --install "$BUILD" --prefix "$STAGE"

# Host signing tool, key and signed packages built from the real worker binaries
(unset QNX_HOST QNX_TARGET; cmake -S "$REPO" -B "$HOST_BUILD" >/dev/null && cmake --build "$HOST_BUILD" --target ota-pack -j)
"$REPO/scripts/make-demo-packages.sh" "$HOST_BUILD/ota-pack" "$STAGE/demo-packages" "$STAGE"
mkdir -p "$STAGE/etc/ota" "$STAGE/packages"
cp "$REPO/keys/ota.pub" "$STAGE/etc/ota/pubkey.hex"

# Stop the running services first: their binaries are about to be replaced.
# slay -f: no confirmation prompt when several processes share a name (ecu-worker, service-proxy).
ssh "root@$TARGET_IP" "for p in sovd-gateway service-proxy ota-core ecu-worker; do
                           slay -f -Q \$p >/dev/null 2>&1
                       done
                       sleep 1
                       mkdir -p $DEST"
scp -r "$STAGE"/. "root@$TARGET_IP:$DEST/"
cat <<MSG
Deployed to $TARGET_IP:$DEST.
On the target:   $DEST/bin/start-ecus.sh
Offer a package: cp $DEST/demo-packages/hvac-1.1.0.vpkg $DEST/packages/
Dashboard:       http://$TARGET_IP:8080/
MSG
