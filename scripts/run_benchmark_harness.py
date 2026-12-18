#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Run bandwidth or latency sweeps across two cabled local ports."""

from __future__ import annotations

import argparse
import contextlib
import csv
import ctypes
import ipaddress
import json
import math
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import asdict, dataclass, replace
from itertools import product
from pathlib import Path

if __package__:
    from . import benchmark_recipe
    from .daqiri_config import load_document, perftest
    from .daqiri_config.profiles import ETHERNET_HEADER_SIZE
else:
    import benchmark_recipe
    from daqiri_config import load_document, perftest
    from daqiri_config.profiles import ETHERNET_HEADER_SIZE


REPO_ROOT = Path(__file__).resolve().parents[1]
SYSFS = Path("/sys")
STANDARD_ETHERNET_MTU = 1500
DPDK_MIN_MTU = 68
ETHERNET_FCS_SIZE = 4
DPDK_MTU_OVERHEAD = ETHERNET_HEADER_SIZE + ETHERNET_FCS_SIZE
DPDK_MAX_MTU = perftest.RAW_MAX_FRAME_SIZE - DPDK_MTU_OVERHEAD
CUDA_INTEGRATED = 18
CUDA_DMA_BUF_SUPPORTED = 124
UDP_IPV4_OVERHEAD = perftest.UDP_IPV4_HEADER_SIZE - ETHERNET_HEADER_SIZE
IP_VALIDATION_TIMEOUT = 40
ROLE_DIRECTIONS = {"server": "rx", "client": "tx"}
APPLICATION_METRICS = (
    "packets", "bytes", "messages_per_second", "gbps", "errors", "drain_packets", "drain_bytes",
)
PHY_METRICS = ("phy_packets_delta", "phy_median_gbps", "phy_samples")
SUMMARY_COLUMNS = (
    "attempt", "engine", "packet_size", "repetition", "queues", "status",
    "validation_exit_code", "perftest_exit_code", "error", "daqiri_version", "measurement_seconds",
    *(f"{direction}_{metric}" for direction in ("tx", "rx")
      for metric in (*APPLICATION_METRICS, *PHY_METRICS)),
    "path",
    "transport", "message_size", "tx_measurement_seconds", "rx_measurement_seconds",
    "server_validation_exit_code", "client_validation_exit_code",
    "server_perftest_exit_code", "client_perftest_exit_code", "wire_evidence",
)
WORKLOAD_METRICS = ("windows", "payload_bytes", "input_bytes", "partial_packets")
WORKLOAD_SUMMARY_COLUMNS = (
    "workload_kind", *perftest.WORKLOAD_OPTIONS, *(f"rx_workload_{metric}" for metric in WORKLOAD_METRICS),
)
PACING_REQUEST_COLUMNS = ("requested_pacing_gbps", "requested_aggregate_pacing_gbps")
PACING_SUMMARY_COLUMNS = (*PACING_REQUEST_COLUMNS, "loss_status", "loss_reasons", "rate_status")
PACING_TARGET_FRACTION = 0.98
LATENCY_OPTIONS = ("samples", "warmup_samples", "timeout", "realtime_priority")
BANDWIDTH_OPTIONS = ("seconds", "warmup_seconds")
LATENCY_STATISTICS = ("min_ns", "median_ns", "p95_ns", "p99_ns", "max_ns")
LATENCY_ATTEMPT_COLUMNS = ("attempt", "engine", "transport", "packet_size", "message_size",
                           "repetition", "queues", "status")
LATENCY_COLUMNS = (
    *LATENCY_ATTEMPT_COLUMNS, "direction", "queue", "timeouts",
    *(f"{clock}_{metric}" for clock in ("software", "hardware")
      for metric in ("method", "samples", *LATENCY_STATISTICS)),
)


@dataclass(frozen=True)
class CudaDevice:
    ordinal: int
    name: str
    integrated: bool | None
    dma_buf_supported: bool | None


@dataclass(frozen=True)
class MemoryChoice:
    kind: str | None
    affinity: int
    reason: str


def system_model() -> str:
    for path in ("/proc/device-tree/model", "/sys/firmware/devicetree/base/model",
                 "/sys/class/dmi/id/product_name"):
        try:
            model = Path(path).read_text(encoding="utf-8", errors="replace").strip("\0\n ")
        except OSError:
            continue
        if model:
            return model
    return ""


def cuda_devices() -> list[CudaDevice]:
    cuda = ctypes.CDLL("libcuda.so.1")
    count = ctypes.c_int()
    if status := cuda.cuInit(0):
        raise ValueError(f"cuInit returned {status}")
    if status := cuda.cuDeviceGetCount(ctypes.byref(count)):
        raise ValueError(f"cuDeviceGetCount returned {status}")

    def attribute(device, code):
        value = ctypes.c_int()
        status = cuda.cuDeviceGetAttribute(ctypes.byref(value), code, device)
        return None if status else bool(value.value)

    devices = []
    for ordinal in range(count.value):
        device = ctypes.c_int()
        name = ctypes.create_string_buffer(128)
        if status := cuda.cuDeviceGet(ctypes.byref(device), ordinal):
            raise ValueError(f"cuDeviceGet({ordinal}) returned {status}")
        if status := cuda.cuDeviceGetName(name, len(name), device):
            raise ValueError(f"cuDeviceGetName({ordinal}) returned {status}")
        devices.append(CudaDevice(
            ordinal, name.value.decode(errors="replace"), attribute(device, CUDA_INTEGRATED),
            attribute(device, CUDA_DMA_BUF_SUPPORTED),
        ))
    return devices


def detect_memory() -> MemoryChoice:
    model = system_model()
    try:
        devices = cuda_devices()
        detail = "no CUDA-visible GPU" if not devices else ", ".join(
            f"CUDA {gpu.ordinal} ({gpu.name})" for gpu in devices
        )
    except (AttributeError, OSError, ValueError) as exc:
        devices = []
        detail = f"CUDA detection unavailable ({exc})"

    igx = "igx" in model.casefold()
    if igx and (discrete := next((gpu for gpu in devices
                                 if gpu.integrated is False and gpu.dma_buf_supported is True), None)):
        return MemoryChoice("device", discrete.ordinal,
                            f"{model}, CUDA {discrete.ordinal} ({discrete.name}) supports DMA-BUF")
    if gb10 := next((gpu for gpu in devices if "gb10" in gpu.name.casefold()), None):
        return MemoryChoice("host_pinned", gb10.ordinal,
                            f"CUDA {gb10.ordinal} ({gb10.name}) uses unified memory")
    if devices and all(gpu.integrated is True for gpu in devices):
        return MemoryChoice("host_pinned", devices[0].ordinal, f"integrated GPUs only ({detail})")
    if "dgx spark" in model.casefold():
        return MemoryChoice("host_pinned", 0, f"{model} uses unified memory ({detail})")
    if igx and devices:
        detail += ", no CUDA-visible discrete GPU reported DMA-BUF support"
    return MemoryChoice(None, 0, f"using engine defaults; payload memory placement could not be "
                        f"established for {model or 'this system'} ({detail})")


def point_parser(prog: str | None = None) -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog=prog, description=__doc__, allow_abbrev=False,
        epilog="Run a suite with --recipe FILE --output-dir DIR. "
               "Render a saved suite with --render-report RUN_DIR. "
               "See --recipe-help for recipe mode options.",
    )
    parser.add_argument("--test", choices=("bw", "lat"), default="bw", help="default: bw")
    parser.add_argument("--tx-port", required=True, help="sender netdev (or PCI BDF for raw)")
    parser.add_argument("--rx-port", required=True, help="receiver netdev (or PCI BDF for raw)")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--engine", choices=("ibverbs", "dpdk"), action="append",
                      help="raw Ethernet engine; repeat to compare both")
    mode.add_argument("--transport", choices=("roce", "tcp", "udp"), action="append",
                      help="IP transport; repeat to compare transports")
    parser.add_argument("--packet-size", type=int, action="append", metavar="BYTES",
                        help="L2 frame bytes excluding FCS; repeat for a sweep (default: 1024 bw, 64 lat)")
    ip = parser.add_argument_group("IP transport settings")
    ip.add_argument("--message-size", type=int, action="append", metavar="BYTES",
                    help="application message bytes; repeat for a sweep (default: 1024 bw, 64 lat)")
    for direction in ("tx", "rx"):
        ip.add_argument(f"--{direction}-netns", help="existing network namespace")
        ip.add_argument(f"--{direction}-address", type=ipaddress.IPv4Address, metavar="IP")
        ip.add_argument(f"--{direction}-app-cores", metavar="CPU[,CPU...]")
        ip.add_argument(f"--{direction}-depth", type=int, help="RoCE work-request depth")
    for port, default in (("client", 19515), ("server", 18515), ("control", 18500)):
        ip.add_argument(f"--{port}-port", type=int, metavar="PORT", help=f"default: {default}")
    ip.add_argument("--peer-timeout", type=int, help="native peer connection deadline in seconds (default: 60)")
    ip.add_argument("--attempt-timeout", type=int, help="override the paired-run deadline in seconds")
    parser.add_argument("--seconds", type=int, help="bandwidth measurement seconds (default: 10)")
    parser.add_argument("--warmup-seconds", type=int, help="bandwidth warmup seconds (default: 2)")
    pacing = parser.add_mutually_exclusive_group()
    pacing.add_argument("--pacing-gbps", type=perftest.pacing_rate, action="append", metavar="GBPS",
                        help="raw ibverbs wire-rate pacing per TX queue; repeat for a no-drop sweep "
                             "(0 is an unpaced control)")
    pacing.add_argument("--adaptive-no-drop", action="store_true",
                        help="raw ibverbs or UDP bandwidth: start unpaced and search for a verified loss-free rate")
    parser.add_argument("--bidirectional", action="store_true",
                        help="raw ibverbs bandwidth in both directions")
    perftest.add_workload_arguments(parser)
    latency = parser.add_argument_group("Latency settings (--test lat)")
    latency.add_argument("--hardware-rtt", action="store_true",
                         help="paired raw ibverbs echo timed with the initiator's NIC clock")
    latency.add_argument("--samples", type=int, help="measured probes per queue (default: 10000)")
    latency.add_argument("--warmup-samples", type=int, help="warmup probes per queue (default: 1000)")
    latency.add_argument("--timeout", type=int, help="native per-probe and phase timeout in seconds (default: 5)")
    latency.add_argument("--realtime-priority", type=int, help="SCHED_FIFO priority for application threads (1–98)")
    for direction in ("tx", "rx"):
        latency.add_argument(f"--{direction}-poll", choices=("direct", "indirect"),
                             help="defaults to direct for ibverbs/RoCE, indirect for DPDK/TCP/UDP")
    parser.add_argument("--repeats", type=int, default=1, help="runs per engine or transport and size (default: 1)")
    parser.add_argument("--queues", type=int, default=1, help="queue pairs per run (default: 1)")
    parser.add_argument("--batch-size", type=int,
                        help=f"indirect poller batch size (default: {perftest.BW_DEFAULT_BATCH_SIZE} bw, "
                             "bounded by automatic RoCE buffer sizing, 1 lat)")
    parser.add_argument("--master-core", type=int)
    for scope in ("app", "tx", "rx"):
        parser.add_argument(f"--{scope}-cores", metavar="CPU[,CPU...]")
    for direction in ("tx", "rx"):
        parser.add_argument(f"--{direction}-mr", action="append", metavar="KIND:BYTES:COUNT[:AFFINITY]",
                            help="override memory for this direction; repeat for ordered segments")
    parser.add_argument("--perftest", type=Path, metavar="PATH", help="path to daqiri_perftest launcher")
    parser.add_argument("--build-dir", type=Path, help="build directory containing the launcher or its tools")
    parser.add_argument("--output-dir", type=Path, required=True, metavar="DIR", help="new results directory")
    parser.add_argument("--dry-run", action="store_true", help="print the plan and validate YAML using perftest")
    return parser


