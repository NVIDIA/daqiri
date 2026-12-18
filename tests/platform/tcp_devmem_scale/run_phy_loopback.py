#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import signal
import statistics
import subprocess
import sys
import time

NETNS = f"daqiri-tcp-scale-{os.getpid()}"
KEYS = ["rx_bytes_phy", "tx_bytes_phy", "rx_packets_phy", "tx_packets_phy",
        "rx_wqe_err", "rx_out_of_buffer", "rx_steer_missed_packets"]

def run(*cmd, ns=False, capture=False, check=True):
    full = ["ip", "netns", "exec", NETNS, *map(str, cmd)] if ns else list(map(str, cmd))
    print("+ " + shlex.join(full), flush=True)
    result = subprocess.run(full, check=check, text=True, capture_output=capture)
    return result.stdout if capture else result.returncode

def save(path, *cmd, ns=False):
    result = run(*cmd, ns=ns, capture=True)
    path.write_text(result)
    return result

def counters(path):
    fields = {}
    for line in path.read_text().splitlines():
        key, _, value = line.strip().partition(":")
        if value.strip().isdigit():
            fields[key] = int(value)
    return fields


def rss_uses_default_table(output):
    rings = re.search(r"with ([1-9]\d*) RX ring\(s\)", output)
    rows = re.findall(r"^\s*\d+:[ \t]+([\d \t]+)$", output, re.MULTILINE)
    entries = [int(value) for row in rows for value in row.split()]
    return bool(rings and entries and all(
        queue == index % int(rings[1]) for index, queue in enumerate(entries)
    ))


