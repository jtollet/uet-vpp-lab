# Native UET termination in VPP

This preview runs the UEC reference transport inside VPP. A tagged libfabric
application uses the accompanying `uet` provider to submit operations through a
shared-memory channel and read their completions. Each VPP worker owns its PDS
execution contexts. VPP loads one transport library per process.

The quickstart launches two VPP instances on a single Linux host. It connects
them over an isolated veth pair using VPP AF_PACKET and verifies tagged SEND and
RECV payloads and completions in both directions. A NIC with RDMA support is
optional for this smoke test.

```text
libfabric apps                     libfabric apps
      | SSVM per worker                  | SSVM per worker
      v                                  v
VPP workers + libuet  <--- veth --->  VPP workers + libuet
```

## Quickstart

Use x86-64 Linux with SSE4.2 and PCLMULQDQ, six available logical CPUs, and sudo
access for network namespaces. The one-worker mode requires four available CPUs.
Build as a regular user in a directory whose path contains no spaces.

On Ubuntu, install the build and test tools. The VPP development dependencies
are those used by the [VPP v26.10 build](https://github.com/FDio/vpp/tree/v26.10).

```sh
sudo apt-get update
sudo apt-get install -y git build-essential clang cmake ninja-build python3 python3-ply \
  autoconf automake libtool pkg-config libnuma-dev libssl-dev libsubunit-dev iproute2
JOBS=4 bash build.sh "$PWD/../uet-native-build"
sudo python3 smoke.py "$PWD/../uet-native-build"
```

If a matching VPP 26.10 SDK and a built libfabric 1.20.1 source tree are already
available, set `VPP_PREFIX` and `FABRIC_SOURCE` respectively when running
`build.sh`. The script records these paths for `smoke.py`. The SDK must include
`vpp`, `vppctl`, `vppapigen`, the development libraries and `af_packet_plugin.so`.

The test prints a JSON result and a local log directory. A successful default
run verifies **192 tagged messages in each direction** using two workers in each
VPP. A smaller smoke run is available with `--workers 1`. Pass `--tx-loan` to
exercise the provider's application TX loan API against a separate VPP buffer
pool. The CLI transcripts
show `test uet native contexts stats` and the completion counters for each
`test uet native fabric worker N stats` channel.

## Source versions and status

| Component | Source |
|---|---|
| VPP SDK | [VPP 26.10](https://github.com/FDio/vpp/tree/4acb320269bc4f3533e35c80afedac38853b2f60) |
| libfabric | [libfabric 1.20.1](https://github.com/ofiwg/libfabric/tree/e43589a5113ad3db0a18a6a1a02b6e6f4ee317d6) |
| UET transport | [RFC #177 commit](https://github.com/jtollet/uet-ref-prov/tree/6b39300d00811d29345a7e6e968012e441a53b89) plus [`libuet-preview.patch`](libuet-preview.patch) |
| VPP plugin and provider | [`plugin/`](plugin/) and [`provider/`](provider/) in this release |

This is a development preview. The transport patch supplies the experimental
context, buffer and completion APIs used by the plugin. The CLI currently uses
`test uet native` commands. The packaged smoke test covers tagged SEND/RECV on an
isolated IPv4 link. The virtual test validates behavior; use a separate hardware
campaign for throughput comparisons. See [the validation report](validation.json).

Share build or test feedback on the [lab issue tracker](https://github.com/jtollet/uet-vpp-lab/issues).
Include the preview version, CPU architecture, Linux distribution and a reviewed
copy of `summary.json`. The local CLI logs can contain machine-specific paths.

The plugin and test client retain their Apache-2.0 identifiers. The provider
retains its MIT identifiers and copyright notices. The reference project's MIT
license accompanies its patch. [Apache-2.0 text](APACHE-2.0) · [Reference MIT text](REFERENCE-LICENSE)
