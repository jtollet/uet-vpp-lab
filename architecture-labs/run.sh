#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

usage() {
    cat <<'USAGE'
Usage: bash architecture-labs/run.sh {steering|vfio|native} [--inspect]

Run one lab on Ubuntu x86-64 with sudo. The runner builds pinned public
sources, verifies traffic between two local endpoints, and stops the lab.
With --inspect, open either VPP CLI before traffic and before cleanup.
JOBS defaults to 4 and UET_LAB_ROOT defaults to ~/uet-architecture-lab.
Set UET_LAB_INSTALL_DEPS=0 on a host with the build tools already installed.
USAGE
}

die() {
    printf '%s\n' "$*" >&2
    exit 1
}

case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    steering|vfio|native) mode=$1 ;;
    *) usage >&2; exit 2 ;;
esac
inspect=0
if [[ $# == 2 && $2 == --inspect ]]; then
    [[ -t 0 ]] || die "Run --inspect in an interactive terminal."
    inspect=1
elif [[ $# != 1 ]]; then
    usage >&2
    exit 2
fi
script_dir=$(cd "$(dirname "$0")" && pwd -P)
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || die "Use x86-64 Linux."
(( EUID != 0 )) || die "Run as your regular user. The launcher uses sudo when needed."
(( $(nproc) >= 4 )) || die "Make at least four logical CPUs available to the lab."

jobs=${JOBS:-4}
install_deps=${UET_LAB_INSTALL_DEPS:-1}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die "JOBS must be a positive integer."
[[ $install_deps == 0 || $install_deps == 1 ]] || die "UET_LAB_INSTALL_DEPS must be 0 or 1."
root="${UET_LAB_ROOT:-$HOME/uet-architecture-lab}/$mode"
mkdir -p "$root"
root=$(cd "$root" && pwd -P)
[[ $root != *[[:space:]]* ]] || die "Use a lab path without whitespace."
exec 9>"$root/.run.lock"
flock -n 9 || die "This lab is already running."

if [[ $install_deps == 1 ]]; then
    sudo apt-get update
    sudo apt-get install -y ca-certificates curl git build-essential python3
fi

release_assets() {
    local tag=$1 archive=$2
    local base="https://github.com/jtollet/uet-vpp-lab/releases/download/$tag"
    mkdir -p "$root/kit"
    cd "$root/kit"
    curl --retry 3 -fsSLO "$base/$archive"
    curl --retry 3 -fsSLO "$base/SHA256SUMS"
    awk -v file="$archive" '$2 == file || $2 == "*" file' SHA256SUMS | sha256sum -c
}

inspect_vpp_pair() {
    local phase=$1 prefix=$2 runtime=$3 libpath
    libpath=$(dirname "$(find "$prefix/lib" -name libvppinfra.so -print -quit)")
    bash "$script_dir/console.sh" "$mode" "$phase" "$prefix/bin/vppctl" "$libpath" \
        "$runtime/a/cli.sock" "$runtime/b/cli.sock"
}

run_steering() {
    if [[ $install_deps == 1 ]]; then
        sudo apt-get install -y unzip
    fi
    release_assets v1.0.3 uet-vpp-observability-lab.zip
    unzip -oq uet-vpp-observability-lab.zip
    local kit="$root/kit/public-uet-vpp-lab"
    local build="$root/build"
    [[ ! -e "$build/lab-state.json" ]] || die "A steering lab already exists at $build. Use its lab.py down command first."
    UET_LAB_INSTALL_DEPS="$install_deps" JOBS="$jobs" bash "$kit/build.sh" "$build"
    trap 'sudo python3 "$root/kit/public-uet-vpp-lab/lab.py" --root "$root/build" down' EXIT
    sudo python3 "$kit/lab.py" --root "$build" up
    local runtime
    if (( inspect )); then
        runtime=$(sudo python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["runtime"])' \
            "$build/lab-state.json")
        inspect_vpp_pair before "$build/vpp-install" "$runtime"
    fi
    sudo python3 "$kit/lab.py" --root "$build" run --loss 0
    sudo python3 "$kit/lab.py" --root "$build" cli a show uet
    sudo python3 "$kit/lab.py" --root "$build" run --loss 0.01
    if (( inspect )); then
        inspect_vpp_pair after "$build/vpp-install" "$runtime"
    fi
}

run_native() {
    if [[ $install_deps == 1 ]]; then
        sudo apt-get install -y clang cmake ninja-build python3-ply autoconf automake \
            libtool pkg-config libnuma-dev libssl-dev libsubunit-dev iproute2
    fi
    local flags
    flags=$(grep -m1 '^flags' /proc/cpuinfo)
    [[ " $flags " == *" sse4_2 "* && " $flags " == *" pclmulqdq "* ]] ||
        die "The native preview requires SSE4.2 and PCLMULQDQ."
    release_assets native-preview-v0.1.0 uet-vpp-native-preview-0.1.0.tar.gz
    tar -xf uet-vpp-native-preview-0.1.0.tar.gz
    local kit="$root/kit/uet-vpp-native-preview-0.1.0"
    local build="$root/build"
    JOBS="$jobs" bash "$kit/build.sh" "$build"
    local smoke="$kit/smoke.py"
    local workers=(--workers 1)
    if (( $(nproc) >= 6 )); then
        sudo python3 "$smoke" "$build" --workers 1
        workers=(--workers 2 --tx-loan)
    fi
    if (( inspect )); then
        # Apply the console hooks to a copy of the verified archive's lab driver.
        patch --batch --silent -o "$root/kit/smoke-inspect.py" "$smoke" \
            "$script_dir/native-console.patch"
        smoke="$root/kit/smoke-inspect.py"
        workers+=(--inspect "$script_dir/console.sh")
    fi
    sudo python3 "$smoke" "$build" "${workers[@]}"
}

fetch_at() {
    local url=$1 revision=$2 directory=$3
    if [[ ! -d "$directory/.git" ]]; then
        git init -q "$directory"
    fi
    if ! git -C "$directory" cat-file -e "$revision^{commit}" 2>/dev/null; then
        git -C "$directory" fetch --depth 1 "$url" "$revision"
    fi
    git -C "$directory" checkout -q --detach "$revision"
    git -C "$directory" diff --quiet HEAD
}

run_vfio() {
    if [[ $install_deps == 1 ]]; then
        sudo apt-get install -y qemu-system-x86 qemu-utils cloud-image-utils openssh-client \
            iproute2 ethtool cmake ninja-build clang meson pkg-config python3-ply \
            autoconf automake libtool bc bison flex cpio libelf-dev libssl-dev libnuma-dev \
            zlib1g-dev libnl-3-dev libnl-route-3-dev libudev-dev libjson-c-dev libcmocka-dev
    fi
    sudo test -c /dev/kvm || die "The VFIO lab needs /dev/kvm."
    qemu-system-x86_64 -device help | grep vfio-user-pci ||
        die "Use QEMU with the vfio-user-pci device, as provided by Ubuntu 26.04."

    local deps="$root/deps"
    local prefix="$deps/vpp-install"
    local scripts="$root/src/scripts"
    local vpp_rev=795347cb5ee1c13ba4a8e6ce5fa1f0e783682e5a
    mkdir -p "$deps" "$root/images" "$root/runtime" "$root/logs"
    fetch_at https://github.com/jtollet/uet-ref-prov.git \
        ff40d7bdd5696fc0cb533d8d14b31018e48a56a9 "$root/src"
    fetch_at https://github.com/insanum/linux-rdma.git \
        ce72dd2ad1fef115c7b15bdc6fd4734a5c845f7e "$deps/linux"
    fetch_at https://github.com/insanum/rdma-core.git \
        8db37d9b02fac926ddd099ba7c05fac66f0e243a "$deps/rdma-core"
    fetch_at https://github.com/nutanix/libvfio-user.git \
        803924493a7c787b2ba358751f55f07d5dba64b2 "$deps/libvfio-user"
    fetch_at https://github.com/ofiwg/libfabric.git \
        e43589a5113ad3db0a18a6a1a02b6e6f4ee317d6 "$deps/libfabric"
    if [[ ! -d "$deps/vpp/.git" ]]; then
        git init -q "$deps/vpp"
    fi
    if ! git -C "$deps/vpp" describe --long --match 'v*' "$vpp_rev" >/dev/null 2>&1; then
        git -C "$deps/vpp" fetch --depth 300 https://github.com/FDio/vpp.git \
            "$vpp_rev" refs/tags/v27.02-rc0:refs/tags/v27.02-rc0
    fi
    git -C "$deps/vpp" checkout -q --detach "$vpp_rev"
    git -C "$deps/vpp" diff --quiet HEAD

    cmake -S "$deps/vpp/src" -B "$deps/vpp-build" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
        '-DVPP_PLUGINS=af_packet;tap;memif' -DVPP_DRIVERS=none \
        -DVPP_CRYPTO_ENGINES=none -DVPP_BUILD_VPPINFRA_TESTS=OFF -DVPP_USE_LTO=OFF
    cmake --build "$deps/vpp-build" --parallel "$jobs"
    cmake --install "$deps/vpp-build"
    bash "$scripts/build-vfio-guest-kernel.sh" "$deps/linux" "$jobs"
    bash "$scripts/build-vfio-host.sh" "$deps" "$prefix" "$jobs"

    local image=ubuntu-26.04-server-cloudimg-amd64.img
    local base=https://cloud-images.ubuntu.com/releases/26.04/release-20261129
    (
        cd "$root/images"
        if [[ ! -f ubuntu-26.04-amd64.qcow2 ]]; then
            curl --retry 3 -fsSLO "$base/$image"
            curl --retry 3 -fsSLO "$base/SHA256SUMS"
            awk -v file="$image" '$2 == file || $2 == "*" file' SHA256SUMS | sha256sum -c
            mv "$image" ubuntu-26.04-amd64.qcow2
        fi
    )
    python3 "$scripts/prepare-vfio-guests.py" "$root"
    bash "$scripts/package-vfio-guest.sh" "$root"

    if ip netns list | awk '{print $1}' | grep -Ex 'uetvf-[ab]'; then
        die "Free the uetvf-a and uetvf-b namespaces before starting the VFIO lab."
    fi
    [[ -z $(ss -H -ltn '( sport = :22271 or sport = :22272 )') ]] ||
        die "Free loopback ports 22271 and 22272 before starting the VFIO lab."

    trap 'sudo "$root/src/scripts/vfio-vpp-lab.sh" stop "$root" "$root/deps/vpp-install"' EXIT
    sudo "$scripts/boot-vfio-guest.sh" "$root" a
    sudo "$scripts/boot-vfio-guest.sh" "$root" b
    local port
    for port in 22271 22272; do
        timeout 5m bash -c 'until ssh -n "$@" 2>/dev/null; do sleep 2; done' _ \
            -i "$root/runtime/guest_key" -o BatchMode=yes -o ConnectTimeout=3 \
            -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile="$root/runtime/known_hosts" \
            -p "$port" uet@127.0.0.1 true
    done
    timeout 8m bash "$scripts/provision-vfio-guests.sh" "$root" </dev/null
    sudo "$scripts/vfio-vpp-lab.sh" stop "$root" "$prefix"
    sudo env UET_LAB_LINK=memif UET_LAB_TRACE=0 \
        "$scripts/vfio-vpp-lab.sh" start "$root" "$prefix"
    if (( inspect )); then
        inspect_vpp_pair before "$prefix" "$root/runtime"
    fi
    bash "$scripts/validate-vfio-guests.sh" "$root" </dev/null
    local vpp_lib
    vpp_lib=$(dirname "$(find "$prefix/lib" -name libvppinfra.so -print -quit)")
    sudo env "LD_LIBRARY_PATH=$vpp_lib" "$prefix/bin/vppctl" \
        -s "$root/runtime/a/cli.sock" show uet
    if (( inspect )); then
        inspect_vpp_pair after "$prefix" "$root/runtime"
    fi
}

case "$mode" in
    steering) run_steering ;;
    vfio) run_vfio ;;
    native) run_native ;;
esac