class Port:
    def __init__(self, info, index, directory, queues):
        self.netdev = info["netdev"]
        self.bdf = info["bdf"]
        self.mac = info["mac"]
        self.gpu = info["gpu"]
        self.core_base = info["core_base"]
        self.tcp_base = 46000 + 32 * index
        self.src = f"198.18.{index}.1"
        self.dst = f"198.18.{index}.2"
        self.prefix = f"198.18.{index}.0/30"
        self.path = directory / f"port{index}-{self.netdev}"
        self.path.mkdir()
        self.queues = queues
        self.moved = self.loopback = self.rss_changed = self.features_changed = self.split_changed = False
        self.rules = []
        self.mtu = None
        self.original_rx = None
        self.ring_changed = False

    def ethtool(self, flag, *args, ns=None, capture=False):
        return run("ethtool", flag, self.netdev, *args,
                   ns=self.moved if ns is None else ns, capture=capture)

    def setup(self, mtu, rx_ring):
        flags = Path(f"/sys/class/net/{self.netdev}/flags")
        if int(flags.read_text().strip(), 16) & 1:
            raise RuntimeError(f"{self.netdev} was already up")
        if run("ip", "-o", "address", "show", "dev", self.netdev, "scope", "global",
               capture=True).strip():
            raise RuntimeError(f"{self.netdev} has a global address")
        if run("ip", "route", "show", "dev", self.netdev, capture=True).strip():
            raise RuntimeError(f"{self.netdev} has a route")
        self.mtu = int(Path(f"/sys/class/net/{self.netdev}/mtu").read_text())
        if Path(f"/sys/class/net/{self.netdev}/address").read_text().strip() != self.mac:
            raise RuntimeError(f"{self.netdev} MAC mismatches inventory")
        save(self.path / "link-original.txt", "ip", "-d", "link", "show", self.netdev)
        rss = save(self.path / "rss-original.txt", "ethtool", "-x", self.netdev)
        if not rss_uses_default_table(rss):
            raise RuntimeError(f"{self.netdev} has a custom RSS indirection table")
        feature = save(self.path / "features-original.txt", "ethtool", "-k", self.netdev)
        ring = save(self.path / "ring-original.txt", "ethtool", "-g", self.netdev)
        original = save(self.path / "plo-original.txt", "mlxreg", "-d", self.bdf,
                        "--reg_name", "PPLR", "--get", "--indexes", "local_port=1")
        if not re.search(r"lb_en\s+\|\s+0x00000000", original):
            raise RuntimeError(f"{self.netdev} has an active loopback already")
        if not all(f"{feature_name}: off" in feature
                   for feature_name in ("rx-gro-hw", "ntuple-filters")):
            raise RuntimeError(f"{self.netdev} has existing GRO or n-tuple configuration")
        if not re.search(r"TCP data split:\s+n/a", ring):
            raise RuntimeError(f"{self.netdev} already has TCP header split configured")
        self.loopback = True
        save(self.path / "phy-configure.txt", "mlxlink", "-d", self.bdf, "--loopback", "PH", "-y")
        run("ip", "link", "set", self.netdev, "netns", NETNS)
        self.moved = True
        run("bash", "-c", 'printf 0 > "/proc/sys/net/ipv4/conf/$1/rp_filter"; '
            'printf 1 > "/proc/sys/net/ipv4/conf/$1/accept_local"; '
            'printf 1 > "/proc/sys/net/ipv6/conf/$1/disable_ipv6"', "bash", self.netdev, ns=True)
        run("ip", "link", "set", self.netdev, "mtu", mtu, ns=True)
        run("ip", "addr", "add", f"{self.src}/32", "dev", self.netdev, ns=True)
        run("ip", "addr", "add", f"{self.dst}/32", "dev", self.netdev, ns=True)
        run("ip", "link", "set", self.netdev, "up", ns=True)
        run("ip", "route", "add", self.prefix, "table", 191, "dev", self.netdev,
            "scope", "link", "src", self.src, ns=True)
        for address in (self.src, self.dst):
            run("ip", "neigh", "replace", address, "lladdr", self.mac, "nud", "permanent",
                "dev", self.netdev, ns=True)
        for _ in range(16):
            if run("cat", f"/sys/class/net/{self.netdev}/carrier", ns=True, capture=True).strip() == "1":
                break
            time.sleep(1)
        else:
            raise RuntimeError(f"{self.netdev} PHY loopback never acquired carrier")
        link = save(self.path / "phy-active.txt", "mlxlink", "-d", self.bdf)
        if "PHY Local Loopback" not in link:
            raise RuntimeError(f"{self.netdev} did not activate PHY loopback")
        self.features_changed = True
        self.ethtool("-K", "rx-gro-hw", "on", "ntuple", "on")
        active = self.ethtool("-n", capture=True)
        if not re.search(r"Total 0 rules", active):
            raise RuntimeError(f"{self.netdev} has pre-existing steering rules")
        if rx_ring:
            found = re.search(r"Current hardware settings:\s*\nRX:\s*(\d+)", ring)
            if not found:
                raise RuntimeError(f"could not read initial RX ring size on {self.netdev}")
            self.original_rx = int(found.group(1))
            self.ring_changed = True
            self.ethtool("-G", "rx", rx_ring)
            save(self.path / "ring-tuned.txt", "ethtool", "-g", self.netdev, ns=True)
        self.split_changed = True
        self.ethtool("-G", "tcp-data-split", "on")
        self.rss_changed = True
        self.ethtool("-X", "equal", "7")
        for queue in range(self.queues):
            rule = 31 + queue
            self.ethtool("-N", "flow-type", "tcp4", "src-ip", self.src,
                         "dst-ip", self.dst, "src-port", self.tcp_base + 2 * queue,
                         "dst-port", self.tcp_base + 1 + 2 * queue, "action", 7 + queue, "loc", rule)
            self.rules.append(rule)
        save(self.path / "flow-rules.txt", "ethtool", "-n", self.netdev, ns=True)
        save(self.path / "route-tx.txt", "ip", "route", "get", self.dst, "from", self.src, ns=True)
        save(self.path / "route-rx.txt", "ip", "route", "get", self.dst, "from", self.src,
             "iif", self.netdev, ns=True)
        save(self.path / "ping.txt", "ping", "-c", 1, "-W", 2, "-I", self.src, self.dst, ns=True)

    def snapshot(self, name):
        save(self.path / name, "ethtool", "-S", self.netdev, ns=True)

    def verify(self):
        before = counters(self.path / "counters-before.txt")
        after = counters(self.path / "counters-after.txt")
        keys = KEYS + [f"rx{queue}_{suffix}" for queue in range(7, 7 + self.queues)
                       for suffix in ("bytes", "packets", "wqe_err")]
        delta = {key: after[key] - before[key] for key in keys if key in after and key in before}
        (self.path / "hardware-delta.json").write_text(json.dumps(delta, indent=2))
        if delta.get("tx_packets_phy", 0) <= 0 or delta.get("rx_packets_phy", 0) <= 0:
            raise RuntimeError(f"{self.netdev} PHY counters are flat")
        for queue in range(7, 7 + self.queues):
            if delta.get(f"rx{queue}_bytes", 0) <= 0:
                raise RuntimeError(f"{self.netdev} queue {queue} carried no receive traffic")
        save(self.path / "phy-after.txt", "mlxlink", "-d", self.bdf)
        return delta

    def cleanup(self):
        problems = []
        def do(*cmd, ns=False):
            try:
                run(*cmd, ns=ns)
            except subprocess.CalledProcessError:
                problems.append(shlex.join(list(map(str, cmd))))
        if self.moved:
            for rule in self.rules:
                do("ethtool", "-N", self.netdev, "delete", rule, ns=True)
            if self.rss_changed:
                do("ethtool", "-X", self.netdev, "default", ns=True)
            if self.split_changed:
                do("ethtool", "-G", self.netdev, "tcp-data-split", "auto", ns=True)
            if self.features_changed:
                do("ethtool", "-K", self.netdev, "ntuple", "off", "rx-gro-hw", "off", ns=True)
            if self.ring_changed:
                do("ethtool", "-G", self.netdev, "rx", self.original_rx, ns=True)
            do("ip", "link", "set", self.netdev, "down", "mtu", self.mtu, ns=True)
            do("ip", "link", "set", self.netdev, "netns", os.getpid(), ns=True)
        if self.loopback:
            do("mlxlink", "-d", self.bdf, "--loopback", "NO", "-y")
            try:
                plo = save(self.path / "plo-restored.txt", "mlxreg", "-d", self.bdf,
                           "--reg_name", "PPLR", "--get", "--indexes", "local_port=1")
                if not re.search(r"lb_en\s+\|\s+0x00000000", plo):
                    problems.append("loopback register")
                for flag, name in [("-x", "rss"), ("-k", "features"), ("-g", "ring")]:
                    current = save(self.path / f"{name}-restored.txt", "ethtool", flag, self.netdev)
                    if current != (self.path / f"{name}-original.txt").read_text():
                        problems.append(name)
                save(self.path / "link-restored.txt", "ip", "-d", "link", "show", self.netdev)
                flags = int(Path(f"/sys/class/net/{self.netdev}/flags").read_text().strip(), 16)
                mtu = int(Path(f"/sys/class/net/{self.netdev}/mtu").read_text())
                if flags & 1 or mtu != self.mtu:
                    problems.append("administrative state or MTU")
            except (OSError, subprocess.CalledProcessError) as error:
                problems.append(str(error))
        if problems:
            print(f"Cleanup issues on {self.netdev}: {problems}", file=sys.stderr, flush=True)
        return problems