def parse_args(argv: list[str] | None, *, parser: argparse.ArgumentParser | None = None) -> argparse.Namespace:
    parser = parser or point_parser()
    args = parser.parse_args(argv)
    raw_ibverbs_bandwidth = args.test == "bw" and args.engine == ["ibverbs"]
    udp_bandwidth = args.test == "bw" and args.transport == ["udp"]
    if args.hardware_rtt and (args.test != "lat" or args.engine != ["ibverbs"]):
        parser.error("--hardware-rtt requires raw ibverbs latency")
    if args.hardware_rtt and any(
        getattr(args, f"{direction}_poll") == "indirect" or getattr(args, f"{direction}_cores") is not None
        for direction in ("tx", "rx")
    ):
        parser.error("--hardware-rtt requires direct TX and RX polling; use per-role application cores")
    if args.bidirectional and (not raw_ibverbs_bandwidth or args.workload != "none"):
        parser.error("--bidirectional requires raw ibverbs bandwidth without a GPU workload")
    if args.adaptive_no_drop and not (raw_ibverbs_bandwidth or udp_bandwidth):
        parser.error("--adaptive-no-drop requires raw ibverbs bandwidth or UDP bandwidth exclusively")
    if args.pacing_gbps is not None:
        if not raw_ibverbs_bandwidth:
            parser.error("--pacing-gbps requires raw ibverbs bandwidth exclusively")
        if len(set(args.pacing_gbps)) != len(args.pacing_gbps):
            parser.error("--pacing-gbps selections must be distinct")
    try:
        args.gpu_workload = perftest.workload_settings(args, supported=raw_ibverbs_bandwidth)
    except ValueError as exc:
        parser.error(str(exc))
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    if args.test == "lat":
        if any(getattr(args, option) is not None for option in BANDWIDTH_OPTIONS):
            parser.error("--seconds and --warmup-seconds require --test bw")
        for option, default, minimum, maximum in (
            ("samples", 10_000, 1, 2**31 - 1), ("warmup_samples", 1_000, 0, 2**31 - 1),
            ("timeout", 5, 1, 300), ("realtime_priority", None, 1, 98),
        ):
            value = getattr(args, option)
            if value is None:
                setattr(args, option, default)
            elif not minimum <= value <= maximum:
                parser.error(f"--{option.replace('_', '-')} must be in {minimum}..{maximum}")
        if not 1 <= args.queues <= 512:
            parser.error("--queues must be in 1..512")
        if args.batch_size is None:
            args.batch_size = 1
        elif args.batch_size != 1:
            parser.error("latency requires --batch-size 1")
        for direction in ("tx", "rx"):
            if getattr(args, f"{direction}_poll") == "direct":
                if (args.engine and "dpdk" in args.engine) or (set(args.transport or ()) - {"roce"}):
                    parser.error("direct polling requires raw ibverbs or RoCE")
                if getattr(args, f"{direction}_cores") is not None:
                    parser.error(f"--{direction}-cores requires indirect polling")
    else:
        if any(getattr(args, option) is not None for option in (*LATENCY_OPTIONS, "tx_poll", "rx_poll")):
            parser.error("probe and poll settings require --test lat")
        if args.seconds is None:
            args.seconds = 10
        if args.warmup_seconds is None:
            args.warmup_seconds = 2
        if args.engine and args.batch_size is None:
            args.batch_size = perftest.BW_DEFAULT_BATCH_SIZE
    if args.batch_size is not None and not 1 <= args.batch_size <= 65535:
        parser.error("--batch-size must be in 1..65535")
    default_size = 64 if args.test == "lat" else 1024
    if args.engine:
        if args.tx_port == args.rx_port:
            parser.error("--tx-port and --rx-port must identify distinct PCI ports")
        ip_options = ("message_size", "tx_netns", "rx_netns", "tx_address", "rx_address", "tx_depth", "rx_depth")
        paired_options = ("tx_app_cores", "rx_app_cores", "client_port", "server_port", "control_port",
                          "peer_timeout", "attempt_timeout")
        if any(getattr(args, option) is not None for option in ip_options):
            parser.error("IP transport settings require --transport")
        if args.hardware_rtt:
            set_paired_defaults(args, parser)
        elif any(getattr(args, option) is not None for option in paired_options):
            parser.error("paired settings require --transport or --hardware-rtt")
        args.packet_size = args.packet_size or [default_size]
        if len(set(args.engine)) != len(args.engine) or len(set(args.packet_size)) != len(args.packet_size):
            parser.error("engine and packet size selections must be distinct")
        if not all(64 <= size <= perftest.RAW_MAX_FRAME_SIZE for size in args.packet_size):
            parser.error(f"--packet-size must be in 64..{perftest.RAW_MAX_FRAME_SIZE}")
        if args.gpu_workload:
            try:
                for size in args.packet_size:
                    perftest.workload_input_bytes(args.gpu_workload, size - perftest.UDP_IPV4_HEADER_SIZE)
            except ValueError as exc:
                parser.error(str(exc))
        return args

    if args.packet_size:
        parser.error("--packet-size requires --engine")
    args.message_size = args.message_size or [default_size]
    if len(set(args.transport)) != len(args.transport) or len(set(args.message_size)) != len(args.message_size):
        parser.error("transport and message size selections must be distinct")
    minimum_size = 8 if args.test == "lat" else 1
    maximum_size = perftest.UDP_IPV4_PAYLOAD_MAX if "udp" in args.transport else perftest.WORKER_LENGTH_MAX
    if not all(minimum_size <= size <= maximum_size for size in args.message_size):
        parser.error(f"--message-size must be in {minimum_size}..{maximum_size} for the selected transports")
    if not (args.tx_netns and args.rx_netns and args.tx_netns != args.rx_netns):
        parser.error("IP transports require distinct --tx-netns and --rx-netns")
    for direction in ROLE_DIRECTIONS.values():
        namespace = getattr(args, f"{direction}_netns")
        if namespace in (".", "..") or "/" in namespace:
            parser.error(f"--{direction}-netns requires the name of an existing network namespace")
        name = getattr(args, f"{direction}_port")
        if name in ("lo", ".", "..") or not name or "/" in name or perftest.BDF.fullmatch(name):
            parser.error(f"--{direction}-port requires a PCI-backed Ethernet netdev name for IP transports")
        address = getattr(args, f"{direction}_address")
        if not address or (address.is_loopback or address.is_unspecified
                           or address.is_multicast or int(address) == 0xffffffff):
            parser.error(f"--{direction}-address requires a unicast non-loopback IPv4 address")
    if args.tx_address == args.rx_address:
        parser.error("IP transports require distinct --tx-address and --rx-address")
    if args.test == "bw" and (not 1 <= args.queues <= 512 or not 1 <= args.seconds < 2**31
                              or not 0 <= args.warmup_seconds < 2**31):
        parser.error("invalid queue count or measurement duration")
    set_paired_defaults(args, parser)
    if args.tx_depth is not None or args.rx_depth is not None:
        if "roce" not in args.transport:
            parser.error("work-request depths require --transport roce")
        if any(depth is not None and not 1 <= depth <= perftest.ROCE_MAX_WR
               for depth in (args.tx_depth, args.rx_depth)):
            parser.error(f"RoCE work-request depths must be in 1..{perftest.ROCE_MAX_WR}")
    return args


