#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
mkdir -p "${1:-./uet-native-build}"
root=$(cd "${1:-./uet-native-build}" && pwd)
jobs=${JOBS:-4}
vpp_commit=4acb320269bc4f3533e35c80afedac38853b2f60
fabric_commit=e43589a5113ad3db0a18a6a1a02b6e6f4ee317d6
ref_commit=6b39300d00811d29345a7e6e968012e441a53b89

checkout() {
    local url=$1 directory=$2 revision=$3
    if [[ ! -d "$directory/.git" ]]; then
        git init -q "$directory"
        git -C "$directory" fetch --depth 1 "$url" "$revision"
        git -C "$directory" checkout -q --detach FETCH_HEAD
    fi
    [[ $(git -C "$directory" rev-parse HEAD) == "$revision" ]]
}

if [[ -z ${VPP_PREFIX:-} ]]; then
    if [[ ! -d "$root/vpp/.git" ]]; then
        git clone --depth 1 --branch v26.10 https://github.com/FDio/vpp.git "$root/vpp"
    fi
    [[ $(git -C "$root/vpp" rev-parse HEAD) == "$vpp_commit" ]]
    git -C "$root/vpp" describe --tags --exact-match HEAD | grep -qx v26.10
    VPP_PREFIX=$root/vpp-install
    cmake -S "$root/vpp/src" -B "$root/vpp-build" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$VPP_PREFIX" \
        -DVPP_PLUGINS=af_packet -DVPP_DRIVERS=none -DVPP_CRYPTO_ENGINES=none \
        -DVPP_BUILD_VPPINFRA_TESTS=OFF -DVPP_USE_LTO=OFF
    cmake --build "$root/vpp-build" --parallel "$jobs"
    cmake --install "$root/vpp-build"
fi
VPP_PREFIX=$(cd "$VPP_PREFIX" && pwd)

if [[ -z ${FABRIC_SOURCE:-} ]]; then
    FABRIC_SOURCE=$root/libfabric
    checkout https://github.com/ofiwg/libfabric.git "$FABRIC_SOURCE" "$fabric_commit"
    if [[ ! -f "$FABRIC_SOURCE/Makefile" ]]; then
        (cd "$FABRIC_SOURCE" && ./autogen.sh && ./configure --enable-only --enable-sockets --disable-static)
    fi
    make -C "$FABRIC_SOURCE" -j"$jobs"
fi
FABRIC_SOURCE=$(cd "$FABRIC_SOURCE" && pwd)
fabric_lib=$FABRIC_SOURCE/src/.libs
test -f "$fabric_lib/libfabric.so.1"
ref=$root/uet-ref-prov
checkout https://github.com/jtollet/uet-ref-prov.git "$ref" "$ref_commit"
if git -C "$ref" apply --check "$src/libuet-preview.patch" 2>/dev/null; then
    git -C "$ref" apply "$src/libuet-preview.patch"
else
    git -C "$ref" apply --reverse --check "$src/libuet-preview.patch"
fi
flags='-O3 -g -Wall -Wno-unused-variable -Wno-implicit-function-declaration -Wno-int-conversion -Wno-address-of-packed-member'
# The preview includes the x86 CRC32C path used by the reference build.
make -C "$ref" -j"$jobs" LIBFABRIC="$FABRIC_SOURCE" CFLAGS="$flags -msse4.2 -mpclmul" libuet_fabric.so

sdk_config=$(find "$VPP_PREFIX/lib" -name VPPConfig.cmake -print -quit)
test -n "$sdk_config"
cmake -S "$src/plugin" -B "$root/plugin-build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$VPP_PREFIX" -DVPP_DIR="$(dirname "$sdk_config")" -DUET_REF_ROOT="$ref"
cmake --build "$root/plugin-build" --parallel "$jobs"

mkdir -p "$root/provider"
cc -O2 -D_GNU_SOURCE -DENABLE_VERBS=0 -shared -fPIC \
    -I"$ref" -I"$ref/util" -I"$ref/nic_shim" -I"$ref/imp_shim" -I"$ref/crypto" \
    -I"$FABRIC_SOURCE" -I"$FABRIC_SOURCE/include" \
    "$src"/provider/*.c -o "$root/provider/libuet-fi.so" -L"$fabric_lib" -lfabric -ldl -pthread
cc -O2 -D_GNU_SOURCE -I"$src/plugin" -I"$ref" -I"$FABRIC_SOURCE/include" \
    "$src/app/native_fabric_client.c" -o "$root/fabric-client" -L"$fabric_lib" -lfabric
printf '%s\n' "$VPP_PREFIX" > "$root/vpp-prefix"
printf '%s\n' "$fabric_lib" > "$root/fabric-lib"
printf 'Native UET preview built in %s\n' "$root"