def configure(ports, mode, path, pool_mib):
    regions = []
    endpoints = []
    lanes = []
    senders = []
    for port in ports:
        for i in range(port.queues):
            n = len(lanes)
            queue = 7 + i
            rx_io, rx_app, tx = (port.core_base + 3 * i + offset for offset in range(3))
            region = f"RX_{n}"
            regions.append(dict(name=region, kind=mode, affinity=port.gpu,
                                num_bufs=pool_mib * 16, buf_size=65536))
            endpoints.append(dict(name=f"flow_{n}", address=port.netdev,
                                  socket_config=dict(mode="server",
                                                     local_addr=f"tcp://{port.dst}:{port.tcp_base + 1 + 2*i}"),
                                  rx=dict(queues=[dict(name=region, id=queue, cpu_core=rx_io,
                                                       batch_size=1, memory_regions=[region])])))
            lanes.append((n, queue, rx_app))
            senders.append((tx, port.dst, port.tcp_base + 1 + 2*i, port.tcp_base + 2*i))
    config = {"daqiri": {"cfg": dict(version=1, stream_type="socket", engine="socket",
                                    master_core=-1, memory_regions=regions, interfaces=endpoints)}}
    (path / "config.yaml").write_text(json.dumps(config, indent=2) + "\n")
    (path / "lanes.txt").write_text("".join(f"{n} {q} {cpu}\n" for n, q, cpu in lanes))
    return senders