def set_paired_defaults(args, parser: argparse.ArgumentParser) -> None:
    for name, default in (("client_port", 19515), ("server_port", 18515),
                          ("control_port", 18500), ("peer_timeout", 60)):
        if getattr(args, name) is None:
            setattr(args, name, default)
    if not all(1 <= p <= 65535 for p in (args.client_port, args.server_port, args.control_port)):
        parser.error("paired ports must be in 1..65535")
    if not 1 <= args.peer_timeout < 2**31 or (args.attempt_timeout is not None and args.attempt_timeout < 1):
        parser.error("paired timeouts must be positive")
    if args.attempt_timeout is None:
        if args.test == "lat":
            # Match the native per-case deadline and allow a second case for a timestamp fallback.
            probes = (args.samples + args.warmup_samples) * args.queues
            case_timeout = max(60, 4 * args.timeout + (probes + 99) // 100)
            run_timeout = 2 * case_timeout
        else:
            run_timeout = args.seconds + args.warmup_seconds
        args.attempt_timeout = run_timeout + 180 + 3 * args.peer_timeout


def launcher_argv(args: argparse.Namespace) -> list[str]:
    if args.perftest:
        path = args.perftest.resolve()
    elif args.build_dir:
        path = args.build_dir.resolve() / "daqiri_perftest"
    else:
        installed = shutil.which("daqiri_perftest")
        built = REPO_ROOT / "build/daqiri_perftest"
        path = built if built.is_file() else Path(installed) if installed else built
    if not path.is_file() or (path.suffix != ".py" and not os.access(path, os.X_OK)):
        raise ValueError(f"cannot run daqiri_perftest at {path}; build DAQIRI or pass --perftest PATH")
    return [sys.executable, str(path)] if path.suffix == ".py" else [str(path.resolve())]


def read_mtu(name: str) -> int:
    mtu = int((SYSFS / "class/net" / name / "mtu").read_text())
    if mtu <= 0:
        raise ValueError(f"invalid MTU {mtu}")
    return mtu


def discover_port_mtus(args: argparse.Namespace) -> dict:
    ports = {}
    for direction in ("tx", "rx"):
        binding = getattr(args, f"{direction}_port")
        try:
            endpoint = perftest.resolve_interface(binding, sysfs=SYSFS, raw=True)
            ports[direction] = {"netdev": endpoint.name, "bdf": endpoint.bdf,
                                "mtu": read_mtu(endpoint.name)}
            if args.hardware_rtt:
                ports[direction]["mac"] = endpoint.mac
        except (OSError, ValueError) as exc:
            ports[direction] = {"error": str(exc)}
    return ports


def link_speed_mbps(netdev: str | None, namespace: str | None = None) -> int | None:
    if netdev:
        try:
            path = SYSFS / "class/net" / netdev / "speed"
            speed = int(read_in_namespace(namespace, "cat", str(path), required=False)
                        if namespace else path.read_text())
        except (OSError, subprocess.SubprocessError, ValueError):
            return None
        if speed > 0:
            return speed
    return None


def netns_command(namespace: str) -> list[str]:
    return ["ip", "netns", "exec", namespace]


def read_in_namespace(namespace: str, *argv: str, required: bool = True) -> str:
    checked = subprocess.run([*netns_command(namespace), *argv], capture_output=True,
                             text=True, timeout=5, check=False)
    if checked.returncode:
        if required:
            raise ValueError(f"{' '.join(argv)} failed: {checked.stderr.strip() or checked.returncode}")
        return ""
    return checked.stdout.strip()


def ethernet_pause(netdev: str, namespace: str | None) -> dict:
    argv = ("ethtool", "-a", netdev)
    if namespace:
        output = read_in_namespace(namespace, *argv)
    else:
        result = subprocess.run(argv, capture_output=True, text=True, timeout=5, check=False)
        if result.returncode:
            raise ValueError(f"ethtool -a failed: {result.stderr.strip() or result.returncode}")
        output = result.stdout
    pause = {}
    for line in output.splitlines():
        key, _, value = line.strip().partition(":")
        if key in ("RX", "TX"):
            pause[key.lower()] = value.strip()
    return pause


def pcie_attachment(netdev: str, namespace: str | None, expected_bdf: str | None) -> str:
    device = SYSFS / "class/net" / netdev / "device"
    if namespace:
        resolved = Path(read_in_namespace(namespace, "readlink", "-e", str(device)))
    else:
        resolved = device.resolve(strict=True)
    ancestors = resolved.relative_to(SYSFS / "devices").parts[:-1]
    root = next((part for part in ancestors if re.fullmatch(r"pci[0-9a-f]{4}:[0-9a-f]{2}", part)), None)
    if not root or not perftest.BDF.fullmatch(resolved.name):
        raise ValueError(f"{resolved} does not identify a device under a PCIe root")
    if resolved.name != expected_bdf:
        raise ValueError(f"PCI device changed from {expected_bdf} to {resolved.name}")
    return root


def require_recipe_link_settings(plan: dict, required: dict, checked: dict) -> None:
    observed = {}
    plan["link_preflight"] = required | {"ports": observed}
    require_distinct = required.get("require_distinct_pcie_attachments", False)
    for direction, port in plan["ports"].items():
        netdev, namespace = port.get("netdev"), port.get("namespace")
        label = f"{direction.upper()} " + (f"{namespace}/" if namespace else "") + (netdev or "port")
        if "error" in port:
            raise ValueError(f"{label}: {port['error']}")
        bdf = port.get("bdf")
        cache_key = (netdev, namespace, bdf, require_distinct)
        if cache_key not in checked:
            observed[direction] = evidence = {"netdev": netdev, "namespace": namespace}
            actual = link_speed_mbps(netdev, namespace)
            evidence["speed_mbps"] = actual
            if (speed := required.get("required_speed_gbps")) and actual != speed * 1000:
                reported = f"{actual / 1000:g} Gbps" if actual is not None else "unavailable"
                raise ValueError(f"{label} link speed is {reported}, expected {speed} Gbps")
            if required.get("require_no_pause"):
                try:
                    pause = ethernet_pause(netdev, namespace)
                except (OSError, subprocess.SubprocessError, ValueError) as exc:
                    raise ValueError(f"{label} could not verify Ethernet pause: {exc}") from exc
                evidence["pause"] = pause
                if pause != {"rx": "off", "tx": "off"}:
                    raise ValueError(f"{label} must report Ethernet RX and TX pause off "
                                     f"(RX {pause.get('rx', 'unavailable')}, TX {pause.get('tx', 'unavailable')})")
            if require_distinct:
                try:
                    evidence["pcie_attachment"] = pcie_attachment(netdev, namespace, bdf)
                except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
                    raise ValueError(f"{label} could not verify PCIe attachment: {exc}") from exc
            checked[cache_key] = evidence
        observed[direction] = checked[cache_key]
    if require_distinct and observed["tx"]["pcie_attachment"] == observed["rx"]["pcie_attachment"]:
        attachment = observed["tx"]["pcie_attachment"]
        raise ValueError(f"TX and RX must use distinct PCIe attachments for bandwidth; both use {attachment}. "
                         "Bind functions on different PCIe roots.")
    if "required_speed_gbps" in required and (adaptive := plan.get("adaptive_no_drop")):
        for direction, evidence in observed.items():
            key = f"{direction}_link_speed_mbps"
            if key in adaptive:
                adaptive[key] = evidence["speed_mbps"]


def read_ip_route(endpoint: dict, peer: str, *selectors: str) -> dict:
    route, = json.loads(read_in_namespace(endpoint["namespace"], "ip", "-j", "-4", "route",
                                          "get", peer, "from", endpoint["address"], *selectors))
    return route


def require_direct_route(endpoint: dict, peer: str, route: dict) -> None:
    name = endpoint["netdev"]
    if route.get("dev") != name or route.get("type", "unicast") != "unicast" or route.get("gateway"):
        raise ValueError(f"expected a direct route to {peer} on {name}, found {route}")


def inspect_ip_port(endpoint: dict, peer: str) -> dict:
    name = endpoint["netdev"]
    address = endpoint["address"]
    namespace = endpoint["namespace"]

    def read(*argv: str, required: bool = True) -> str:
        return read_in_namespace(namespace, *argv, required=required)

    namespace_id = read("readlink", "/proc/self/ns/net")
    bdf = Path(read("readlink", "-e", f"/sys/class/net/{name}/device")).name
    # A family-filtered ip address dump omits link_type on some iproute2 builds.
    link, = json.loads(read("ip", "-j", "address", "show", "dev", name))
    if not perftest.BDF.fullmatch(bdf) or link.get("link_type") != "ether":
        raise ValueError(f"{name} must be a PCI-backed Ethernet interface")
    if not {"UP", "LOWER_UP"}.issubset(link.get("flags", ())):
        raise ValueError(f"{name} must be up with carrier")
    if not any(info.get("family") == "inet" and info.get("local") == address
               for info in link.get("addr_info", ())):
        raise ValueError(f"{address} is not assigned to {name}")
    route = read_ip_route(endpoint, peer)
    require_direct_route(endpoint, peer, route)
    mtu = link["mtu"]
    if type(mtu) is not int or mtu <= 0:
        raise ValueError(f"invalid MTU {mtu} on {name}")
    physical_port = {key: read("cat", f"/sys/class/net/{name}/{key}", required=False)
                     for key in ("phys_switch_id", "phys_port_name")}
    return endpoint | {"namespace_id": namespace_id, "bdf": bdf, "mtu": mtu, "route": route} | physical_port


def discover_ip_ports(endpoints: dict) -> dict:
    ports = {}
    for direction, peer in (("tx", "rx"), ("rx", "tx")):
        endpoint = endpoints[direction]
        try:
            ports[direction] = inspect_ip_port(endpoint, endpoints[peer]["address"])
        except (KeyError, OSError, subprocess.SubprocessError, TypeError, ValueError) as exc:
            ports[direction] = endpoint | {"error": str(exc)}
    return ports


def route_mtus(route: dict) -> list[int]:
    metrics = route.get("metrics", [])
    if isinstance(metrics, dict):
        metrics = [metrics]
    return [entry["mtu"] for entry in (route, *metrics) if type(entry.get("mtu")) is int and entry["mtu"] > 0]


def require_udp_payload(endpoint: dict, size: int, route: dict) -> None:
    mtu = min([endpoint["mtu"], *route_mtus(route)])
    maximum = min(perftest.UDP_IPV4_PAYLOAD_MAX, mtu - UDP_IPV4_OVERHEAD)
    if size > maximum:
        raise ValueError(f"path MTU {mtu} (netdev MTU {endpoint['mtu']}); UDP message size {size} exceeds the "
                         f"unfragmented IPv4 payload limit of {maximum} bytes")


def require_prepared_ip_ports(ports: dict, attempt: dict) -> None:
    for direction, endpoint in ports.items():
        where = f"{direction.upper()} {endpoint['namespace']}/{endpoint['netdev']}"
        if "error" in endpoint:
            raise ValueError(f"{where}: {endpoint['error']}")
        if attempt["transport"] == "udp":
            try:
                require_udp_payload(endpoint, attempt["message_size"], endpoint["route"])
            except ValueError as exc:
                raise ValueError(f"{where}: {exc}") from exc
    if ports["tx"]["namespace_id"] == ports["rx"]["namespace_id"]:
        raise ValueError("TX and RX namespace names refer to the same network namespace")
    if ports["tx"]["bdf"] == ports["rx"]["bdf"]:
        raise ValueError("TX and RX netdevs refer to the same PCI function")
    if all(ports["tx"].get(key) and ports["tx"][key] == ports["rx"].get(key)
           for key in ("phys_switch_id", "phys_port_name")):
        raise ValueError("TX and RX netdevs refer to the same physical port")


def require_socket_routes(directory: Path, attempt: dict, ports: dict, evidence: dict) -> None:
    transport = attempt["transport"]
    if transport == "roce":
        return
    failures = []
    for role, direction in ROLE_DIRECTIONS.items():
        endpoint = ports[direction]
        other = ports["rx" if direction == "tx" else "tx"]
        document = load_document(directory / role / "configuration.yaml")
        if "requested_pacing_gbps" in attempt:
            require_udp_adaptive_config(document["perftest"], attempt, role)
        config = document["daqiri"]["cfg"]
        interfaces = config["interfaces"]
        if len(interfaces) != attempt["queues"]:
            raise ValueError(f"{role} native configuration lacks the expected {attempt['queues']} endpoints")
        evidence[role] = routes = []
        for queue, interface in enumerate(interfaces):
            socket = interface["socket_config"]
            local, sport = socket["local_addr"].removeprefix(f"{transport}://").rsplit(":", 1)
            remote, dport = socket["remote_addr"].removeprefix(f"{transport}://").rsplit(":", 1)
            if local != endpoint["address"] or remote != other["address"]:
                raise ValueError(f"{role} queue {queue} native socket addresses differ from the benchmark endpoints")
            entry = {"queue": queue, "ipproto": transport, "local_addr": socket["local_addr"],
                     "remote_addr": socket["remote_addr"]}
            routes.append(entry)
            try:
                route = read_ip_route(endpoint, remote, "ipproto", transport, "sport", sport, "dport", dport)
                entry["route"] = route
                require_direct_route(endpoint, remote, route)
                if transport == "udp":
                    require_udp_payload(endpoint, attempt["message_size"], route)
            except (AttributeError, OSError, subprocess.SubprocessError, TypeError, ValueError) as exc:
                entry["error"] = str(exc)
                failures.append(f"{role} queue {queue} ({local}:{sport} to {remote}:{dport}): {exc}")
    if failures:
        raise ValueError(failures[0])


def memory_regions(args, engine: str, direction: str, size: int, memory: MemoryChoice,
                   mtu: int | None) -> list[str]:
    override = getattr(args, f"{direction}_mr")
    if override:
        return override
    kind = memory.kind
    if engine == "dpdk" and mtu is not None:
        # DPDK derives its configured MTU from the active queues' buffer capacity.
        size = max(size, min(mtu + DPDK_MTU_OVERHEAD, perftest.RAW_MAX_FRAME_SIZE))
        kind = kind or "huge"
    if kind is None:
        return []

    count = perftest.default_region_buffer_count(engine, args.batch_size)
    if engine == "dpdk" and direction == "tx" and kind == "device":
        header = perftest.UDP_IPV4_HEADER_SIZE
        return [f"huge:{header}:{count}", f"device:{size - header}:{count}:{memory.affinity}"]
    if engine == "ibverbs" and direction == "rx":
        size = max(size, perftest.IBVERBS_DEFAULT_RX_BUFFER_MIN)
    return [f"{kind}:{size}:{count}:{memory.affinity}"]


def option_argv(args, options: tuple[str, ...]) -> list[str]:
    return [field for name in options if (value := getattr(args, name)) is not None
            for field in ("--" + name.replace("_", "-"), str(value))]


def latency_poll_argv(args, core_directions: tuple[str, ...]) -> list[str]:
    if args.test != "lat":
        return []
    options = []
    for direction in ("tx", "rx"):
        poll = getattr(args, f"{direction}_poll")
        if poll is None and direction in core_directions and getattr(args, f"{direction}_cores"):
            poll = "indirect"
        if poll is not None:
            options.extend((f"--{direction}-poll", poll))
    return options


def result_argv(args, command: list[str], directory: Path) -> list[str]:
    argv = command + ["--json", str(directory / "perftest.json")]
    if args.test == "lat":
        argv += ["--samples-csv", str(directory / "samples.csv")]
    return argv


def build_latency_attempt(args) -> dict:
    return {"test": "latency", "samples": args.samples, "warmup_samples": args.warmup_samples}


def build_ip_plan(args, launcher: list[str], output: Path, memory: MemoryChoice) -> dict:
    endpoints = {direction: {"netdev": getattr(args, f"{direction}_port"),
                             "namespace": getattr(args, f"{direction}_netns"),
                             "address": str(getattr(args, f"{direction}_address"))}
                 for direction in ROLE_DIRECTIONS.values()}
    ports = discover_ip_ports(endpoints)
    latency = args.test == "lat"
    timing = LATENCY_OPTIONS if latency else BANDWIDTH_OPTIONS
    common = launcher + [args.test, "--topology", "same-host", "--client-address", endpoints["tx"]["address"],
                         "--server-address", endpoints["rx"]["address"],
                         "--control", f"{endpoints['rx']['address']}:{args.control_port}"]
    common += option_argv(args, ("queues", *timing, "batch_size", "master_core",
                                "client_port", "server_port", "peer_timeout"))
    if args.build_dir:
        common += ["--build-dir", str(args.build_dir.resolve())]

    attempts = []
    for transport, size, repeat in product(args.transport, args.message_size, range(1, args.repeats + 1)):
        name = f"{transport}-{size}B-r{repeat:03}"
        command = common + ["--transport", transport, "--message-size", str(size)]
        regions = {direction: getattr(args, f"{direction}_mr") or [] for direction in ("tx", "rx")}
        for direction, segments in regions.items():
            for region in segments:
                command += [f"--{direction}-mr", region]
        if transport == "roce":
            command += option_argv(args, ("tx_depth", "rx_depth"))
            # Supply placement alone so native sizing still resolves each role's batch and depths.
            if memory.kind and (memory.kind, memory.affinity) != ("host_pinned", 0):
                command += ["--default-roce-memory", f"{memory.kind}:{memory.affinity}"]

        roles = {}
        for role, direction in ROLE_DIRECTIONS.items():
            endpoint = endpoints[direction]
            role_command = netns_command(endpoint["namespace"]) + command + [
                "--role", role, "--interface", endpoint["netdev"],
            ]
            if cores := getattr(args, f"{direction}_app_cores") or args.app_cores:
                role_command += ["--app-cores", cores]
            core_directions = (direction,) if transport == "roce" or direction == "rx" else ()
            if core_directions and (cores := getattr(args, f"{direction}_cores")):
                role_command += [f"--{direction}-cores", cores]
                if not latency and transport == "roce":
                    role_command += [f"--{direction}-poll", "indirect"]
            role_command += latency_poll_argv(args, core_directions)
            roles[role] = {
                "validation_argv": role_command + ["--dry-run"],
                "perftest_argv": result_argv(args, role_command, output / name / role),
            }
        attempt = {
            "attempt": name, "transport": transport, "engine": "ibverbs" if transport == "roce" else "socket",
            "message_size": size, "repetition": repeat, "queues": args.queues,
            "memory_regions": regions, "roles": roles, "timeout_seconds": args.attempt_timeout,
        }
        if latency:
            attempt.update(build_latency_attempt(args))
        if args.adaptive_no_drop:
            attempt.update(requested_measurement_seconds=args.seconds, requested_warmup_seconds=args.warmup_seconds)
            attempt = paced_attempt(attempt, 0, repeat, output)
        attempts.append(attempt)
    adaptive = None
    if args.adaptive_no_drop:
        tx = ports["tx"]
        adaptive = {"repeats": args.repeats, "tx_link_speed_mbps": link_speed_mbps(tx["netdev"], tx["namespace"])}
    return {
        "schema": 1, "test": "latency" if latency else "bandwidth", "transport": "ip", "transports": args.transport,
        "topology": "same-host", "offered_load": "adaptive_no_drop" if adaptive else "unpaced",
        "tx_port": args.tx_port, "rx_port": args.rx_port,
        **{name: getattr(args, name) for name in timing}, "queues": args.queues,
        **({"pacing_target_fraction": PACING_TARGET_FRACTION, "adaptive_no_drop": adaptive} if adaptive else {}),
        "memory": asdict(memory), "endpoints": endpoints, "ports": ports, "attempts": attempts,
    }


def paced_attempt(base: dict, rate: int, repeat: int, output: Path) -> dict:
    end = -3 if "requested_pacing_gbps" in base else -1

    def commands(source: dict, directory: Path) -> dict:
        command = source["validation_argv"][:end] + ["--pacing-gbps", str(rate)]
        return {"validation_argv": command + ["--dry-run"],
                "perftest_argv": command + ["--json", str(directory / "perftest.json")]}

    mode = base["transport"] if "roles" in base else base["engine"]
    size = base.get("packet_size", base.get("message_size"))
    name = f"{mode}-{size}B-{rate}Gbps-r{repeat:03}"
    directory = output / name
    attempt = base | {
        "attempt": name, "repetition": repeat, "requested_pacing_gbps": rate,
        "requested_aggregate_pacing_gbps": rate * benchmark_recipe.active_tx_queues(base),
        **({"pacing_rate_basis": benchmark_recipe.RAW_WIRE_PACING_BASIS} if base["transport"] == "raw" else {}),
    }
    if "roles" in base:
        return attempt | {"roles": {role: commands(source, directory / role)
                                    for role, source in base["roles"].items()}}
    return attempt | commands(base, directory)


def raw_echo_cpus(args) -> tuple[int, dict]:
    """Place the paired direct pollers on distinct CPUs, as a local latency run would."""
    allowed = os.sched_getaffinity(0)
    isolated = allowed & perftest.isolated_cpus()
    overrides = {role: getattr(args, f"{direction}_app_cores")
                 for role, direction in ROLE_DIRECTIONS.items()}
    if args.app_cores and not all(overrides.values()):
        shared = args.app_cores.split(",")
        if len(shared) != 2 * args.queues:
            raise ValueError("--hardware-rtt --app-cores expects server queues followed by client queues")
        overrides["server"] = overrides["server"] or ",".join(shared[:args.queues])
        overrides["client"] = overrides["client"] or ",".join(shared[args.queues:])

    explicit = {role: {int(cpu) for cpu in value.split(",")} if value else set()
                for role, value in overrides.items()}
    if explicit["server"] & explicit["client"]:
        raise ValueError("hardware RTT peers require distinct application CPUs")
    reserved = explicit["server"] | explicit["client"]
    master = args.master_core
    if master is None:
        candidates = allowed - reserved
        master = min(candidates - isolated or candidates, default=None)
    if master not in allowed or master in reserved:
        raise ValueError("hardware RTT requires an allowed master CPU separate from application CPUs")
    available = (sorted(isolated - reserved - {master}) +
                 sorted(allowed - isolated - reserved - {master}))
    for role, value in overrides.items():
        if value is None:
            if len(available) < args.queues:
                raise ValueError("hardware RTT requires a distinct application CPU for each peer queue")
            overrides[role] = ",".join(map(str, available[:args.queues]))
            del available[:args.queues]
    return master, overrides


def build_plan(args, launcher: list[str], output: Path, memory: MemoryChoice) -> dict:
    if args.transport:
        return build_ip_plan(args, launcher, output, memory)
    ports = discover_port_mtus(args)
    latency = args.test == "lat"
    timing = LATENCY_OPTIONS if latency else BANDWIDTH_OPTIONS
    common = launcher + [args.test, "--transport", "raw", "--topology", "same-host"]
    if args.hardware_rtt:
        for direction, evidence in ports.items():
            if "error" in evidence:
                raise ValueError(f"cannot resolve {direction.upper()} port: {evidence['error']}")
        if ports["tx"]["bdf"] == ports["rx"]["bdf"] or ports["tx"]["mac"] == ports["rx"]["mac"]:
            raise ValueError("hardware RTT requires distinct PCI ports and MAC addresses")
        master, app_cores = raw_echo_cpus(args)
        common += ["--hardware-rtt", "--control", f"127.0.0.1:{args.control_port}", "--master-core", str(master)]
        common += option_argv(args, ("client_port", "server_port", "peer_timeout"))
    else:
        common += ["--role", "local", "--client-interface", args.tx_port, "--server-interface", args.rx_port]
        common += option_argv(args, ("master_core", "app_cores", "tx_cores", "rx_cores"))
    common += option_argv(args, ("queues", *timing, "batch_size"))
    if args.gpu_workload:
        common += option_argv(args, ("workload", *perftest.WORKLOAD_OPTIONS))
    if args.bidirectional:
        common.append("--bidirectional")
    common += latency_poll_argv(args, ("tx", "rx"))
    if args.build_dir:
        common += ["--build-dir", str(args.build_dir.resolve())]

    attempts = []
    rates = [0] if args.adaptive_no_drop else (args.pacing_gbps or [None])
    for engine, size, rate, repeat in product(args.engine, args.packet_size, rates,
                                              range(1, args.repeats + 1)):
        command = common + ["--engine", engine, "--packet-size", str(size)]
        name = f"{engine}-{size}B-r{repeat:03}"
        regions = {direction: memory_regions(args, engine, direction, size, memory, port.get("mtu"))
                   for direction, port in ports.items()}
        for direction, segments in regions.items():
            for segment in segments:
                command += [f"--{direction}-mr", segment]
        attempt = {
            "attempt": name, "transport": "raw", "engine": engine, "packet_size": size, "repetition": repeat,
            "queues": args.queues, "memory_regions": regions,
            **({"bidirectional": True} if args.bidirectional else {}),
        }
        if args.hardware_rtt:
            roles = {}
            for role, direction in ROLE_DIRECTIONS.items():
                other = "rx" if direction == "tx" else "tx"
                peer_command = command + ["--role", role, "--interface", ports[direction]["netdev"],
                                          "--peer-mac", ports[other]["mac"], "--app-cores", app_cores[role]]
                roles[role] = {"validation_argv": peer_command + ["--dry-run"],
                               "perftest_argv": result_argv(args, peer_command, output / name / role)}
            attempt.update(hardware_rtt=True, roles=roles, timeout_seconds=args.attempt_timeout)
        else:
            attempt.update(validation_argv=command + ["--dry-run"],
                           perftest_argv=result_argv(args, command, output / name))
        if latency:
            attempt.update(build_latency_attempt(args))
        if args.gpu_workload:
            attempt["workload"] = args.gpu_workload
        if args.adaptive_no_drop:
            attempt.update(requested_measurement_seconds=args.seconds, requested_warmup_seconds=args.warmup_seconds)
        attempts.append(paced_attempt(attempt, rate, repeat, output) if rate is not None else attempt)
    adaptive = None
    if args.adaptive_no_drop:
        adaptive = {"repeats": args.repeats, "tx_link_speed_mbps": link_speed_mbps(ports["tx"].get("netdev"))}
        if args.bidirectional:
            adaptive["rx_link_speed_mbps"] = link_speed_mbps(ports["rx"].get("netdev"))
    return {
        "schema": 1, "test": "latency" if latency else "bandwidth", "transport": "raw", "topology": "same-host",
        "offered_load": "adaptive_no_drop" if adaptive else "pacing_sweep" if args.pacing_gbps else "unpaced",
        "tx_port": args.tx_port, "rx_port": args.rx_port,
        **{name: getattr(args, name) for name in timing}, "queues": args.queues,
        **({"bidirectional": True} if args.bidirectional else {}),
        **({"hardware_rtt": True} if args.hardware_rtt else {}),
        **({"workload": args.gpu_workload} if args.gpu_workload else {}),
        **({"pacing_gbps": args.pacing_gbps} if args.pacing_gbps else {}),
        **({"pacing_target_fraction": PACING_TARGET_FRACTION} if adaptive or args.pacing_gbps else {}),
        **({"adaptive_no_drop": adaptive} if adaptive else {}),
        "memory": asdict(memory), "ports": ports, "attempts": attempts,
    }


def json_text(value) -> str:
    return json.dumps(value, indent=2, allow_nan=False) + "\n"


def dry_run(plan: dict, output: Path) -> int:
    if plan.get("adaptive_no_drop"):
        examples = [paced_attempt(attempt, 1, 1, output)
                    for attempt in plan["attempts"] if attempt["repetition"] == 1]
        plan = plan | {"attempts": plan["attempts"] + examples,
                       "dry_run_pacing_example_gbps": 1,
                       "dry_run_note": "Live positive pacing rates are selected from measured results at runtime."}
    print(json_text(plan), end="", flush=True)
    failed = False
    for attempt in plan["attempts"]:
        if "roles" in attempt:
            with tempfile.TemporaryDirectory(prefix="daqiri-harness-") as path:
                directory = Path(path)
                validated = True
                if not attempt.get("hardware_rtt"):
                    try:
                        require_prepared_ip_ports(plan["ports"], attempt)
                    except ValueError as exc:
                        failed = True
                        print(f"{attempt['attempt']}: IP preflight failed: {exc}", file=sys.stderr)
                        continue
                for role, commands in attempt["roles"].items():
                    role_dir = directory / role
                    role_dir.mkdir()
                    print(f"\n# {attempt['attempt']} {role} validated YAML", flush=True)
                    code, error = validate_ip_role(role, commands, role_dir)
                    print((role_dir / "validation.stderr.log").read_text(encoding="utf-8", errors="replace"),
                          end="", file=sys.stderr)
                    config = role_dir / ("configuration.yaml" if error is None else "validation.stdout.log")
                    print(config.read_text(encoding="utf-8", errors="replace"), end="")
                    if code or error:
                        validated = False
                        print(f"{attempt['attempt']} {role}: {error}", file=sys.stderr)
                if validated:
                    try:
                        require_paired_configuration(directory, attempt, plan, plan["ports"], {})
                    except (KeyError, OSError, TypeError, ValueError) as exc:
                        validated = False
                        print(f"{attempt['attempt']}: preflight failed: {exc}", file=sys.stderr)
                failed |= not validated
            continue
        print(f"\n# {attempt['attempt']} validated YAML", flush=True)
        try:
            check = subprocess.run(attempt["validation_argv"], capture_output=True, check=False,
                                   encoding="utf-8", errors="replace")
            print(check.stderr, end="", file=sys.stderr)
            print(check.stdout, end="")
            if check.returncode or not check.stdout.strip():
                failed = True
                detail = f"exit {check.returncode}" if check.returncode else "no resolved YAML"
                print(f"{attempt['attempt']}: validation failed ({detail})", file=sys.stderr)
        except OSError as exc:
            failed = True
            print(f"{attempt['attempt']}: cannot start validation: {exc}", file=sys.stderr)
    return int(failed)


def require_adaptive_duration(settings: dict, measurements: list[dict], attempt: dict) -> None:
    for key, expected in (("seconds", attempt["requested_measurement_seconds"]),
                          ("warmup_seconds", attempt["requested_warmup_seconds"])):
        value = settings.get(key)
        if type(value) is not int or value != expected:
            raise ValueError(f"perftest JSON does not match this attempt's requested {key}")
    # The worker reports the fixed phase duration, which perftest converts from nanoseconds.
    expected = attempt["requested_measurement_seconds"]
    if any(type(lane.get("seconds")) not in (int, float) or lane["seconds"] != expected for lane in measurements):
        raise ValueError("perftest JSON lane measurement duration does not match this attempt's requested seconds")


def require_requested_pacing(rate, attempt: dict) -> None:
    if type(rate) is not int or rate != attempt["requested_pacing_gbps"]:
        raise ValueError("perftest does not match this attempt's requested pacing rate")


def require_udp_adaptive_config(config: dict, attempt: dict, role: str) -> None:
    require_requested_pacing(config.get("udp_pacing_gbps", 0), attempt)
    if ((config.get("test"), config.get("transport"), config.get("role")) != ("bw", "udp", role)
            or config.get("bidirectional") is not False or config.get("udp_aligned_phase") is not True
            or type(config.get("size")) is not int or config["size"] != attempt["message_size"]
            or len(config["lanes"]) != attempt["queues"]
            or any(lane.get("role") != role or type(lane.get("queue")) is not int or lane["queue"] != queue
                   for queue, lane in enumerate(config["lanes"]))):
        raise ValueError(f"{role} native configuration does not match this attempt's UDP bandwidth settings")
    require_adaptive_duration(config, [], attempt)


def summarize_raw_report(report: dict, attempt: dict, *, succeeded: bool = True) -> dict:
    case, = report["cases"]
    if (report["engine"] != attempt["engine"] or report["role"] != "local"
            or case["size_kind"] != "packet" or case["frame_size"] != attempt["packet_size"]):
        raise ValueError("perftest JSON does not match this engine, role and packet size")
    if attempt.get("test") == "latency":
        require_latency_settings(report["settings"], attempt)
        return summarize_latency(case, attempt)
    settings = report.get("settings", {})
    if settings.get("workload") != attempt.get("workload"):
        raise ValueError("perftest JSON does not match this attempt's GPU workload settings")
    if attempt.get("bidirectional"):
        queues = settings.get("queues")
        rate = settings.get("requested_pacing_gbps", 0)
        paced = "requested_pacing_gbps" in attempt
        if paced:
            require_requested_pacing(settings.get("requested_pacing_gbps"), attempt)
        if ((settings.get("test"), settings.get("transport"), settings.get("topology")) != ("bw", "raw", "same-host")
                or settings.get("bidirectional") is not True or (not paced and (type(rate) is not int or rate != 0))
                or type(queues) is not int or queues != attempt["queues"]):
            raise ValueError("perftest JSON does not match this attempt's bidirectional bandwidth settings")
        if "requested_measurement_seconds" in attempt:
            require_adaptive_duration(settings, case["measurements"], attempt)
        return summarize_bidirectional(case, attempt, assess_pacing=paced and succeeded)
    if settings.get("bidirectional", False) is not False:
        raise ValueError("perftest JSON does not match this attempt's unidirectional bandwidth settings")
    if "requested_pacing_gbps" not in attempt:
        return summarize_measurements(case, attempt)
    require_requested_pacing(settings.get("requested_pacing_gbps"), attempt)
    queues = settings.get("queues")
    if ((settings.get("test"), settings.get("transport"), settings.get("topology")) != ("bw", "raw", "same-host")
            or settings.get("bidirectional") is not False or type(queues) is not int or queues != attempt["queues"]):
        raise ValueError("perftest JSON does not match this attempt's raw bandwidth settings")
    if "requested_measurement_seconds" in attempt:
        require_adaptive_duration(settings, case["measurements"], attempt)
    return summarize_measurements(case, attempt, assess_pacing=succeeded)


def report_versions(case: dict) -> str:
    return ", ".join(dict.fromkeys(peer["daqiri_version"] for peer in case["participants"]))


def require_latency_settings(settings: dict, attempt: dict) -> None:
    if (settings["test"] != "lat" or settings["bidirectional"] is not False
            or settings.get("hardware_rtt", False) is not attempt.get("hardware_rtt", False)
            or any(settings[key] != attempt[key] for key in ("transport", "queues", "samples", "warmup_samples"))):
        raise ValueError("perftest JSON does not match this attempt's latency settings")


def latency_distribution(lane: dict, clock: str, maximum: int) -> dict:
    distribution = lane[clock]
    count = distribution["samples"]
    minimum = 1 if clock == "software" else 0
    if type(count) is not int or not minimum <= count <= maximum:
        raise ValueError(f"perftest JSON has an invalid {clock} sample count")
    method = lane[f"{clock}_method"]
    if (count and (not isinstance(method, str) or not method.strip())) or (not count and method is not None):
        raise ValueError(f"perftest JSON has an invalid {clock} latency method")
    row = {f"{clock}_method": method, f"{clock}_samples": count}
    if count:
        values = [distribution[key] for key in LATENCY_STATISTICS]
        if (not all(type(value) in (int, float) and math.isfinite(value) for value in values)
                or values != sorted(values) or (clock == "software" and values[0] < 0)):
            raise ValueError(f"perftest JSON has invalid {clock} latency statistics")
        row.update({f"{clock}_{metric}": value for metric, value in zip(LATENCY_STATISTICS, values)})
    return row


def summarize_latency(case: dict, attempt: dict) -> dict:
    lanes = case["measurements"]
    if (any(type(lane["queue"]) is not int or lane["direction"] != "client->server" for lane in lanes)
            or sorted(lane["queue"] for lane in lanes) != list(range(attempt["queues"]))):
        raise ValueError("perftest JSON has unexpected directions or missing or duplicate latency queues")
    rows = []
    for lane in sorted(lanes, key=lambda entry: entry["queue"]):
        timeouts = lane["timeouts"]
        if type(timeouts) is not int or not 0 <= timeouts < attempt["samples"]:
            raise ValueError("perftest JSON has an invalid latency timeout count")
        received = attempt["samples"] - timeouts
        software = latency_distribution(lane, "software", received)
        if software["software_samples"] != received:
            raise ValueError("perftest JSON latency samples and timeouts do not account for all measured probes")
        hardware = latency_distribution(lane, "hardware", received)
        if attempt.get("hardware_rtt") and (
            software["software_method"] != "application_rtt"
            or hardware["hardware_method"] != "reply_rx_hw_minus_request_tx_cqe"
            or hardware["hardware_samples"] != received
        ):
            raise ValueError("native hardware echo measurements are unavailable or incomplete")
        rows.append({"direction": lane["direction"], "queue": lane["queue"], "timeouts": timeouts,
                     **software, **hardware})
    return {"daqiri_version": report_versions(case), "path": "wire path unverified",
            "wire_evidence": "unverified", "latency": rows}


def summarize_workload(lanes: list[dict], workload: dict, payload_bytes: int) -> dict:
    window = workload["window_packets"]
    input_bytes = perftest.workload_input_bytes(workload, payload_bytes)
    totals = {metric: 0 for metric in WORKLOAD_METRICS}
    for lane in lanes:
        stats = lane.get("workload", {})
        if any(type(stats.get(metric)) is not int or stats[metric] < 0 for metric in WORKLOAD_METRICS):
            raise ValueError("perftest JSON has missing or invalid GPU workload counts")
        windows, partial = stats["windows"], stats["partial_packets"]
        if (not windows or partial >= window or windows * window + partial != lane["packets"]
                or stats["payload_bytes"] != windows * window * payload_bytes
                or stats["input_bytes"] != windows * input_bytes):
            raise ValueError("perftest JSON has inconsistent GPU workload windows, bytes or packet counts")
        for metric in totals:
            totals[metric] += stats[metric]
    return {f"rx_workload_{metric}": value for metric, value in totals.items()}


def summarize_no_drop(row: dict, lanes: dict, attempt: dict) -> dict:
    reasons = set()
    for tx, rx in zip(lanes["tx"], lanes["rx"]):
        for measurement in (tx, rx):
            if any(type(measurement[key]) is not int or measurement[key] < 0
                   for key in ("packets", "drain_packets", "errors")):
                raise ValueError("perftest JSON has invalid per-queue packet, drain or error counts")
        if not tx["packets"] or not rx["packets"]:
            reasons.add("no_queue_traffic")
        delivered = rx["packets"] + rx["drain_packets"]
        if tx["packets"] > delivered:
            reasons.add("packet_loss")
        elif tx["packets"] < delivered:
            reasons.add("excess_rx_packets")
        if tx["errors"] or rx["errors"]:
            reasons.add("application_errors")

    # PHY deltas also include warmup and background traffic. Require enough packets to
    # corroborate the timed application counts without equating the two observation windows.
    phy_indicators = [row.get(f"{direction}_{metric}") for direction in ("tx", "rx")
                      for metric in ("phy_packets_delta", "phy_median_gbps")]
    if row["path"] == "local kernel path":
        wire_evidence = "local_route"
    elif all(value is not None and value > 0 for value in phy_indicators):
        wire_evidence = (
            "directional_phy_samples"
            if (row["tx_phy_packets_delta"] >= row["tx_packets"]
                and row["rx_phy_packets_delta"] >= row["rx_packets"] + row["rx_drain_packets"])
            else "insufficient_directional_phy"
        )
    elif 0 in phy_indicators:
        wire_evidence = "flat_or_incomplete_phy"
    else:
        wire_evidence = "unverified"

    target = benchmark_recipe.pacing_target_gbps(attempt, PACING_TARGET_FRACTION)
    measured = benchmark_recipe.tx_pacing_gbps(attempt, row)
    if target == 0:
        rate_status = "unpaced"
    elif target is None or measured is None:
        rate_status = "missing_tx_payload_rate" if attempt.get("transport") == "udp" else "missing_tx_phy_rate"
    else:
        rate_status = "reached" if measured >= target else "under_target"
    return {
        "loss_status": "not_loss_free" if reasons else "loss_free",
        "loss_reasons": "|".join(sorted(reasons)),
        "wire_evidence": wire_evidence,
        "path": ("physical path verified by directional PHY samples" if wire_evidence == "directional_phy_samples"
                 else "local kernel path" if wire_evidence == "local_route" else "wire path unverified"),
        "rate_status": rate_status,
    }


def summarize_measurements(case: dict, attempt: dict, *, assess_pacing: bool = False,
                           flow: str = "client->server") -> dict:
    row = {"path": case["path"], "daqiri_version": report_versions(case)}
    intervals = {}
    lanes_by_direction = {}
    udp_pacing = assess_pacing and attempt.get("transport") == "udp"
    if assess_pacing and len(case["measurements"]) != 2 * benchmark_recipe.active_tx_queues(attempt):
        raise ValueError("perftest JSON has an unexpected number of bandwidth measurements")
    for direction, role, kind in zip(("tx", "rx"), flow.split("->"), ("submitted", "received"), strict=True):
        lanes = [lane for lane in case["measurements"] if lane["kind"] == kind
                 and lane["direction"] == flow]
        if sorted(lane["queue"] for lane in lanes) != list(range(attempt["queues"])):
            raise ValueError(f"perftest JSON has missing or duplicate {direction.upper()} measurement queues")
        if assess_pacing:
            if any(type(lane["queue"]) is not int for lane in lanes):
                raise ValueError(f"perftest JSON has invalid {direction.upper()} measurement queues")
            lanes_by_direction[direction] = sorted(lanes, key=lambda lane: lane["queue"])
        seconds, = {lane["seconds"] for lane in lanes}
        if not math.isfinite(seconds) or seconds <= 0:
            raise ValueError("perftest JSON has an invalid measurement interval")
        intervals[direction] = seconds
        for metric in APPLICATION_METRICS:
            value = sum(lane[metric] for lane in lanes)
            if not math.isfinite(value) or value < 0:
                raise ValueError(f"perftest JSON has an invalid {direction.upper()} {metric} total")
            row[f"{direction}_{metric}"] = value
        if udp_pacing:
            for lane in lanes:
                for count, size in (("packets", "bytes"), ("drain_packets", "drain_bytes")):
                    if (type(lane[count]) is not int or lane[count] < 0 or type(lane[size]) is not int
                            or lane[size] != lane[count] * attempt["message_size"]):
                        raise ValueError(f"perftest JSON has inconsistent UDP {direction.upper()} counts or bytes")
                expected = lane["bytes"] * 8 / (seconds * 1e9)
                if type(lane["gbps"]) not in (int, float) or not math.isclose(lane["gbps"], expected):
                    raise ValueError(f"perftest JSON has an inconsistent UDP {direction.upper()} payload rate")
            if direction == "tx":
                row["tx_min_queue_payload_gbps"] = min(lane["gbps"] for lane in lanes)
        if direction == "rx" and (workload := attempt.get("workload")):
            payload = attempt["packet_size"] - perftest.UDP_IPV4_HEADER_SIZE
            row.update(summarize_workload(lanes, workload, payload))

        counter = next((entry for entry in case["counters"] if role in entry["endpoint_roles"]), {})
        delta = counter.get("phy_packet_delta", {}).get(f"{direction}_packets_phy")
        if delta is not None and (type(delta) is not int or delta < 0):
            raise ValueError(f"perftest JSON has an invalid {direction.upper()} PHY packet delta")
        row[f"{direction}_phy_packets_delta"] = delta
        rates = counter.get("stable_gbps_samples", {}).get(f"{direction}_bytes_phy", [])
        row[f"{direction}_phy_samples"] = len(rates)
        if rates:
            if not all(type(rate) in (int, float) and math.isfinite(rate) and rate >= 0 for rate in rates):
                raise ValueError(f"perftest JSON has invalid {direction.upper()} PHY rate samples")
            row[f"{direction}_phy_median_gbps"] = statistics.median(rates)
    if "roles" in attempt:
        row.update({f"{direction}_measurement_seconds": seconds for direction, seconds in intervals.items()})
    if intervals["tx"] == intervals["rx"]:
        row["measurement_seconds"] = intervals["tx"]
    elif "roles" not in attempt:
        raise ValueError("perftest JSON has differing local measurement intervals")
    if assess_pacing:
        row.update(summarize_no_drop(row, lanes_by_direction, attempt))
    return row


def summarize_bidirectional(case: dict, attempt: dict, *, assess_pacing: bool = False) -> dict:
    measurements = case["measurements"]
    if (len(measurements) != 4 * attempt["queues"]
            or any(type(lane["queue"]) is not int for lane in measurements)):
        raise ValueError("perftest JSON has invalid bidirectional measurement lanes")

    # Each endpoint must contribute at most one independent port counter group.
    roles = set()
    interfaces = set()
    for counter in case["counters"]:
        role, = counter["endpoint_roles"]
        interface = counter["interface"]
        if (role not in ("client", "server") or role in roles
                or not isinstance(interface, str) or not interface or interface in interfaces):
            raise ValueError("perftest JSON has invalid bidirectional PHY counter groups")
        roles.add(role)
        interfaces.add(interface)

    per_port = attempt
    if assess_pacing:
        per_port = attempt | {"requested_aggregate_pacing_gbps": attempt["requested_pacing_gbps"] * attempt["queues"]}
    flows = {flow: summarize_measurements(case, per_port, flow=flow, assess_pacing=assess_pacing)
             for flow in benchmark_recipe.BIDIRECTIONAL_FLOWS}
    elapsed, = {row["measurement_seconds"] for row in flows.values()}
    verified_path = "physical path verified by directional PHY counters"
    for row in flows.values():
        tx_delta = row.get("tx_phy_packets_delta") or 0
        rx_delta = row.get("rx_phy_packets_delta") or 0
        app_packets = max(row["tx_packets"], row["rx_packets"] + row["rx_drain_packets"])
        verified = (
            tx_delta == rx_delta > 0 and tx_delta >= app_packets
            and all((row.get(f"{direction}_phy_median_gbps") or 0) > 0 for direction in ("tx", "rx"))
        )
        row["path"] = verified_path if verified else "wire path unverified"
        row["wire_evidence"] = "directional_phy_samples" if verified else "unverified"

    row = {"daqiri_version": report_versions(case), "measurement_seconds": elapsed, "directions": flows}
    verified = case["path"] == verified_path and all(map(benchmark_recipe.wire_verified, flows.values()))
    row["path"] = verified_path if verified else "wire path unverified"
    row["wire_evidence"] = "directional_phy_samples" if verified else "unverified"
    for direction in ("tx", "rx"):
        for metric in (*APPLICATION_METRICS, *PHY_METRICS):
            key = f"{direction}_{metric}"
            values = [side.get(key) for side in flows.values()]
            if all(value is not None for value in values):
                row[key] = min(values) if metric == "phy_samples" else sum(values)
    if assess_pacing:
        reasons = {reason for side in flows.values() for reason in side["loss_reasons"].split("|") if reason}
        rate_statuses = {side["rate_status"] for side in flows.values()}
        row.update(
            loss_status="not_loss_free" if reasons else "loss_free",
            loss_reasons="|".join(sorted(reasons)),
            rate_status=("missing_tx_phy_rate" if "missing_tx_phy_rate" in rate_statuses
                         else "under_target" if "under_target" in rate_statuses else rate_statuses.pop()),
        )
    return row


def summarize_paired_reports(directory: Path, attempt: dict, ports: dict, *, succeeded: bool = True) -> dict:
    raw_echo = attempt.get("hardware_rtt", False)
    size_kind, size_key = ("packet", "frame_size") if raw_echo else ("message", "size")
    size = attempt["packet_size" if raw_echo else "message_size"]
    cases = {}
    settings = {}
    for role, direction in ROLE_DIRECTIONS.items():
        if "requested_pacing_gbps" in attempt:
            report = benchmark_recipe.read_bundle_json(directory.resolve(), role, "perftest.json")
        else:
            report = json.loads((directory / role / "perftest.json").read_text(encoding="utf-8"))
        case, = report["cases"]
        if (report["engine"] != attempt["engine"] or report["role"] != role
                or report["settings"]["transport"] != attempt["transport"]
                or case["size_kind"] != size_kind or case[size_key] != size):
            raise ValueError(f"{role} perftest JSON does not match this engine, role, transport and {size_kind} size")
        if raw_echo and report["settings"]["topology"] != "same-host":
            raise ValueError(f"{role} perftest JSON does not match the hardware echo topology")
        if attempt.get("test") == "latency":
            require_latency_settings(report["settings"], attempt)
        if sorted(peer["role"] for peer in case["participants"]) != ["client", "server"]:
            raise ValueError(f"{role} perftest JSON has missing or duplicate participants")
        if not any(peer["role"] == role and peer["interfaces"][role] == ports[direction]["netdev"]
                   for peer in case["participants"]):
            raise ValueError(f"{role} perftest JSON does not identify the intended netdev")
        cases[role] = case
        settings[role] = report["settings"]

    server, client = cases["server"], cases["client"]
    if settings["server"] != settings["client"] or server["path"] != client["path"]:
        raise ValueError("perftest reports disagree on peer settings or the path")
    for key in ("measurements", "counters", "participants"):
        if sorted(json.dumps(item, sort_keys=True) for item in server[key]) != sorted(
                json.dumps(item, sort_keys=True) for item in client[key]):
            raise ValueError(f"perftest reports disagree on {key}")
    if attempt.get("test") == "latency":
        return summarize_latency(server, attempt)
    if "requested_pacing_gbps" in attempt:
        require_requested_pacing(settings["server"].get("requested_pacing_gbps"), attempt)
        configured = settings["server"]
        if ((configured.get("test"), configured.get("transport"), configured.get("topology"))
                != ("bw", "udp", "same-host") or configured.get("bidirectional") is not False
                or configured.get("udp_aligned_phase") is not True
                or type(configured.get("queues")) is not int or configured["queues"] != attempt["queues"]):
            raise ValueError("perftest JSON does not match this attempt's UDP bandwidth settings")
        require_adaptive_duration(configured, server["measurements"], attempt)
        for peer in server["participants"]:
            require_udp_adaptive_config(peer["configuration"]["perftest"], attempt, peer["role"])
        perftest.require_aligned_udp_windows(server["participants"], attempt["requested_measurement_seconds"])
        if succeeded:
            return summarize_measurements(server, attempt, assess_pacing=True)
    row = summarize_measurements(server, attempt)
    packet_deltas = [row[f"{direction}_phy_packets_delta"] for direction in ROLE_DIRECTIONS.values()]
    rates = [row.get(f"{direction}_phy_median_gbps") for direction in ROLE_DIRECTIONS.values()]
    byte_deltas = []
    for role, direction in ROLE_DIRECTIONS.items():
        counter = next((entry for entry in server["counters"] if role in entry["endpoint_roles"]), {})
        physical_bytes = counter.get("phy_byte_delta")
        byte_deltas.append(physical_bytes.get(f"{direction}_bytes_phy") if isinstance(physical_bytes, dict) else None)
    # The PHY snapshots enclose the worker run. Delivered payload is a lower bound
    # on both ends: TCP can coalesce messages and the sender can still have queued bytes.
    delivered_bytes = row["rx_bytes"] + row["rx_drain_bytes"]
    if server["path"] == "local kernel path":
        row["wire_evidence"] = "local_route"
    elif 0 in packet_deltas or 0 in rates or 0 in byte_deltas:
        row["wire_evidence"] = "flat_or_incomplete_phy"
    elif (all(delta is not None and delta > 0 for delta in packet_deltas)
          and all(rate is not None and rate > 0 for rate in rates)
          and all(type(delta) is int and delta > 0 for delta in byte_deltas)):
        row["wire_evidence"] = ("directional_phy_samples" if 0 < delivered_bytes <= min(byte_deltas)
                                else "insufficient_directional_phy")
    else:
        row["wire_evidence"] = "unverified"
    row["path"] = ("physical path verified by directional PHY samples"
                   if row["wire_evidence"] == "directional_phy_samples" else
                   "local kernel path" if row["wire_evidence"] == "local_route" else "wire path unverified")
    return row


def zero_rx_diagnostic(directory: Path, queues: int) -> str | None:
    stderr = benchmark_recipe.bundle_path(directory.resolve(), "stderr.log")
    lines = stderr.read_text(encoding="utf-8", errors="replace").strip().splitlines()
    if lines:
        match = re.fullmatch(r"daqiri_perftest: zero received traffic in (client->server|server->client) queue (\d+)",
                             lines[-1])
        if match and int(match[2]) < queues:
            return f"{match[1]} queue {match[2]}"
    return None


def verify_adaptive_attempt(directory: Path, attempt: dict, ports: dict, row: dict) -> str | None:
    try:
        if row.get("zero_rx_queue"):
            if (benchmark_recipe.zero_rx_failure(row) and not os.path.lexists(directory / "perftest.json")
                    and zero_rx_diagnostic(directory, attempt["queues"]) == row["zero_rx_queue"]):
                return None
            return "evidence mismatch"
        if attempt["transport"] == "raw":
            report = benchmark_recipe.read_bundle_json(directory.resolve(), "perftest.json")
            metrics = summarize_raw_report(report, attempt)
        else:
            metrics = summarize_paired_reports(directory, attempt, ports)
        recorded = {key: row[key] for key in metrics if key in row}
        if json_text(metrics) == json_text(recorded):
            return None
    except OSError:
        return "evidence unavailable"
    except (AttributeError, KeyError, OverflowError, TypeError, ValueError):
        pass
    return "evidence mismatch"


def run_logged(argv: list[str], stdout: Path, stderr: Path) -> int:
    result = supervise_commands({"raw": argv}, {"raw": (stdout, stderr)}, "raw command")
    if result.interrupted:
        raise KeyboardInterrupt
    if (code := result.codes["raw"]) is None:
        raise OSError(result.error or "raw command did not return an exit status")
    return code


@dataclass
class PeerStatuses:
    codes: dict[str, int | None]
    error: str | None
    interrupted: bool


def peer_exit_code(proc: subprocess.Popen) -> int | None:
    # Keep the leader's PID reserved until all signaling of its group has finished.
    result = os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
    if result is None:
        return None
    return result.si_status if result.si_code == os.CLD_EXITED else -result.si_status


def signal_peer(proc: subprocess.Popen, sig: int) -> None:
    try:
        os.killpg(proc.pid, sig)
    except ProcessLookupError:
        pass


def run_ip_commands(commands: dict, directory: Path, prefix: str, timeout: int) -> PeerStatuses:
    log_prefix = "" if prefix == "perftest" else "validation."
    logs = {role: (directory / role / f"{log_prefix}stdout.log", directory / role / f"{log_prefix}stderr.log")
            for role in commands}
    # Start the server first. The native client retries the control handshake.
    return supervise_commands(commands, logs, prefix, timeout)


def supervise_commands(commands: dict, logs: dict, prefix: str, timeout: int | None = None) -> PeerStatuses:
    processes = {}
    codes = dict.fromkeys(commands)
    error = None
    interrupted = False
    deadline = time.monotonic() + timeout if timeout is not None else None

    def request_stop(_sig, _frame):
        nonlocal interrupted
        interrupted = True

    with contextlib.ExitStack() as handlers:
        # Defer interrupts until the new session leader is registered for cleanup.
        for sig in (signal.SIGINT, signal.SIGTERM):
            handlers.callback(signal.signal, sig, signal.signal(sig, request_stop))
        try:
            for role, argv in commands.items():
                if interrupted:
                    break
                stdout, stderr = logs[role]
                with stdout.open("wb") as out, stderr.open("wb") as err:
                    processes[role] = subprocess.Popen(argv, stdout=out, stderr=err, start_new_session=True)
            while not interrupted and (deadline is None or time.monotonic() < deadline):
                codes.update({role: peer_exit_code(proc) for role, proc in processes.items()})
                if failures := [f"{role} exited {code}" for role, code in codes.items() if code]:
                    error = f"{prefix} failed ({', '.join(failures)})"
                    break
                if all(code is not None for code in codes.values()):
                    break
                time.sleep(0.05)
            else:
                error = f"{prefix} timed out after {timeout} seconds"
        except OSError as exc:
            error = f"cannot start or supervise {role} {prefix}: {exc}"
        finally:
            try:
                for proc in processes.values():
                    signal_peer(proc, signal.SIGTERM)
                grace = time.monotonic() + 2
                while time.monotonic() < grace and any(peer_exit_code(proc) is None for proc in processes.values()):
                    time.sleep(0.05)
            finally:
                # Stop remaining descendants even when their launcher has already exited.
                for proc in processes.values():
                    signal_peer(proc, signal.SIGKILL)
                for role, proc in processes.items():
                    try:
                        codes[role] = proc.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        error = f"{error + '; ' if error else ''}could not reap {role} {prefix} process"
    if interrupted:
        error = "interrupted"
    return PeerStatuses(codes, error, interrupted)


def validate_ip_role(role: str, commands: dict, directory: Path) -> tuple[int | None, str | None]:
    result = run_ip_commands({role: commands["validation_argv"]}, directory.parent,
                             "validation", IP_VALIDATION_TIMEOUT)
    if result.interrupted:
        raise KeyboardInterrupt
    output = directory / "validation.stdout.log"
    if result.error:
        return result.codes[role], result.error
    if not output.read_bytes().strip():
        return result.codes[role], "native validation produced no resolved YAML"
    output.rename(directory / "configuration.yaml")
    return result.codes[role], None


def require_prepared_mtu(configuration: Path, attempt: dict, tx_port: str, rx_port: str,
                         *, local_role: str | None = None) -> None:
    config = load_document(configuration)["daqiri"]["cfg"]
    interfaces = {entry["name"]: entry for entry in config["interfaces"]}
    buffer_sizes = {region["name"]: region["buf_size"] for region in config["memory_regions"]}
    checks = (("client", "tx", tx_port), ("server", "rx", rx_port))
    if attempt.get("bidirectional") or local_role is not None:
        checks += (("client", "rx", tx_port), ("server", "tx", rx_port))
    for role, direction, binding in checks:
        if local_role is not None and role != local_role:
            continue
        endpoint = perftest.resolve_interface(binding, sysfs=SYSFS, raw=True)
        interface = interfaces[role]
        if interface["address"] != endpoint.bdf:
            raise ValueError(f"{direction.upper()} port {binding} changed since native validation")

        frame = attempt["packet_size"]
        queue_frame = max(sum(buffer_sizes[name] for name in queue["memory_regions"])
                          for queue in interface[direction]["queues"])
        required_frames = {endpoint.name: (frame, f"the {frame}-byte Ethernet frame")}
        if attempt["engine"] == "ibverbs":
            # The raw ibverbs engine may raise MTU for queue storage above a
            # standard Ethernet frame. Perftest's IPv4/UDP flows have no transforms.
            if queue_frame > STANDARD_ETHERNET_MTU + ETHERNET_HEADER_SIZE:
                # The engine can use the first netdev it finds for this PCI
                # function when raising MTU.
                aliases = (SYSFS / "class/net" / endpoint.name / "device/net").glob("*")
                for name in {endpoint.name, *(path.name for path in aliases)}:
                    if queue_frame > required_frames.get(name, (0, ""))[0]:
                        required_frames[name] = (queue_frame, f"the {queue_frame}-byte queue memory layout")

        for name, (frame, purpose) in sorted(required_frames.items()):
            required_mtu = frame - ETHERNET_HEADER_SIZE
            try:
                mtu = read_mtu(name)
            except (OSError, ValueError) as exc:
                raise ValueError(f"cannot read {direction.upper()} netdev {name} MTU: {exc}") from exc
            if mtu < required_mtu:
                raise ValueError(f"{direction.upper()} netdev {name} has MTU {mtu}, "
                                 f"requires at least {required_mtu} for {purpose}")
            if attempt["engine"] == "dpdk":
                # Mirror the queue sizing clamp in the native DPDK engine.
                if not DPDK_MIN_MTU <= mtu <= DPDK_MAX_MTU:
                    raise ValueError(f"{direction.upper()} netdev {name} has MTU {mtu}. "
                                     f"DPDK can preserve MTUs between {DPDK_MIN_MTU} and "
                                     f"{DPDK_MAX_MTU}")
                dpdk_mtu = max(DPDK_MIN_MTU, min(queue_frame, perftest.RAW_MAX_FRAME_SIZE)
                               - DPDK_MTU_OVERHEAD)
                if dpdk_mtu != mtu:
                    raise ValueError(f"{direction.upper()} netdev {name} has MTU {mtu}, "
                                     f"but the {queue_frame}-byte DPDK queue capacity would set "
                                     f"MTU {dpdk_mtu}. Use default regions or size this direction's "
                                     f"regions to {mtu + DPDK_MTU_OVERHEAD} bytes total")


def run_attempt(attempt: dict, directory: Path, tx_port: str, rx_port: str) -> dict:
    directory.mkdir()
    metadata = directory / "attempt.json"
    metadata.write_text(json_text(attempt | {"status": "started"}), encoding="utf-8")
    row = {key: attempt[key] for key in ("attempt", "transport", "engine", "packet_size", "repetition", "queues")}
    row.update({key: attempt[key] for key in PACING_REQUEST_COLUMNS if key in attempt})
    if workload := attempt.get("workload"):
        row["workload_kind"] = workload["kind"]
        row.update({option: workload.get(option.removeprefix("workload_"))
                    for option in perftest.WORKLOAD_OPTIONS})
    try:
        row["status"] = "validation_failed"
        validation_output = directory / "validation.stdout.log"
        row["validation_exit_code"] = run_logged(
            attempt["validation_argv"], validation_output, directory / "validation.stderr.log"
        )
        if row["validation_exit_code"]:
            row["error"] = "native validation failed; see validation.stderr.log"
            return row
        if not validation_output.read_bytes().strip():
            row["error"] = "native validation produced no resolved YAML; see validation.stderr.log"
            return row
        configuration = validation_output.rename(directory / "configuration.yaml")
        try:
            require_prepared_mtu(configuration, attempt, tx_port, rx_port)
        except (KeyError, OSError, TypeError, ValueError) as exc:
            row.update(status="preflight_failed", error=f"MTU preflight failed: {exc}")
            return row

        row["status"] = "run_failed"
        row["perftest_exit_code"] = run_logged(
            attempt["perftest_argv"], directory / "stdout.log", directory / "stderr.log"
        )
        if row["perftest_exit_code"]:
            row["error"] = "perftest failed; see stderr.log"
        report = directory / "perftest.json"
        if (row["perftest_exit_code"] == 1 and attempt.get("bidirectional")
                and "requested_measurement_seconds" in attempt and not os.path.lexists(report)
                and (blocked := zero_rx_diagnostic(directory, attempt["queues"]))):
            try:
                ports = [perftest.resolve_interface(port, sysfs=SYSFS, raw=True).name for port in (tx_port, rx_port)]
                if all(link_speed_mbps(port) and (SYSFS / "class/net" / port / "carrier").read_text().strip() == "1"
                       for port in ports):
                    row["zero_rx_queue"] = blocked
            except (OSError, ValueError):
                pass
        if not row["perftest_exit_code"] or report.exists():
            try:
                report_data = json.loads(report.read_text(encoding="utf-8"))
                measurements = summarize_raw_report(report_data, attempt, succeeded=row["perftest_exit_code"] == 0)
                json_text(measurements)
            except (AttributeError, KeyError, OSError, OverflowError, TypeError, ValueError) as exc:
                row["error"] = f"{row['error']}; {exc}" if "error" in row else str(exc)
                if not row["perftest_exit_code"]:
                    row["status"] = "report_invalid"
            else:
                row.update(measurements)
                if not row["perftest_exit_code"]:
                    row["status"] = "completed"
    except OSError as exc:
        row["error"] = str(exc)
    except KeyboardInterrupt:
        row.update(status="interrupted", error="interrupted")
    finally:
        metadata.write_text(json_text(attempt | row), encoding="utf-8")
    return row


def require_paired_configuration(directory: Path, attempt: dict, plan: dict,
                                 ports: dict, socket_routes: dict) -> None:
    if attempt.get("hardware_rtt"):
        for role in ROLE_DIRECTIONS:
            require_prepared_mtu(directory / role / "configuration.yaml", attempt,
                                 plan["tx_port"], plan["rx_port"], local_role=role)
    else:
        require_socket_routes(directory, attempt, ports, socket_routes)


def run_paired_attempt(attempt: dict, directory: Path, plan: dict) -> dict:
    directory.mkdir()
    metadata = directory / "attempt.json"
    metadata.write_text(json_text(attempt | {"status": "started"}), encoding="utf-8")
    size_key = "packet_size" if attempt.get("hardware_rtt") else "message_size"
    row = {key: attempt[key] for key in ("attempt", "transport", "engine", size_key, "repetition", "queues")}
    row.update({key: attempt[key] for key in PACING_REQUEST_COLUMNS if key in attempt})
    port_evidence = {}
    socket_routes = {}
    try:
        row["status"] = "validation_failed"
        failures = []
        for role, commands in attempt["roles"].items():
            role_dir = directory / role
            role_dir.mkdir()
            code, error = validate_ip_role(role, commands, role_dir)
            row[f"{role}_validation_exit_code"] = code
            if error:
                failures.append(f"{role}: {error}; see {role}/validation.stderr.log")
        if failures:
            row["error"] = "; ".join(failures)
            return row

        row["status"] = "preflight_failed"
        try:
            if attempt.get("hardware_rtt"):
                port_evidence = plan["ports"]
            else:
                port_evidence = discover_ip_ports(plan["endpoints"])
                require_prepared_ip_ports(port_evidence, attempt)
            require_paired_configuration(directory, attempt, plan, port_evidence, socket_routes)
        except (KeyError, OSError, TypeError, ValueError) as exc:
            prefix = "raw echo" if attempt.get("hardware_rtt") else "IP"
            row["error"] = f"{prefix} preflight failed: {exc}"
            return row

        row["status"] = "run_failed"
        result = run_ip_commands({role: commands["perftest_argv"] for role, commands in attempt["roles"].items()},
                                 directory, "perftest", attempt["timeout_seconds"])
        row.update({f"{role}_perftest_exit_code": code for role, code in result.codes.items()})
        if result.interrupted:
            raise KeyboardInterrupt
        if result.error:
            row["error"] = f"{result.error}; see the peer stderr.log files"
        reports = all((directory / role / "perftest.json").is_file() for role in attempt["roles"])
        if result.error is None or reports:
            try:
                metrics = summarize_paired_reports(directory, attempt, port_evidence, succeeded=result.error is None)
                json_text(metrics)
            except (AttributeError, KeyError, OSError, OverflowError, TypeError, ValueError) as exc:
                row["error"] = f"{row['error']}; {exc}" if "error" in row else str(exc)
                if result.error is None:
                    row["status"] = "report_invalid"
            else:
                row.update(metrics)
                if result.error is None:
                    row["status"] = "completed"
    except OSError as exc:
        row["error"] = str(exc)
    except KeyboardInterrupt:
        row.update(status="interrupted", error="interrupted")
    finally:
        metadata.write_text(json_text(attempt | row | {"ports": port_evidence, "socket_routes": socket_routes}),
                            encoding="utf-8")
    return row


def summarize_pacing_sweep(plan: dict, qualified_attempts: set[str], *, interrupted: bool) -> dict:
    groups = {}
    for attempt in plan["attempts"]:
        rates = groups.setdefault(attempt["packet_size"], {})
        rates.setdefault(attempt["requested_pacing_gbps"], set()).add(attempt["attempt"])
    sizes = []
    for size, rates in groups.items():
        best = max((rate for rate, names in rates.items() if rate > 0 and names <= qualified_attempts), default=None)
        sizes.append({
            "packet_size": size,
            "highest_no_drop_pacing_gbps": best,
            "highest_no_drop_aggregate_pacing_gbps": (best * benchmark_recipe.active_tx_queues(plan)
                                                     if best is not None else None),
        })
    return {"schema": 1, "queues": plan["queues"], "pacing_target_fraction": plan["pacing_target_fraction"],
            "interrupted": interrupted, "frame_sizes": sizes}


def search_no_drop(plan: dict, baseline: list[dict], run_probe) -> None:
    settings = plan["adaptive_no_drop"]
    repeats = settings["repeats"]
    target_fraction = plan["pacing_target_fraction"]
    baseline_outcome, usable = benchmark_recipe.adaptive_baseline(baseline, repeats, target_fraction)
    if baseline_outcome != "packet_loss":
        return
    queues = plan["queues"]
    speed = settings["tx_link_speed_mbps"]
    if plan.get("bidirectional"):
        speeds = [value for value in (speed, settings["rx_link_speed_mbps"]) if value is not None]
        speed = min(speeds) if speeds else None
        rates = [benchmark_recipe.median_tx_pacing_gbps(usable, flow)
                 for flow in benchmark_recipe.BIDIRECTIONAL_FLOWS]
        observed = min(rates) if None not in rates else None
    elif plan["transport"] == "ip":
        observed = benchmark_recipe.measurement_median(usable, "tx_gbps")
    else:
        observed = benchmark_recipe.median_tx_pacing_gbps(usable)
    if speed is None and observed is None:
        return
    link_limit = speed // (1000 * queues) if speed is not None else math.floor(observed / queues)
    low, high = 1, min(perftest.MAX_PACING_GBPS, link_limit)
    rate = min(high, max(low, math.floor(observed / queues) if observed is not None else low))
    probed = {}
    candidates = set()
    while low <= high or candidates:
        while low <= high:
            if rate not in probed:
                probed[rate] = benchmark_recipe.adaptive_outcome(run_probe(rate, 1), target_fraction)
            outcome = probed[rate]
            if outcome == "loss_free":
                candidates.add(rate)
                low = rate + 1
            elif outcome in ("packet_loss", "under_target"):
                high = rate - 1
            else:
                # There is no bound to infer from an inconclusive measurement or execution failure.
                if plan.get("bidirectional"):
                    return
                break
            rate = (low + high) // 2
        if not candidates:
            return
        candidate = max(candidates)
        for repeat in range(2, repeats + 1):
            outcome = benchmark_recipe.adaptive_outcome(run_probe(candidate, repeat), target_fraction)
            if outcome != "loss_free":
                if plan.get("bidirectional") and outcome not in ("packet_loss", "under_target"):
                    return
                break
        else:
            return
        candidates.remove(candidate)
        # A rate that failed confirmation cannot be reported. Search below it, reusing prior probes.
        low, high = max(candidates, default=0) + 1, candidate - 1
        rate = (low + high) // 2


def prepare_run(plan: dict, output: Path) -> None:
    try:
        output.mkdir(parents=True)
    except FileExistsError as exc:
        raise ValueError(f"results directory already exists: {output}; choose a new --output-dir") from exc
    benchmark_recipe.write_bundle_json(output / "plan.json", json_text(plan))


def run_plan(plan: dict, output: Path, *, prepared: bool = False) -> int:
    if not prepared:
        prepare_run(plan, output)
    failed = False
    interrupted = False
    pacing_sweep = plan.get("offered_load") == "pacing_sweep"
    adaptive = plan.get("offered_load") == "adaptive_no_drop"
    qualified_attempts = set()
    with contextlib.ExitStack() as files:
        csv_out = files.enter_context((output / "summary.csv").open("w", encoding="utf-8", newline=""))
        columns = SUMMARY_COLUMNS + (WORKLOAD_SUMMARY_COLUMNS if plan.get("workload") else ())
        if plan.get("bidirectional"):
            columns += ("directions",)
            if adaptive:
                columns += ("zero_rx_queue",)
        if pacing_sweep or adaptive:
            columns += PACING_SUMMARY_COLUMNS
        if adaptive and plan["transport"] == "ip":
            columns += ("tx_min_queue_payload_gbps",)
        writer = csv.DictWriter(csv_out, fieldnames=columns)
        writer.writeheader()
        if plan["test"] == "latency":
            latency_out = files.enter_context((output / "latency.csv").open("w", encoding="utf-8", newline=""))
            latency_writer = csv.DictWriter(latency_out, fieldnames=LATENCY_COLUMNS)
            latency_writer.writeheader()
        def execute(attempt: dict) -> dict:
            nonlocal failed
            directory = output / attempt["attempt"]
            print(f"Running {attempt['attempt']}", file=sys.stderr, flush=True)
            if "roles" in attempt:
                row = run_paired_attempt(attempt, directory, plan)
            else:
                row = run_attempt(attempt, directory, plan["tx_port"], plan["rx_port"])
            if plan["test"] == "latency":
                measurements = row.pop("latency", ())
                metadata = {key: row.get(key) for key in LATENCY_ATTEMPT_COLUMNS}
                latency_writer.writerows(metadata | lane for lane in measurements)
                latency_out.flush()
            directions = row.get("directions")
            writer.writerow(row | {"directions": json.dumps(directions)} if directions else row)
            csv_out.flush()
            if row["status"] != "completed":
                if not benchmark_recipe.zero_rx_failure(attempt | row):
                    failed = True
                print(f"{attempt['attempt']}: {row['error']} ({directory})", file=sys.stderr)
            if row["status"] == "interrupted":
                raise KeyboardInterrupt
            if pacing_sweep and benchmark_recipe.pacing_qualified(attempt | row, plan["pacing_target_fraction"]):
                qualified_attempts.add(attempt["attempt"])
            return attempt | row if adaptive else row

        try:
            baselines = {}
            for attempt in plan["attempts"]:
                row = execute(attempt)
                if adaptive:
                    size = attempt.get("packet_size", attempt.get("message_size"))
                    base, rows = baselines.setdefault(size, (attempt, []))
                    rows.append(row)
            for base, rows in baselines.values():
                def run_probe(rate: int, repeat: int) -> dict:
                    attempt = paced_attempt(base, rate, repeat, output)
                    plan["attempts"].append(attempt)
                    benchmark_recipe.write_bundle_json(output / "plan.json", json_text(plan))
                    return execute(attempt)

                search_no_drop(plan, rows, run_probe)
        except KeyboardInterrupt:
            interrupted = True
    if pacing_sweep:
        summary = summarize_pacing_sweep(plan, qualified_attempts, interrupted=interrupted)
        (output / "no-drop-summary.json").write_text(json_text(summary), encoding="utf-8")
    if adaptive:
        saved_plan = benchmark_recipe.read_bundle_json(output, "plan.json")
        groups = benchmark_recipe.attempt_groups(output.parent, output.name, saved_plan,
                                                  verify_adaptive=verify_adaptive_attempt)
        summary = benchmark_recipe.summarize_adaptive_no_drop(saved_plan, groups, interrupted=interrupted)
        benchmark_recipe.write_bundle_json(output / "no-drop-summary.json", json_text(summary))
        if not benchmark_recipe.adaptive_no_drop_succeeded(summary):
            failed = True
            if not interrupted:
                print("At least one size lacks a loss-free unpaced baseline or verified pacing rate.",
                      file=sys.stderr)
    if interrupted:
        return 130
    print(f"Results written to {output}", file=sys.stderr)
    return int(failed)


def resolve_plan(args: argparse.Namespace, launcher: list[str], output: Path) -> dict:
    if args.tx_mr and args.rx_mr:
        memory = MemoryChoice(None, 0, "both memory layouts explicitly overridden")
    elif args.transport and "roce" not in args.transport:
        memory = MemoryChoice("host", 0, "TCP and UDP use host memory")
    else:
        memory = detect_memory()
    print(f"Payload memory: {memory.reason}", file=sys.stderr, flush=True)
    return build_plan(args, launcher, output, memory)


def run_recipe(args: argparse.Namespace) -> int:
    recipe = benchmark_recipe.load(args.recipe)
    setup = benchmark_recipe.load_setup(args.setup, recipe) if args.setup else None
    recipe = benchmark_recipe.select_link_profile(recipe, args.link_speed_gbps)
    if args.case_family:
        cases = [case for case in recipe.cases
                 if ("ip" if "transport" in (recipe.defaults | case.options) else "raw") == args.case_family]
        if not cases:
            selection = f"recipe link profile at {args.link_speed_gbps} Gbps" if recipe.link_profiles else "recipe"
            raise ValueError(f"{selection} contains no {args.case_family} cases")
        recipe = replace(recipe, cases=cases)
    output = args.output_dir.resolve()
    defaults_parser = point_parser(prog=f"{Path(sys.argv[0]).name} (recipe defaults)")
    benchmark_recipe.option_argv(defaults_parser, recipe.defaults)
    plans = {}
    bindings = {}
    for case in recipe.cases:
        parser = point_parser(prog=f"{Path(sys.argv[0]).name} (recipe case {case.id})")
        options = recipe.defaults | case.options
        if setup:
            options = setup.apply(case.id, options)
        runtime = ["--output-dir", str(output / case.id)]
        for option in ("perftest", "build_dir"):
            if value := getattr(args, option):
                runtime += [f"--{option.replace('_', '-')}", str(value)]
        bindings[case.id] = parse_args(benchmark_recipe.option_argv(parser, options) + runtime, parser=parser)

    launcher = launcher_argv(args)
    required = {}
    if args.link_speed_gbps is not None:
        required["required_speed_gbps"] = args.link_speed_gbps
    if args.require_no_pause:
        required["require_no_pause"] = True
    suite_required = required.copy()
    if recipe.require_distinct_pcie_attachments and any(binding.test == "bw" for binding in bindings.values()):
        suite_required["require_distinct_pcie_attachments"] = True
    case_requirements = {name: suite_required if binding.test == "bw" else required
                         for name, binding in bindings.items()}
    checked_ports = {}
    for case in recipe.cases:
        try:
            plan = resolve_plan(bindings[case.id], launcher, output / case.id)
            if case_required := case_requirements[case.id]:
                require_recipe_link_settings(plan, case_required, checked_ports)
            plans[case.id] = plan
        except (OSError, ValueError) as exc:
            raise ValueError(f"recipe case {case.id}: {exc}") from exc
    if args.dry_run:
        failed = False
        for case in recipe.cases:
            print(f"\n# Recipe case {case.id}", flush=True)
            failed |= bool(dry_run(plans[case.id], output / case.id))
        return int(failed)

    manifest = benchmark_recipe.bundle_manifest(recipe, bindings, plans, launcher, REPO_ROOT,
                                                args.source_revision, system_model(), setup)
    if args.case_family:
        manifest["case_family"] = args.case_family
    if suite_required:
        manifest["link_preflight"] = suite_required
    try:
        output.mkdir(parents=True)
    except FileExistsError as exc:
        raise ValueError(f"results directory already exists: {output}; choose a new --output-dir") from exc
    (output / "recipe.yaml").write_bytes(recipe.source)
    if setup:
        (output / "setup.yaml").write_bytes(setup.source)
    manifest_path = output / "manifest.json"

    def save_manifest():
        benchmark_recipe.write_bundle_json(manifest_path, json_text(manifest))

    save_manifest()
    exit_code = 1
    try:
        for case in recipe.cases:
            prepare_run(plans[case.id], output / case.id)
        exit_code = 0
        for case in manifest["cases"]:
            case["status"] = "running"
            save_manifest()
            name = case["id"]
            print(f"Running recipe case {name}", file=sys.stderr, flush=True)
            try:
                if case_required := case_requirements[name]:
                    plan = plans[name]
                    try:
                        require_recipe_link_settings(plan, case_required, {})
                    except ValueError as exc:
                        plan["link_preflight"]["error"] = str(exc)
                        raise
                    finally:
                        benchmark_recipe.write_bundle_json(output / name / "plan.json", json_text(plan))
                code = run_plan(plans[name], output / name, prepared=True)
            except (OSError, ValueError) as exc:
                code = 1
                case["error"] = str(exc)
                print(f"recipe case {name}: {exc}", file=sys.stderr)
            case["exit_code"] = code
            case["status"] = {0: "completed", 130: "interrupted"}.get(code, "failed")
            case["planned_attempts"] = len(plans[name]["attempts"])
            save_manifest()
            if code == 130:
                exit_code = 130
                break
            exit_code |= code
    except KeyboardInterrupt:
        exit_code = 130
        for case in manifest["cases"]:
            if case["status"] == "running":
                case.update(status="interrupted", exit_code=130)
    finally:
        manifest["exit_code"] = exit_code
        manifest["status"] = {0: "completed", 130: "interrupted"}.get(exit_code, "failed")
        save_manifest()
        report = benchmark_recipe.render(output, verify_adaptive=verify_adaptive_attempt)
        (output / "report.md").write_text(report, encoding="utf-8", newline="\n")
    print(f"Recipe report written to {output / 'report.md'}", file=sys.stderr)
    return exit_code


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    try:
        if any(token.partition("=")[0] in ("--recipe", "--recipe-help", "--render-report") for token in argv):
            args = benchmark_recipe.parse_args(argv)
            if args.render_report:
                print(benchmark_recipe.render(args.render_report, verify_adaptive=verify_adaptive_attempt), end="")
                return 0
            return run_recipe(args)
        args = parse_args(argv)
        output = args.output_dir.resolve()
        plan = resolve_plan(args, launcher_argv(args), output)
        return dry_run(plan, output) if args.dry_run else run_plan(plan, output)
    except (OSError, ValueError) as exc:
        print(f"benchmark harness: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
