#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify native libuet termination and tagged libfabric CQ results on a veth pair."""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import select
import subprocess
import tempfile
import time


def run(*args):
    return subprocess.run([str(x) for x in args], check=True, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=25).stdout


def expect(proc, marker, log):
    if not select.select([proc.stdout], [], [], 20)[0]:
        raise RuntimeError(f"client timed out waiting for {marker}\n{log.read_text()}")
    line = proc.stdout.readline().decode().strip().split()
    if not line or line[0] != marker:
        raise RuntimeError(f"expected {marker}, received {line}\n{log.read_text()}")
    return line


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--workers", type=int, choices=(1, 2), default=2)
    parser.add_argument("--results", type=Path)
    parser.add_argument("--tx-loan", action="store_true", help="test the provider's application TX loan API")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("Run with sudo to create the isolated network namespaces")
    cpus = sorted(os.sched_getaffinity(0))
    per_side = args.workers + 1
    if len(cpus) < 2 * per_side:
        parser.error(f"{2 * per_side} online CPUs required in the current affinity mask")
    build = args.build.resolve()
    prefix = Path((build / "vpp-prefix").read_text().strip())
    fabric = Path((build / "fabric-lib").read_text().strip())
    sdk_lib = next((prefix / "lib").rglob("VPPConfig.cmake")).parents[2]
    plugins = build / "plugin-build/lib/vpp_plugins"
    library = build / "uet-ref-prov/libuet_fabric.so"
    results = args.results.resolve() if args.results else Path(tempfile.mkdtemp(prefix="uet-preview-results-"))
    if args.results:
        results.mkdir(parents=True, exist_ok=False)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("UET_", "FI_"))}
    env.update(LD_LIBRARY_PATH=f"{sdk_lib}:{fabric}:{build / 'plugin-build/lib'}", UET_PDS="pds")
    if args.tx_loan:
        env["UET_VPP_OFI_TX_LOAN_POOL"] = "contexts"
    names = [f"uet-preview-{os.getpid()}-{side}" for side in "ab"]
    ips = {side: f"192.0.2.{index}" for index, side in enumerate("ab", 1)}
    address = {side: f"{ips[side]} 3 15 12582928" for side in "ab"}
    peer = {"a": "b", "b": "a"}
    # The paired-direction PDC fixture uses three TX and three RX contexts per worker.
    flows_per_worker = 3
    flows_per_direction = args.workers * flows_per_worker
    vpps = {}

    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="uetp-", dir="/tmp")))

        def cli(side, command, marker=None):
            text = run(prefix / "bin/vppctl", "-s", tmp / f"{side}.ctl", command)
            with (results / f"{side}-cli.log").open("a") as log:
                log.write(f"{command}\n{text}\n")
            if marker and marker not in text:
                raise RuntimeError(f"{command}: {text}")
            return text

        for ns in names:
            run("ip", "netns", "add", ns)
            stack.callback(run, "ip", "netns", "delete", ns)
        run("ip", "link", "add", "uet0", "netns", names[0], "type", "veth", "peer", "name", "uet0", "netns", names[1])
        for i, side in enumerate("ab"):
            ns = names[i]
            run("ip", "-n", ns, "link", "set", "lo", "up")
            run("ip", "-n", ns, "link", "set", "uet0", "up")
            run("ip", "-n", ns, "link", "add", "uet-init", "type", "dummy")
            run("ip", "-n", ns, "addr", "add", f"{ips[side]}/32", "dev", "uet-init")
            run("ip", "-n", ns, "link", "set", "uet-init", "up")
            main_cpu = cpus[i * per_side]
            workers = ",".join(map(str, cpus[i * per_side + 1:(i + 1) * per_side]))
            config = tmp / f"{side}.conf"
            config.write_text(f"""unix {{ nodaemon runtime-dir {tmp / side} cli-listen {tmp / (side + '.ctl')} }}
api-segment {{ prefix {ns} }}
statseg {{ socket-name {tmp / (side + '.stat')} }}
cpu {{ main-core {main_cpu} corelist-workers {workers} }}
memory {{ main-heap-size 256M main-heap-page-size 4K }}
buffers {{ buffers-per-numa 4096 page-size 4K }}
plugins {{
  path {plugins}:{sdk_lib}/vpp_plugins
  plugin default {{ disable }}
  plugin af_packet_plugin.so {{ enable }}
  plugin uet_native_context_plugin.so {{ enable }}
  plugin uet_native_ofi_channel_plugin.so {{ enable }}
}}
""")
            log = stack.enter_context((results / f"{side}-vpp.log").open("w"))
            proc = subprocess.Popen(["ip", "netns", "exec", ns, str(prefix / "bin/vpp"), "-c", str(config)],
                                    env=env, stdout=log, stderr=subprocess.STDOUT)
            stack.callback(stop, proc)
            vpps[side] = proc
            deadline = time.monotonic() + 15
            while not (tmp / f"{side}.ctl").exists():
                if proc.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError((results / f"{side}-vpp.log").read_text())
                time.sleep(.02)
            cli(side, "create host-interface v2 name uet0", "host-uet0")
            cli(side, "set interface rx-mode host-uet0 polling")
            cli(side, "set interface state host-uet0 up")
            cli(side, f"set interface ip address host-uet0 {ips[side]}/30")
        macs = {side: re.search(r"Ethernet address ([\da-f:]+)", cli(side, "show hardware-interfaces host-uet0"),
                               re.I)[1] for side in "ab"}
        clients = {}
        for side in "ab":
            cli(side, f"test uet native contexts open interface host-uet0 pid 3 ri 15 initiator 12582928 "
                f"peer {ips[peer[side]]} pid 3 ri 15 initiator 12582928 mac {macs[peer[side]]} "
                f"flows {2 * flows_per_direction} library {library} support {fabric / 'libfabric.so.1'} "
                f"owners {args.workers} rx-flow-offset {flows_per_direction} rx-borrow tx-direct tx-batch tx-graph-batch",
                f"one UET endpoint open with {2 * flows_per_direction} contexts on {args.workers} workers")
            assert str(library) in Path(f"/proc/{vpps[side].pid}/maps").read_text()
            for worker in range(1, args.workers + 1):
                sock = tmp / f"{side}-{worker}.ofi"
                loan = " tx-loan" if args.tx_loan else ""
                cli(side, f"test uet native fabric worker {worker} session {worker} local {address[side]} "
                    f"peer {address[peer[side]]} wait 0 socket {sock}{loan} contexts", "OFI channel listening")
                log = results / f"{side}-client-{worker}.log"
                client_env = dict(env, FI_PROVIDER="uet", FI_PROVIDER_PATH=str(build / "provider"),
                                  UET_NIC_SHIM="vpp-native", UET_VPP_NATIVE_SOCKET=str(sock),
                                  UET_VPP_NATIVE_TX_LOAN=str(int(args.tx_loan)), FI_UET_TEST_THREAD_DOMAIN="1")
                with log.open("w") as errors:
                    client = subprocess.Popen([str(build / "fabric-client"), "poll", *address[peer[side]].split()],
                                              env=client_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                              stderr=errors, bufsize=0)
                stack.callback(stop, client)
                clients[side, worker] = client, log
                expect(client, "ready", log)
                maps = Path(f"/proc/{client.pid}/maps").read_text()
                assert "/libuet-fi.so" in maps and "/libuet_fabric.so" not in maps

        operations = 32
        bytes_per_message = 4096
        start = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) + 500_000_000
        for (side, worker), (client, _) in clients.items():
            tag = worker << 20
            command = (f"duplex {tag} {bytes_per_message} {2 * flows_per_worker} {2 * flows_per_worker} {operations} {flows_per_worker} {args.workers} "
                       f"{int(side == 'b')} {start} 0 0 0 1 0\n")
            client.stdin.write(command.encode())
            client.stdin.flush()
        for client, log in clients.values():
            expect(client, "armed", log)
        for (side, worker), (client, log) in clients.items():
            status = expect(client, "duplex", log)
            assert list(map(int, status[2:4])) == [flows_per_worker * operations] * 2, status
            client.stdin.close()
            assert client.wait(timeout=10) == 0, log.read_text()
            cli(side, f"test uet native fabric worker {worker} stats", f"completions {2 * flows_per_worker * operations}")
            cli(side, f"test uet native fabric worker {worker} close", "OFI channel closed")
        for side in "ab":
            cli(side, "test uet native contexts stats")
            cli(side, "test uet native contexts close", "contexts closed")

    report = {"passed": True, "vpp_instances": 2, "workers_per_vpp": args.workers,
              "verified_tagged_messages_per_direction": flows_per_direction * operations,
              "bytes_per_message": bytes_per_message, "application_tx_loans": args.tx_loan,
              "link": "isolated Linux veth via VPP AF_PACKET"}
    (results / "summary.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    print(f"Logs in {results}")


if __name__ == "__main__":
    main()
