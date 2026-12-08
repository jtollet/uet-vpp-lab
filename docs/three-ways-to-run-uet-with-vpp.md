# Three ways to run Ultra Ethernet Transport with VPP

*Start with two endpoints on one Linux host. Forward UET packets with VPP, expose a UET device to a virtual machine, or run the transport itself on VPP workers.*

By Jérôme Tollet

Updated 8 December 2026

In the first lab, we used FD.io VPP to follow Ultra Ethernet Transport (UET) packets, introduce network faults, and check how the transport recovered. Here we change where the transport runs. We start with the same packet-steering arrangement, put a virtual PCI device in front of it, then move the transport into VPP. Each exercise uses two local endpoints and a software link between them. [Using VPP to Explore and Troubleshoot Ultra Ethernet](https://medium.com/ai-infrastructure/using-vpp-to-explore-and-troubleshoot-ultra-ethernet-054e25344fed)

## Where does the transport run?

The component that terminates UET keeps the state needed to send, acknowledge and retry packets, and reports completed operations. VPP forwards packets in the first two designs. In the third, its workers also run the transport. That changes what crosses shared memory and what you can inspect from the VPP CLI. [Architecture slides from the Ultra Ethernet Transport & Software call](https://jtollet.github.io/uet-vpp-lab/slides/uet-vpp-integration/)

| Lab | Application interface | Where UET terminates | What crosses the VPP boundary |
| --- | --- | --- | --- |
| A · Packet steering | Reference `uet_*` API | Host application process | Packet descriptors and mapped VPP packet buffers |
| B · Virtual device | Verbs inside a QEMU guest | Host `uet_dev_vpp` process | Packet descriptors and mapped VPP packet buffers |
| C · Native termination | libfabric on the host | VPP workers | Application submissions, completions and shared buffers |

All three labs connect the VPP peers with `memif`, a virtual Ethernet link. On each peer, SSVM is a separate local interface. A and B use it to exchange packets with the process that runs UET. C uses it to exchange application operations and completions with the libfabric provider.

Each lab uses a fixed, tested source revision. The sections below identify those revisions and distinguish merged components from changes still in review. Results from the native preview describe its pinned snapshot, not the current PR heads.

## Prepare one Linux host

Use an Ubuntu x86-64 host or VM with sudo, internet access and four available logical CPUs. Each lab uses two local endpoints and stops them after the test. The repository runner installs build dependencies, checks downloaded archives and builds pinned public sources. Clone it once, then run the command for the architecture you want to try. [Lab scripts and prerequisites](https://github.com/jtollet/uet-vpp-lab/tree/main/architecture-labs)

```bash
sudo apt-get update && sudo apt-get install -y git
git clone https://github.com/jtollet/uet-vpp-lab.git
cd uet-vpp-lab
```

The runner pauses before the interactive traffic test and again before it stops the lab. At either pause, type `a` or `b` to open that peer’s VPP CLI. Type `quit` at the VPP prompt to return to the lab. Press Enter at the first pause to send traffic and at the second to clean up.

## A. Let VPP steer the packets

```text
[process: demo + reference UET]     [process: demo + reference UET]
                | SSVM packet buffers       | SSVM packet buffers
        [process: VPP A] ---- memif ---- [process: VPP B]
```

Start here to see UET packets in VPP with the fewest moving parts. The demo calls the reference UET API. Each demo process progresses its own transport. The VPP plugin passes packets between the application-facing SSVM channels and the network, where you can trace them and introduce loss. The steering plugin and NIC shim are merged in the public UEC reference repository. The kit also supplies trace instrumentation and a peer setup change for the demo. [Steering plugin PR #155](https://github.com/ultraethernet/uet-ref-prov/pull/155) · [NIC shim PR #157](https://github.com/ultraethernet/uet-ref-prov/pull/157)

Run the steering lab from the repository. It uses kit v1.0.3, which pins VPP 26.10 and the public UEC reference implementation at `5b4e049`. Each run checks 1,000 exchanges of 4 KiB messages in each of the demo’s two buffer modes. The first run uses the baseline link, and the second configures 1% packet loss. [Steering kit and lab evidence](https://github.com/jtollet/uet-vpp-lab/releases/tag/v1.0.3)

```bash
bash architecture-labs/run.sh steering --inspect
```

Before the test, run `show memif` in either VPP to verify the virtual link. The runner arms its own traces for both cases. After the test, open VPP A and run `show uet`, `show errors` and `show trace max 16` to inspect the loss run.

In the baseline, the report showed `"outcome": "completed"` and both applications exited successfully. The packet counts exceed the message count because the transport segments messages and sends protocol traffic. The runner captured these counters from `show uet` on VPP A.

```text
tx-packets 10003
rx-delivered 10003
rx-releases 10003
rx-outstanding 0
```

In the loss run, `a-show-errors.txt` recorded 99 drops under `Network loss simulation drop packet`. The applications logged retransmissions and the payload checks passed. In the report directory printed by the runner, compare `report.json` with the `UET RX` and `UET TX` records in `a-show-trace.txt`. Those records show how VPP handled the packets.

## B. Give each VM a virtual UET device

```text
  [VM A: Verbs app + uet_ref]          [VM B: Verbs app + uet_ref]
              | QEMU virtual PCIe                 | QEMU virtual PCIe
              | vfio-user socket                 | vfio-user socket
     [process: uet_dev_vpp A]            [process: uet_dev_vpp B]
              | SSVM packet buffers             | SSVM packet buffers
         [process: VPP A] ------- memif ------- [process: VPP B]
```

Use this design to test a guest application and the virtual device interface. QEMU presents a PCI function to the guest. The guest's `uet_ref` kernel module and Verbs provider drive it. The host device model serves QEMU over a Unix socket using vfio-user, maps guest memory, and runs the reference transport in a progress thread. A VPP NIC shim exchanges packets with VPP over SSVM. The virtual device model and VPP have separate buffer pools, so this path includes packet copies.

Peer pings check the separate Linux control path. Verbs transfers also exercise the virtual device, UET and VPP. The [VPP-backed Verbs library (#162)](https://github.com/ultraethernet/uet-ref-prov/pull/162) is merged upstream. The [VFIO packet backend (#169)](https://github.com/ultraethernet/uet-ref-prov/pull/169) is ready for review and has not been merged. The lab pins it at `8180ed5`; that tested source also contains the still-open [provider ring-consumer fix (#170)](https://github.com/ultraethernet/uet-ref-prov/pull/170) and [UUD test receive-rearm fix (#181)](https://github.com/ultraethernet/uet-ref-prov/pull/181).

Use Ubuntu 26.04 with `/dev/kvm` and QEMU exposing `vfio-user-pci`. If the host is a VM, enable nested KVM. Allow 16 GiB of RAM for the host and two 4 GiB guests. The runner builds a kernel for the guests, provisions two copy-on-write disks, then restarts the guests with their UET devices. The [PR #169 validation record](https://github.com/ultraethernet/uet-ref-prov/pull/169) describes current-head tests and their limits.

```bash
bash architecture-labs/run.sh vfio --inspect
```

On VPP B, run `trace add memif-input 16` at the first pause, then return to the runner and send the traffic. At the second pause, use `show trace max 16` on B to follow packets from memif into the UET steering plugin. Use `show uet` to compare delivered and released RX buffers.

The runner checks Linux control traffic, then verifies the data for SEND/RECV and remote memory reads and writes. It runs 100 iterations per case. With both guests freshly provisioned, the memif link returned these results.

```text
send-recv-64   server=0 client=0
send-recv-4096 server=0 client=0
rma-64         server=0 client=0
rma-4096       server=0 client=0
```

On the current pinned commit, VPP A delivered and released 6,292 RX packets, with zero RX ring-full errors and zero outstanding buffers. This run used KVM and freshly provisioned guests. In the earlier software-only QEMU check, both guests detected their UET devices and passed peer pings, then Verbs queue-pair creation failed. The full exercise uses KVM.

## C. Terminate UET on VPP workers

```text
 [processes: libfabric A clients]      [processes: libfabric B clients]
              | SSVM per worker                     | SSVM per worker
 [process: VPP A workers + libuet]      [process: VPP B workers + libuet]
              +---------------- memif ---------------+
```

The goal is to use the UEC reference implementation as VPP’s UET transport engine. The proposed changes to libuet focus on buffer loans for zero copy, worker-owned contexts that can run without shared locks in the packet path, and targeted performance optimizations. Keeping the protocol logic in the reference implementation makes it easier to bring frequent UET changes into VPP as they land upstream. The [circular PDS bitmap (#179)](https://github.com/ultraethernet/uet-ref-prov/pull/179) and [combined endpoint/CQ progress API (#180)](https://github.com/ultraethernet/uet-ref-prov/pull/180) have already merged.

### One endpoint across multiple workers

Each VPP process loads libuet once and opens one UET endpoint. The lab assigns that endpoint’s transport contexts round-robin to the VPP workers at setup. With two workers, flows 1 and 2 go to workers 1 and 2 respectively, and flow 3 goes back to worker 1. Each worker polls its own SSVM submission ring, advances its UET contexts and posts completions to the same channel’s completion ring. The lab runs one libfabric client per worker. The rings publish descriptors using atomic indices, and one worker updates each context’s transport state during packet processing. The proposed [owner-local execution contexts (#177)](https://github.com/ultraethernet/uet-ref-prov/pull/177) and [per-instance PDC manager (#178)](https://github.com/ultraethernet/uet-ref-prov/pull/178) are open for review. The scoped path in #177 currently covers ordered eager SEND/RECV over IPv4.

On receive, the preview uses the peer’s IPv4 address and the sender’s PDC ID to select a context for a new Packet Delivery Context (PDC). For an established PDC, the destination PDC ID identifies the local context. When `memif` delivers a packet to a different worker, VPP hands off the buffer index to the owner. That owner processes the packet and maintains the delivery state for the life of the PDC.

### Where zero copy applies

- **Transmit.** The two-worker test uses the preview provider’s `uet-vpp-tx-loan-v1` extension. The client fills a vector of buffers from a VPP pool mapped into its address space and submits it with `fi_tsendv`. On the loan path, libuet writes headers into reserved space ahead of each payload and sends from the same VPP buffer. The application gets a slot back after consuming its send completion. The provider can supply replacement storage if the previous buffer is still in use. The [host-buffer TX proposal (#182)](https://github.com/ultraethernet/uet-ref-prov/pull/182) is open for review; the preview's payload-aware TX loan goes beyond that PR.
- **Receive.** VPP lends libuet the incoming VPP packet buffer with a release callback. This avoids cloning the whole frame when it enters the transport. The number of outstanding loans is bounded. When VPP cannot lend a buffer, libuet copies the frame on ingress. For application delivery, the transport copies the payload into the posted receive buffer in shared memory. The application can read that buffer after the receive completion. The [borrowed RX buffer proposal (#175)](https://github.com/ultraethernet/uet-ref-prov/pull/175) is open for review; the preview also has a context-specific RX loan API.

The runner downloads the [native preview v0.1.0](https://github.com/jtollet/uet-vpp-lab/releases/tag/native-preview-v0.1.0), which pins VPP 26.10, libfabric 1.20.1 and UEC revision `6b39300`. It packages a companion transport patch, the VPP plugin and a libfabric provider. The preview-only APIs identified above must be aligned with the UEC PRs before the [VPP plugin change #48566](https://gerrit.fd.io/r/c/vpp/+/48566) can leave WIP. The [native libfabric provider](https://github.com/jtollet/uet-vpp-lab/pull/2) is also a public draft. The runner configures the preview to use the same `memif` link as A and B. The test needs SSE4.2 and PCLMULQDQ exposed to Linux.

```bash
bash architecture-labs/run.sh native --inspect
```

At the first pause, open VPP B and run `show threads` and `trace add memif-input 16`. After traffic, use `show trace max 16` to follow ingress packets. Run `test uet native contexts stats` for flow ownership, handoffs and `TX-app-loan`. Use `test uet native fabric worker 1 stats` for that worker’s submission and completion totals. Repeat with worker 2 in the two-worker test.

The runner verifies 96 tagged messages of 4 KiB in each direction with one worker per VPP. With six available logical CPUs, it also runs the two-worker case with TX loans and verifies 192 messages per direction. In that case, the CLI pauses are in the two-worker run. Check `summary.json` and the saved CLI transcripts in the result directory. The runner captures `RX-borrowed`, `RX-released` and `RX-copy-fallbacks` when it closes the contexts.

```text
worker 1 submitted 192 completed 192
worker 2 submitted 192 completed 192
flow 1 owner 1 submitted 32
flow 2 owner 2 submitted 32
worker 1 TX-app-loan 384 TX-loan-busy 0
worker 1 RX-borrowed 489 RX-released 489 RX-copy-fallbacks 0
```

In this run, worker 1 on VPP A completed 96 sends and 96 receives. It also handed 489 ingress packets to worker 2, with zero handoff drops. The 384 TX loans count packet buffers. Each 4 KiB send used four loaned payload fragments and produced one SEND completion. All 489 borrowed RX packet buffers were released.

## Choose the boundary you want to test

Use A to observe the reference transport under changes to the network. Use B to exercise the guest Verbs and PCI interfaces. Use C to experiment with application submissions and transport progression on VPP workers. The virtual links make it possible to test payloads, completions and counters on a single host. For throughput experiments on physical ports, the call slides give the hardware and traffic setup. [VPP / UET integration status](https://jtollet.github.io/uet-vpp-lab/slides/uet-vpp-integration/)

Thanks to Eric Davis for reviewing and merging changes to the UEC reference implementation and for the virtual device work that made the VFIO path possible.