def summarize(path, expected, flows):
    samples = []
    summary = {"flows": [], "sample_gbps": []}
    for line in (path / "receiver.log").read_text().splitlines():
        parts = line.split()
        if not parts:
            continue
        if parts[0] == "SAMPLE":
            samples.append((float(parts[1]), [int(value) for value in parts[2:]]))
        elif parts[0] == "FLOW":
            summary["flows"].append(dict(port=int(parts[1]), queue=int(parts[2]), cpu=int(parts[3]),
                                         bytes=int(parts[4]), chunks=int(parts[5]),
                                         seconds=float(parts[6]), gbps=float(parts[7])))
        elif parts[0] == "TOTAL":
            summary["total_bytes"] = int(parts[1])
            summary["wall_seconds"] = float(parts[2])
            summary["wall_gbps"] = float(parts[3])
    if len(summary["flows"]) != flows or summary.get("total_bytes") != flows * expected:
        raise RuntimeError("aggregate byte count or flow count mismatch")
    steady = []
    for (t0, b0), (t1, b1) in zip(samples, samples[1:]):
        rate = sum(y - x for x, y in zip(b0, b1)) * 8e-9 / (t1 - t0)
        summary["sample_gbps"].append(rate)
        if t0 >= 2 and all(0 < x < y < expected for x, y in zip(b0, b1)):
            steady.append(rate)
    summary["steady_samples"] = len(steady)
    summary["steady_gbps"] = statistics.median(steady) if steady else None
    return summary

