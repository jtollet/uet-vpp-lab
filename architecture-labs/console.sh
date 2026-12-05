#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

mode=$1
phase=$2
vppctl=$3
libpath=$4
socket_a=$5
socket_b=$6

sudo_cmd=()
if (( EUID != 0 )); then
    sudo_cmd=(sudo)
fi

if [[ $phase == before ]]; then
    printf '\nBoth VPP peers are ready. Open a CLI before sending traffic.\n'
    next="run the traffic tests"
else
    printf '\nTraffic tests finished. Both VPP peers are still running.\n'
    next="stop this lab"
fi

case "$mode/$phase" in
    steering/before)
        printf 'Try show memif and show uet. The steering test arms packet tracing automatically.\n'
        ;;
    steering/after)
        printf 'Try show uet, show errors, and show trace max 16. Peer A injects the configured loss.\n'
        ;;
    vfio/before)
        printf 'Try show memif and trace add memif-input 16 to capture the next ingress packets.\n'
        ;;
    vfio/after)
        printf 'Try show uet, show interface memif70/0, and show trace max 16 if tracing was armed.\n'
        ;;
    native/before)
        printf 'Try show memif, show threads and trace add memif-input 16 on the peer you want to observe.\n'
        ;;
    native/after)
        printf 'Try test uet native contexts stats and test uet native fabric worker 1 stats.\n'
        ;;
esac

while true; do
    read -r -p "Open VPP [a] or [b], or press Enter to $next: " peer || exit 1
    case "$peer" in
        a) socket=$socket_a ;;
        b) socket=$socket_b ;;
        '') exit 0 ;;
        *) continue ;;
    esac
    printf 'VPP %s CLI. Type quit to return to the lab.\n' "$peer"
    if ! "${sudo_cmd[@]}" env "LD_LIBRARY_PATH=$libpath" "$vppctl" -s "$socket"; then
        printf 'VPP %s console exited with an error.\n' "$peer" >&2
    fi
done
