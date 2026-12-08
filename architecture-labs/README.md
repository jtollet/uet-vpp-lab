# Three ways to run UET with VPP

These labs use paired endpoints on one Ubuntu x86-64 host. The launchers build public sources, verify application data over a memif link between the VPP peers and stop the endpoints after each run. See the [architecture slides](https://jtollet.github.io/uet-vpp-lab/slides/uet-vpp-integration/).

The [hands-on article](../docs/three-ways-to-run-uet-with-vpp.md) explains the packet journey and CLI checks for all three architectures. An [HTML version](../docs/three-ways-to-run-uet-with-vpp.html) and [PDF](../docs/three-ways-to-run-uet-with-vpp.pdf) are also available.

## Run a lab

Install Git and clone the repository on an Ubuntu host where you have sudo.

```sh
sudo apt-get update
sudo apt-get install -y git
git clone https://github.com/jtollet/uet-vpp-lab.git
cd uet-vpp-lab
```

| Lab | Command | Checks |
| --- | --- | --- |
| A · SSVM packet steering | `bash architecture-labs/run.sh steering` | Payload checks with zero and 1% configured loss. The runner prints VPP counters and saves the traces. |
| B · QEMU vfio-user with VPP | `bash architecture-labs/run.sh vfio` | Two guests exchange SEND/RECV and RMA traffic at 64 and 4096 bytes over memif. |
| C · Native termination | `bash architecture-labs/run.sh native` | Tagged libfabric SEND/RECV and payload checks over memif on one worker. With six available CPUs, it also runs two workers with application TX loans. |

Run one lab at a time. Each needs at least four available logical CPUs. For VFIO use Ubuntu 26.04, QEMU with `vfio-user-pci`, and `/dev/kvm`. Allow 16 GiB of RAM for the two guests and host. The launcher uses loopback ports 22271 and 22272 and namespaces `uetvf-a` and `uetvf-b`. The native preview needs SSE4.2 and PCLMULQDQ.

The script uses sudo to install build dependencies and start the labs. Set `UET_LAB_INSTALL_DEPS=0` if they are already installed. `JOBS` controls build parallelism. Builds go under `~/uet-architecture-lab` by default. Set `UET_LAB_ROOT` to use a different path without whitespace. The tests print their report locations and preserve local logs. Review those logs before sharing them because they can contain local paths.

## Open the VPP CLI

Append `--inspect` to a run command in the table, for example:

```sh
bash architecture-labs/run.sh steering --inspect
```

The runner pauses before traffic and before cleanup. At each pause, enter `a` or `b` to open that peer’s VPP CLI. Type `quit` in VPP to return to the runner. Press Enter at the first pause to send traffic. At the second pause, Enter stops the lab. Use Space to advance the pager or run `set terminal pager off` in the CLI to display the full output.

| Lab | Before traffic | After traffic |
| --- | --- | --- |
| Steering | `show memif` to check the virtual link. The runner arms its own trace for each test. | `show uet`, `show errors`, `show trace max 16` on VPP A. |
| VFIO | `trace add memif-input 16` on VPP B. | `show trace max 16` on B and `show uet` on either peer. |
| Native | `show threads` and `trace add memif-input 16` on VPP B. | `show trace max 16`, `test uet native contexts stats`, and `test uet native fabric worker 1 stats`. |

With six or more available CPUs, the native CLI pauses are in the two-worker run. You can also inspect the second worker with `test uet native fabric worker 2 stats`.

## Sources

- Steering uses the [observability kit v1.0.3](https://github.com/jtollet/uet-vpp-lab/releases/tag/v1.0.3).
- VFIO pins [PR #169 at `8180ed5`](https://github.com/jtollet/uet-ref-prov/tree/8180ed58547ec74aeb1cf7b8afdbad906d1f0ded), including the stacked changes #170 and #181. The [PR description](https://github.com/ultraethernet/uet-ref-prov/pull/169) records validation on this head.
- Native termination uses the [public preview v0.1.0](https://github.com/jtollet/uet-vpp-lab/releases/tag/native-preview-v0.1.0), which contains the UET transport patch, VPP plugin and libfabric provider. The lab launcher builds the VPP memif plugin and uses it to connect the peers. This is a fixed, tested snapshot based on UET commit `6b39300`; it does not build the current heads of [#177](https://github.com/ultraethernet/uet-ref-prov/pull/177) or [#182](https://github.com/ultraethernet/uet-ref-prov/pull/182).

As of 8 December 2026, #169, #177 and #182 are ready for review but have not been merged into the UEC reference implementation. The release and commit pins above keep each exercise reproducible while those reviews continue.

The VFIO runner was repeated on 8 December with #169 at `8180ed5`, two newly provisioned KVM guests and VPP memif forwarding. All four 100-iteration SEND/RECV and RMA cases passed at 64 and 4096 bytes. VPP A reported 6,292 delivered and 6,292 released RX buffers, zero RX ring-full errors and zero outstanding buffers. The runner stopped the VMs and removed its namespaces. Dependencies and the Ubuntu cloud image were reused from a previously downloaded cache; this run does not claim a fresh minimal-host install.

## Inspect a result

- **A**. In the printed report directory, read `report.json`, `a-show-errors.txt`, `a-show-uet.txt` and `a-show-trace.txt`. Compare `Network loss simulation drop packet` with the application result.
- **B**. Look for exit code zero on both guests in each case under `vfio/logs/acceptance-*`. The runner prints VPP packet and buffer-release counters.
- **C**. Read `summary.json` and the peer CLI logs. The two-worker run checks 192 messages in each direction and shows completions on both workers.