def main():
    parser = argparse.ArgumentParser(description="Compare DAQIRI TCP RX over ConnectX PHY loopback")
    parser.add_argument("name")
    parser.add_argument("ports", type=int)
    parser.add_argument("queues", type=int)
    parser.add_argument("gib_per_flow", type=int)
    parser.add_argument("memory", choices=["host", "device"])
    parser.add_argument("--ports-file", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--output-dir", type=Path, default=Path("tcp-scale-results"))
    parser.add_argument("--mtu", type=int, default=1500)
    parser.add_argument("--rx-ring", type=int, default=0)
    parser.add_argument("--pool-mib", type=int, default=128)
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", args.name):
        parser.error("name must be a single directory name")
    available = json.loads(args.ports_file.read_text())
    if not 1 <= args.ports <= min(len(available), 8) or not 1 <= args.queues <= 8:
        parser.error("select one to eight configured ports and one to eight queues per port")
    if min(args.gib_per_flow, args.pool_mib, args.mtu) <= 0 or args.rx_ring < 0:
        parser.error("transfer size, pool size, and MTU must be positive (RX ring 0 keeps the current size)")
    selected = available[:args.ports]
    for key in ("netdev", "bdf"):
        if len({port[key] for port in selected}) != args.ports:
            parser.error(f"each port must have a distinct {key}")
    cores = [cpu for info in selected for cpu in
             range(info["core_base"], info["core_base"] + 3 * args.queues)]
    if len(cores) != len(set(cores)) or set(cores) - os.sched_getaffinity(0):
        parser.error("the sender and receiver CPU ranges must be disjoint and available")
    build_dir = args.build_dir.resolve()
    validator = build_dir / "tools/daqiri_config_validate"
    receiver_exe = build_dir / "tests/cpp/daqiri_tcp_devmem_scale"
    sender_exe = build_dir / "tests/cpp/daqiri_tcp_devmem_send"
    for binary in (validator, receiver_exe, sender_exe):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            parser.error(f"missing executable: {binary}")
    path = args.output_dir.resolve() / args.name
    path.mkdir(parents=True)
    config = {key: str(value) if isinstance(value, Path) else value
              for key, value in vars(args).items()}
    (path / "case.json").write_text(json.dumps(config, indent=2))
    ports = [Port(info, index, path, args.queues)
             for index, info in enumerate(selected)]
    processes = []
    ns_created = False
    exit_code = 0

    def spawn(command, log):
        full = ["ip", "netns", "exec", NETNS, *map(str, command)]
        print("+ " + shlex.join(full), flush=True)
        with log.open("w") as stream:
            child = subprocess.Popen(full, stdout=stream, stderr=subprocess.STDOUT,
                                     start_new_session=True)
        processes.append(child)
        return child

    def terminate(_signum, _frame):
        raise KeyboardInterrupt("termination requested")

    signal.signal(signal.SIGTERM, terminate)
    try:
        run("ip", "netns", "add", NETNS)
        ns_created = True
        run("ip", "link", "set", "lo", "up", ns=True)
        run("bash", "-c", "printf 0 > /proc/sys/net/ipv4/conf/all/rp_filter", ns=True)
        run("ip", "rule", "add", "pref", 100, "lookup", "local", ns=True)
        run("ip", "rule", "del", "pref", 0, "lookup", "local", ns=True)
        run("ip", "rule", "add", "pref", 50, "iif", "lo", "lookup", 191, ns=True)
        for port in ports:
            port.setup(args.mtu, args.rx_ring)
        senders = configure(ports, args.memory, path, args.pool_mib)
        save(path / "validation.log", validator, path / "config.yaml", ns=True)
        bytes_per_flow = args.gib_per_flow * 1024**3
        for port in ports:
            port.snapshot("counters-before.txt")
        receiver_log = path / "receiver.log"
        receiver = spawn([receiver_exe, path / "config.yaml", path / "lanes.txt",
                          bytes_per_flow, args.memory], receiver_log)
        for _ in range(1800):
            if "READY" in receiver_log.read_text().splitlines():
                break
            if receiver.poll() is not None:
                raise RuntimeError("receiver exited before READY:\n" + receiver_log.read_text())
            time.sleep(0.1)
        else:
            raise RuntimeError("receiver never became ready")
        for i, (cpu, dst, dport, sport) in enumerate(senders):
            spawn(["taskset", "-c", cpu, sender_exe,
                   "--bandwidth", dst, dport, bytes_per_flow, sport], path / f"sender-{i}.log")
        deadline = time.monotonic() + 215
        while receiver.poll() is None:
            if any(p.poll() not in (None, 0) for p in processes[1:]):
                raise RuntimeError("at least one sender failed")
            if time.monotonic() > deadline:
                raise RuntimeError("receiver timed out")
            time.sleep(0.2)
        if receiver.returncode != 0 or any(p.wait(timeout=5) != 0 for p in processes[1:]):
            raise RuntimeError("receiver or sender failed")
        for i in range(len(senders)):
            if f"sent_bytes={bytes_per_flow}" not in (path / f"sender-{i}.log").read_text():
                raise RuntimeError(f"sender {i} did not submit the configured byte count")
        for port in ports:
            port.snapshot("counters-after.txt")
        summary = summarize(path, bytes_per_flow, len(senders))
        summary["config"] = config
        summary["hardware"] = [port.verify() for port in ports]
        (path / "summary.json").write_text(json.dumps(summary, indent=2))
        print(json.dumps(summary), flush=True)
    except (Exception, KeyboardInterrupt) as error:
        print(f"Benchmark failed: {error}", file=sys.stderr, flush=True)
        exit_code = 1
    finally:
        for process in reversed(processes):
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
        for port in reversed(ports):
            if port.cleanup():
                exit_code = 90
        if ns_created and run("ip", "netns", "delete", NETNS, check=False):
            exit_code = 90
        (path / "exit-status.txt").write_text(str(exit_code) + "\n")
    return exit_code

if __name__ == "__main__":
    sys.exit(main())
