# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Resolve perftest endpoints and build a native worker configuration."""

from __future__ import annotations

import argparse
import ipaddress
import json
import os
import re
import subprocess
from dataclasses import asdict, dataclass
from itertools import chain, cycle
from pathlib import Path

from .core import ConfigError
from .profiles import RAW_MAX_FRAME_SIZE, UDP_IPV4_HEADER_SIZE

ROLES = ("server", "client")
MAX_INTERFACE_PAIRS = 8  # Two interfaces per pair, up to MAX_INTERFACES in raw ibverbs.
MAC = re.compile(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}")
BDF = re.compile(r"(?:[0-9a-fA-F]{4}:)?[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]")
MEMORY_KINDS = ("host", "host_pinned", "device", "huge")
MIN_ETHERNET_FRAME_SIZE = 60  # L2 bytes excluding FCS.
IBVERBS_DEFAULT_RX_BUFFER_MIN = 1024
SOCKET_PAYLOAD_FIELD_MAX = 65535
UDP_IPV4_PAYLOAD_MAX = 65507
WORKER_LENGTH_MAX = 2**31 - 1
BW_DEFAULT_BATCH_SIZE = 32
MAX_PACING_GBPS = (2**32 - 1) // 1_000_000
WORKLOAD_OPTIONS = ("workload_window_packets", "workload_fft_len", "workload_gemm_dim")
DEFAULT_WORKLOAD_WINDOW_PACKETS = 1024
DEFAULT_WORKLOAD_DIMENSION = 1024
ROCE_MAX_WR = 1024
# One RX/TX ring pair per local connection (RdmaEngine::MAX_RDMA_CONNECTIONS).
ROCE_MAX_CONNECTIONS = 128
ROCE_DEFAULT_REGION_BYTES = 256 * 1024**2  # 4096 buffers of 64 KiB.
# A single receive occupies one of the engine's shared TX burst slots.
# Keep this capacity in sync with RdmaEngine::setup_pools_and_rings().
ROCE_BURST_SLOTS = 2047


@dataclass(frozen=True)
class Region:
    kind: str
    buf_size: int
    num_bufs: int
    affinity: int = 0


@dataclass(frozen=True)
class Interface:
    name: str
    bdf: str = ""
    mac: str = ""


def region_arg(value: str) -> Region:
    parts = value.split(":")
    if len(parts) not in (3, 4) or parts[0] not in MEMORY_KINDS:
        raise ConfigError("expected kind:buffer_bytes:buffer_count[:affinity]")
    try:
        result = Region(parts[0], *(int(part) for part in parts[1:]))
    except ValueError as exc:
        raise ConfigError("memory region dimensions must be integers") from exc
    if not (0 < result.buf_size <= WORKER_LENGTH_MAX and 0 < result.num_bufs < 2**31
            and 0 <= result.affinity <= 65535):
        raise ConfigError("invalid memory region size, buffer count or affinity")
    return result


def default_region_buffer_count(engine: str | None, batch: int) -> int:
    if engine == "dpdk":
        return max(24576, 8192 + 4 * batch)
    return max(4096, 2 * batch)


def pacing_rate(value: str) -> int:
    message = f"expected a whole Gbps value from 0 to {MAX_PACING_GBPS}"
    try:
        result = int(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(message) from exc
    if not 0 <= result <= MAX_PACING_GBPS:
        raise argparse.ArgumentTypeError(message)
    return result


def require_aligned_udp_windows(participants: list[dict], seconds: int) -> None:
    windows = [peer.get("window") for peer in participants]
    keys = ("start_ns", "end_ns", "elapsed_ns")
    if len(windows) != 2 or any(not isinstance(window, dict) or any(type(window.get(key)) is not int for key in keys)
                                for window in windows):
        raise ConfigError("aligned UDP bandwidth requires both peer measurement windows")
    first, second = windows
    if (first != second or first["start_ns"] <= 0 or first["elapsed_ns"] != seconds * 10**9
            or first["end_ns"] - first["start_ns"] != first["elapsed_ns"]):
        raise ConfigError("aligned UDP bandwidth peers did not share the requested measurement window")


def add_workload_arguments(parser) -> None:
    gpu = parser.add_argument_group("GPU receive workload (raw ibverbs bandwidth)")
    gpu.add_argument("--workload", choices=("none", "fft", "gemm", "gemm_fp16"), default="none")
    gpu.add_argument("--workload-window-packets", type=int,
                     help=f"packets per complete GPU input window (default: {DEFAULT_WORKLOAD_WINDOW_PACKETS})")
    gpu.add_argument("--workload-fft-len", type=int,
                     help=f"1-D complex FFT length (default: {DEFAULT_WORKLOAD_DIMENSION})")
    gpu.add_argument("--workload-gemm-dim", type=int,
                     help=f"square GEMM dimension (default: {DEFAULT_WORKLOAD_DIMENSION})")


def workload_settings(args, *, supported: bool) -> dict:
    kind = args.workload
    if kind == "none":
        if any(getattr(args, option) is not None for option in WORKLOAD_OPTIONS):
            raise ConfigError("GPU workload shape and window options require an active --workload")
        return {}
    if not supported:
        raise ConfigError("--workload requires raw ibverbs bandwidth")

    window = args.workload_window_packets
    if window is None:
        window = DEFAULT_WORKLOAD_WINDOW_PACKETS
    if not 1 <= window <= 65535:
        raise ConfigError("--workload-window-packets must be in 1..65535")
    settings = {"kind": kind, "window_packets": window}
    if kind == "fft":
        if args.workload_gemm_dim is not None:
            raise ConfigError("--workload-gemm-dim requires gemm or gemm_fp16")
        length = args.workload_fft_len
        if length is not None and not 2 <= length < 2**31:
            raise ConfigError("--workload-fft-len must be at least 2 and fit a signed 32-bit integer")
        settings["fft_len"] = length if length is not None else DEFAULT_WORKLOAD_DIMENSION
    else:
        if args.workload_fft_len is not None:
            raise ConfigError("--workload-fft-len requires fft")
        dim = args.workload_gemm_dim
        if dim is not None and not (64 <= dim < 2**31 and dim % 8 == 0):
            raise ConfigError("--workload-gemm-dim must be a multiple of 8 in 64..2147483640")
        settings["gemm_dim"] = dim if dim is not None else DEFAULT_WORKLOAD_DIMENSION
    return settings


def workload_input_bytes(settings: dict, payload_bytes: int) -> int:
    """Return the byte count the GPU operation reads from one complete window."""
    window_bytes = settings["window_packets"] * payload_bytes
    if settings["kind"] == "fft":
        transform_bytes = settings["fft_len"] * 8
        required = transform_bytes
        used = (window_bytes // transform_bytes) * transform_bytes
    else:
        required = settings["gemm_dim"] ** 2 * (2 if settings["kind"] == "gemm_fp16" else 4)
        used = required
    if window_bytes < required:
        raise ConfigError(f"GPU workload needs {required} payload bytes per window, but this case "
                          f"provides {window_bytes}; increase --workload-window-packets or reduce the compute shape")
    return used


def run_ip(*args: str) -> list[dict]:
    try:
        result = subprocess.run(["ip", "-j", *args], capture_output=True, text=True,
                                check=True, timeout=5)
        return json.loads(result.stdout)
    except (OSError, subprocess.SubprocessError, ValueError) as exc:
        raise ConfigError(f"cannot inspect network with ip {' '.join(args)}: {exc}") from exc


def resolve_interface(value: str, sysfs: Path = Path("/sys"), raw: bool = False) -> Interface:
    if BDF.fullmatch(value):
        bdf = value.lower()
        if len(bdf) == 7:
            bdf = f"0000:{bdf}"
        names = sorted((sysfs / "bus/pci/devices" / bdf / "net").glob("*"))
        if len(names) > 1:
            raise ConfigError(f"{bdf} maps to multiple netdevs. Specify one by name.")
        if not names:
            raise ConfigError(f"no netdev found for {bdf}")
        value = names[0].name
    if not value or value in (".", "..") or "/" in value:
        raise ConfigError(f"invalid netdev name {value!r}")
    path = sysfs / "class/net" / value
    try:
        mac = (path / "address").read_text().strip()
    except OSError as exc:
        raise ConfigError(f"cannot resolve netdev {value}: {exc}") from exc
    device = (path / "device").resolve().name
    bdf = device if BDF.fullmatch(device) else ""
    if raw and (not bdf or not MAC.fullmatch(mac)):
        raise ConfigError(f"{value} must be a PCI-backed Ethernet interface")
    return Interface(value, bdf, mac)


def physical_port_groups(interfaces: dict[str, Interface],
                         sysfs: Path = Path("/sys")) -> dict[str, list[str]]:
    groups = {}
    for name in dict.fromkeys(interface.name for interface in interfaces.values()):
        path = sysfs / "class/net" / name
        try:
            switch = (path / "phys_switch_id").read_text().strip()
            port = (path / "phys_port_name").read_text().strip()
        except OSError:
            switch = port = ""
        if not switch or not port:
            raise ConfigError(f"cannot identify the physical port for {name}; "
                              "specify --physical-port-group for each physical port")
        groups.setdefault(f"{switch}/{port}", []).append(name)
    return groups


def explicit_port_groups(args) -> dict[str, list[str]]:
    groups = {f"group{i}": [resolve_interface(value, raw=True).name for value in group]
              for i, group in enumerate(args.physical_port_group, 1)}
    names = [name for group in groups.values() for name in group]
    if len(names) != len(set(names)) or set(names) != {
        intf.name for intf in args.interfaces.values() if intf.bdf
    }:
        raise ConfigError("--physical-port-group must list every PCI-backed test interface exactly once")
    return groups


def resolve_interface_pairs(args, warnings: list[str]) -> None:
    args.endpoints = [(f"pair{pair_id}_{role}", role, pair_id)
                      for pair_id in range(1, len(args.interface_pair) + 1) for role in ROLES]
    requested = [value for first, second in args.interface_pair for value in (second, first)]
    addresses = {} if args.raw else {
        row["ifname"]: {entry["local"] for entry in row.get("addr_info", [])}
        for row in run_ip("-4", "address", "show")
    }
    args.interfaces = {}
    for (key, _, _), value in zip(args.endpoints, requested):
        netdev, separator, address = value.partition("@") if not args.raw else (value, "", "")
        interface = resolve_interface(netdev, raw=args.raw)
        args.interfaces[key] = interface
        if args.raw:
            continue
        candidates = addresses.get(interface.name, set())
        if not separator:
            if len(candidates) != 1:
                raise ConfigError(f"{interface.name} needs an explicit IPv4 address (INTERFACE@IP)")
            address, = candidates
        if address not in candidates:
            raise ConfigError(f"{address!r} is not an IPv4 address assigned to {interface.name}")
        args.endpoint_addresses[key] = address

    interfaces = args.interfaces.values()
    if args.raw and (len({x.name for x in interfaces}) != len(interfaces)
                     or len({x.bdf for x in interfaces}) != len(interfaces)):
        raise ConfigError("--interface-pair requires distinct netdevs and PCI BDFs for raw Ethernet")
    if args.roce:
        ips = list(args.endpoint_addresses.values())
        if len(set(ips)) != len(ips) or any(ipaddress.IPv4Address(ip).is_loopback for ip in ips):
            raise ConfigError("RoCE interface pairs require distinct, non-loopback IPv4 addresses")
    if args.physical_port_group:
        args.counter_groups = explicit_port_groups(args)

    if not args.raw and not args.roce:
        for key, role, pair_id in args.endpoints:
            peer_role = "client" if role == "server" else "server"
            local = args.endpoint_addresses[key]
            peer = args.endpoint_addresses[f"pair{pair_id}_{peer_role}"]
            if uses_local_route(local, peer, key, args.interfaces[key], warnings):
                args.local_pairs.add(pair_id)
        args.local_route = bool(args.local_pairs)


def uses_local_route(local: str, peer: str, role: str,
                     interface: Interface | None, warnings: list[str]) -> bool:
    if all(ipaddress.IPv4Address(x).is_loopback for x in (local, peer)):
        warnings.append("IPv4 loopback endpoints use the local kernel path")
        return True
    try:
        route = run_ip("-4", "route", "get", peer, "from", local)[0]
    except (ConfigError, IndexError) as exc:
        warnings.append(f"cannot verify {role} route: {exc}")
        return False
    if route.get("type") == "local" or route.get("dev") == "lo":
        warnings.append(f"{role} route to {peer} stays in the local kernel")
        return True
    if interface and route.get("dev") != interface.name:
        raise ConfigError(f"{role} route to {peer} uses {route.get('dev')}, expected {interface.name}")
    return False


def socket_interfaces(args, roles: tuple[str, ...], warnings: list[str]) -> dict[str, Interface]:
    requested = {role: getattr(args, f"{role}_interface") if args.role == "local"
                 else args.interface for role in roles}
    if not any(requested.values()) and all(
        ipaddress.IPv4Address(getattr(args, f"{role}_address")).is_loopback for role in roles
    ):
        return {role: Interface("lo") for role in roles}
    try:
        addresses = run_ip("-4", "address", "show")
    except ConfigError as exc:
        if any(requested.values()):
            raise
        warnings.append(str(exc))
        return {}
    result = {}
    for role in roles:
        address = getattr(args, f"{role}_address")
        matches = [x["ifname"] for x in addresses
                   if any(y.get("local") == address for y in x.get("addr_info", []))]
        if requested[role]:
            interface = resolve_interface(requested[role])
            if interface.name not in matches:
                raise ConfigError(f"{address} is not assigned to {interface.name}")
            result[role] = interface
        elif len(matches) == 1:
            result[role] = resolve_interface(matches[0])
        elif not matches and not ipaddress.IPv4Address(address).is_loopback:
            raise ConfigError(f"{address} is not assigned in this network namespace")
    return result


def frame_size(args, size: int) -> int:
    return size + UDP_IPV4_HEADER_SIZE if args.raw and args.size_kind == "message" else size


def resolve_sizes(args) -> None:
    packet_sizes = args.packet_sizes or ([args.packet_size] if args.packet_size else [])
    message_sizes = args.message_sizes or ([args.message_size] if args.message_size else [])
    if packet_sizes and not args.raw:
        raise ConfigError("--packet-size and --packet-sizes require raw Ethernet")
    args.size_kind = "packet" if args.raw and not message_sizes else "message"
    args.named_sender = args.engine == "ibverbs" and args.size_kind == "message"
    args.sizes = packet_sizes or message_sizes or args.sizes or [
        args.size or (64 if args.test == "lat" else 1024)
    ]
    if args.size_kind == "packet":
        minimum, maximum = 64, RAW_MAX_FRAME_SIZE
    else:
        minimum = 8 if args.test == "lat" else 1
        maximum = (RAW_MAX_FRAME_SIZE - UDP_IPV4_HEADER_SIZE if args.raw
                   else UDP_IPV4_PAYLOAD_MAX if args.transport == "udp" else WORKER_LENGTH_MAX)
    if len(set(args.sizes)) != len(args.sizes) or not all(minimum <= n <= maximum for n in args.sizes):
        raise ConfigError(f"{args.size_kind} sizes must be distinct and between "
                          f"{minimum} and {maximum} bytes")


def isolated_cpus() -> set[int]:
    try:
        listing = Path("/sys/devices/system/cpu/isolated").read_text().strip()
    except OSError:
        return set()
    isolated = set()
    for field in listing.split(",") if listing else ():
        first, _, last = field.partition("-")
        isolated.update(range(int(first), int(last or first) + 1))
    return isolated


def raw_directions(args, role: str, rtt: bool) -> tuple[bool, bool]:
    both = args.bidirectional or rtt
    return role == "client" or both, role == "server" or both


def pair_case_index(args, case: int, pair_id: int | None) -> int:
    return ((pair_id or 1) - 1) * len(args.sizes) + case


def validate_socket_pair_bindings(args) -> None:
    bindings = {}
    # Every size advances both port bases by the same queue count. Check
    # simultaneous binds in the first case since each case runs separately.
    for endpoint, role, pair_id in args.endpoints:
        address = args.endpoint_addresses[endpoint]
        first_port = getattr(args, f"{role}_port") + pair_case_index(args, 0, pair_id) * args.queues
        for port in range(first_port, first_port + args.queues):
            binding = (address, port)
            if binding in bindings:
                raise ConfigError(f"socket bind address {address}:{port} is shared by "
                                  f"{bindings[binding]} and {endpoint}")
            bindings[binding] = endpoint


def resolve_cpus(args, warnings: list[str]) -> None:
    allowed = os.sched_getaffinity(0)
    isolated = isolated_cpus()
    usable = allowed & isolated
    lane_roles = [role for _, role, _ in args.endpoints for _ in range(args.queues)]
    lane_count = len(lane_roles)
    layout = {"app_cores": range(lane_count)}
    if args.test == "bw" and args.transport == "tcp" and args.bidirectional:
        layout["rx_app_cores"] = range(lane_count)
    elif args.rx_app_cores is not None:
        raise ConfigError("--rx-app-cores requires bidirectional TCP bandwidth")

    # Paired latency can require TX and RX on each peer for an RTT echo.
    paired_latency = args.test == "lat" and args.role != "local"
    for index, direction in enumerate(("tx", "rx")):
        name = f"{direction}_cores"
        if getattr(args, f"{direction}_poll") == "indirect":
            if args.raw:
                layout[name] = [i for i, role in enumerate(lane_roles)
                                if raw_directions(args, role, paired_latency)[index]]
            else:
                # Linux socket TX runs on the caller's application core.
                layout[name] = range(lane_count) if args.roce or direction == "rx" else ()
        elif getattr(args, name) is not None:
            raise ConfigError(f"--{direction}-cores requires indirect polling")

    explicit: set[int] = set()
    automatic = 0
    for name, indices in layout.items():
        cores = getattr(args, name)
        if cores is None:
            automatic += len(indices)
            continue
        if len(cores) not in (1, lane_count) or any(cpu not in allowed for cpu in cores):
            raise ConfigError(f"{name.replace('_', ' ')} requires one or {lane_count} allowed CPUs")
        cores = cores * lane_count if len(cores) == 1 else cores
        setattr(args, name, cores)
        explicit.update(cores[i] for i in indices)

    # Opposite allocation order helps separate peers with the same host affinity.
    reverse = args.role == "client"
    if args.master_core is None:
        housekeeping = allowed - usable - explicit
        spare = allowed - explicit
        args.master_core = (sorted(housekeeping, reverse=reverse) or
                            sorted(spare, reverse=not reverse) or sorted(allowed))[0]
    elif args.master_core not in allowed:
        raise ConfigError("master core requires an allowed CPU")

    available = usable - ({args.master_core} - explicit)
    requested = automatic + len(explicit)
    if not isolated:
        warnings.append("No isolated CPUs detected. Using the process's allowed CPUs.")
    elif not usable:
        warnings.append("No isolated CPUs are available in the process affinity mask.")
    elif len(available) < requested:
        warnings.append("Too few isolated CPUs for the benchmark layout "
                        f"({len(available)} available, {requested} requested).")
    if usable and explicit - usable:
        cpus = ", ".join(map(str, sorted(explicit - usable)))
        warnings.append(f"Explicit benchmark CPUs outside the kernel isolation mask {cpus}")

    preferred = sorted(usable, reverse=reverse) + sorted(allowed - usable, reverse=reverse)
    reserved = explicit | {args.master_core}
    free = [cpu for cpu in preferred if cpu not in reserved]
    if automatic > len(free):
        warnings.append("CPU affinity is limited. Some automatic benchmark assignments share CPUs.")
    assignments = chain(free, cycle(preferred))
    args.benchmark_cpus = explicit.copy()
    for name, indices in layout.items():
        if getattr(args, name) is not None:
            continue
        # Keep a value per lane, including configuration slots with no poller.
        cores = list(args.app_cores) if name != "app_cores" else [0] * lane_count
        for i in indices:
            cores[i] = next(assignments)
            args.benchmark_cpus.add(cores[i])
        setattr(args, name, cores)


def resolve(args) -> list[str]:
    warnings = []
    args.raw = args.transport == "raw"
    args.roce = args.transport == "roce"
    args.local_route = False
    args.local_pairs = set()
    args.endpoint_addresses = {}
    if args.interface_pair:
        if (args.test, args.topology, args.role) != ("bw", "same-host", "local") or (
            args.raw and args.engine != "ibverbs"
        ):
            raise ConfigError("--interface-pair requires local same-host bandwidth using TCP, UDP, "
                              "raw ibverbs, or RoCE")
        if any(value is not None for value in
               (args.interface, args.client_interface, args.server_interface)):
            raise ConfigError("--interface-pair cannot be combined with legacy interface flags")
        if len(args.interface_pair) > MAX_INTERFACE_PAIRS:
            raise ConfigError(f"at most {MAX_INTERFACE_PAIRS} interface pairs are supported")
        if not args.raw and (args.client_address or args.server_address):
            raise ConfigError("set IPv4 addresses in --interface-pair as INTERFACE@IP")
    elif args.physical_port_group:
        raise ConfigError("--physical-port-group requires --interface-pair")
    if args.raw and not args.engine:
        raise ConfigError("raw Ethernet requires --engine ibverbs or --engine dpdk")
    if not args.raw and args.engine:
        raise ConfigError("--engine applies to raw Ethernet. --transport roce selects ibverbs.")
    resolve_sizes(args)
    args.gpu_workload = workload_settings(args, supported=args.raw and args.engine == "ibverbs"
                                          and args.test == "bw")
    if args.gpu_workload:
        for size in args.sizes:
            payload = size if args.size_kind == "message" else size - UDP_IPV4_HEADER_SIZE
            workload_input_bytes(args.gpu_workload, payload)
    supports_direct = args.engine == "ibverbs" or args.roce
    default_poll = "direct" if args.test == "lat" and supports_direct else "indirect"
    if (args.roce and args.test == "bw" and args.role == "server" and
            not args.bidirectional and args.tx_poll is None and args.rx_poll is None):
        default_poll = "direct"
    args.tx_poll = args.tx_poll or default_poll
    args.rx_poll = args.rx_poll or default_poll
    if "direct" in (args.tx_poll, args.rx_poll) and not supports_direct:
        raise ConfigError("direct polling requires raw ibverbs or RoCE")
    if args.topology in ("hw-loopback", "sw-loopback"):
        engine = "ibverbs" if args.topology == "hw-loopback" else "dpdk"
        if args.role != "local" or args.engine != engine:
            raise ConfigError(f"{args.topology} requires a local raw {engine} run")
        if args.client_interface or args.server_interface:
            raise ConfigError("loopback expects only --interface for hardware loopback")
        if args.topology == "sw-loopback" and (args.interface or args.bidirectional or args.queues != 1):
            raise ConfigError("software loopback requires one queue pair, one direction and no interface")
    if args.topology == "two-host" and args.role == "local":
        raise ConfigError("two-host requires --role server or client")
    if args.hardware_rtt and (args.test != "lat" or args.engine != "ibverbs" or args.role == "local"):
        raise ConfigError("--hardware-rtt requires paired raw ibverbs latency roles")
    if args.role == "local" and args.topology == "same-host" and args.interface:
        raise ConfigError("local same-host runs use --client-interface and --server-interface")
    if args.role != "local" and (args.client_interface or args.server_interface):
        raise ConfigError("paired runs use --interface for their local port")
    if args.role == "local" and (args.control or args.peer_mac):
        raise ConfigError("--control and --peer-mac apply to paired runs")
    if not args.raw and args.peer_mac:
        raise ConfigError("--peer-mac applies to raw Ethernet")
    if args.raw and args.role != "local" and not (args.peer_mac and MAC.fullmatch(args.peer_mac)):
        raise ConfigError("paired raw Ethernet requires a valid --peer-mac")
    if not args.raw and not args.interface_pair and not (args.client_address and args.server_address):
        raise ConfigError("set --client-address and --server-address")
    args.client_address = args.client_address or "192.0.2.1"
    args.server_address = args.server_address or "192.0.2.2"
    if args.roce and args.client_address == args.server_address:
        raise ConfigError("RoCE requires distinct client and server IPv4 addresses")
    if args.role != "local" and not args.control:
        if args.raw:
            raise ConfigError("paired raw Ethernet requires a separate IPv4 --control address:port")
        args.control = (args.server_address, 18500)
    args.roles = ROLES if args.role == "local" else (args.role,)
    args.endpoints = [(role, role, None) for role in args.roles]
    if args.interface_pair:
        resolve_interface_pairs(args, warnings)
    elif args.raw:
        if args.topology == "sw-loopback":
            args.interfaces = {role: Interface("loopback", mac=f"02:00:00:00:00:0{i}")
                               for i, role in enumerate(ROLES, 1)}
        elif args.topology == "hw-loopback":
            interface = resolve_interface(args.interface or "", raw=True)
            args.interfaces = dict.fromkeys(ROLES, interface)
        else:
            args.interfaces = {
                role: resolve_interface((getattr(args, f"{role}_interface") if args.role == "local"
                                         else args.interface) or "", raw=True)
                for role in args.roles
            }
            if args.role == "local" and len({x.bdf for x in args.interfaces.values()}) != 2:
                raise ConfigError("raw same-host requires two distinct PCI ports")
    else:
        args.interfaces = socket_interfaces(args, args.roles, warnings)
        for role in args.roles:
            local = getattr(args, f"{role}_address")
            peer = args.client_address if role == "server" else args.server_address
            if uses_local_route(local, peer, role, args.interfaces.get(role), warnings):
                args.local_route = True
                if all(ipaddress.IPv4Address(x).is_loopback for x in (local, peer)):
                    break

    connection_count = len(args.endpoints) * args.queues
    if args.roce and connection_count > ROCE_MAX_CONNECTIONS:
        raise ConfigError(f"RoCE layout requires {connection_count} local connections, "
                          f"but the engine supports at most {ROCE_MAX_CONNECTIONS}. Reduce --queues.")

    largest_size = max(args.sizes)
    roce_buffers = max(1, ROCE_DEFAULT_REGION_BYTES // largest_size)
    default_batch = 1 if args.test == "lat" else BW_DEFAULT_BATCH_SIZE
    if args.roce and ((args.tx_poll == "indirect" and not args.tx_mr)
                      or (args.rx_poll == "indirect" and not args.rx_mr)):
        default_batch = min(default_batch, roce_buffers)
    args.batch_size = args.batch_size or default_batch
    if args.batch_size > 65535:
        raise ConfigError("--batch-size must not exceed 65535")
    if args.test == "lat" and args.batch_size != 1:
        raise ConfigError("latency requires --batch-size 1")
    if args.transport == "udp" and args.batch_size > 32:
        raise ConfigError("UDP supports batch sizes up to 32")
    tx_batch = 1 if args.tx_poll == "direct" else args.batch_size
    default_tx_depth = 128
    if args.roce and args.test == "bw":
        rx_roles = ("server", "client") if args.bidirectional else ("server",)
        tx_roles = ("server", "client") if args.bidirectional else ("client",)
        rx_lanes = args.queues * sum(role in rx_roles for _, role, _ in args.endpoints)
        tx_lanes = args.queues * sum(role in tx_roles for _, role, _ in args.endpoints)
    if args.roce and not args.tx_mr:
        default_tx_depth = min(default_tx_depth, max(roce_buffers, tx_batch))
    if args.roce and args.interface_pair:
        rx_reserve = max(ROCE_BURST_SLOTS // 2, rx_lanes * (args.rx_depth or 1))
        tx_budget = max(1, (ROCE_BURST_SLOTS - rx_reserve) // tx_lanes)
        default_tx_depth = min(default_tx_depth, tx_budget * tx_batch)
    args.tx_depth = args.tx_depth or default_tx_depth
    if args.roce and max(args.tx_depth, args.rx_depth or 0, args.batch_size) > ROCE_MAX_WR:
        raise ConfigError("RoCE queue depths and batch size must not exceed 1024")
    if args.roce and args.tx_poll == "indirect" and args.batch_size > args.tx_depth:
        raise ConfigError("RoCE batch size exceeds TX depth")
    if args.roce and args.test == "bw":
        tx_slots = tx_lanes * (args.tx_depth // tx_batch)
        rx_limit = min(ROCE_MAX_WR, (ROCE_BURST_SLOTS - tx_slots) // rx_lanes) if rx_lanes else ROCE_MAX_WR
        if rx_limit < 1 or (args.rx_depth and args.rx_depth > rx_limit):
            raise ConfigError("RoCE receive depth exceeds the shared burst pool budget "
                              f"({max(0, rx_limit)} receives per queue with this layout)")
        rx_buffers = min(r.num_bufs for r in args.rx_mr) if args.rx_mr else roce_buffers
        args.rx_depth = args.rx_depth or min(rx_limit, rx_buffers)
    else:
        args.rx_depth = args.rx_depth or 1
        if args.roce and len(args.roles) * args.queues * (args.rx_depth + 1) > ROCE_BURST_SLOTS:
            raise ConfigError("RoCE latency receive depth exceeds the shared burst pool budget")

    default_kind = ("huge" if args.engine == "dpdk" else
                    "host_pinned" if (args.raw or args.roce) else "host")
    default_affinity = 0
    if args.default_roce_memory is not None:
        default_kind, default_affinity = args.default_roce_memory
    tx_regions = args.tx_mr or ()
    args.prepared_device_frames = (args.raw and args.engine == "ibverbs" and args.test == "bw"
                                   and not args.named_sender and args.tx_poll == "indirect"
                                   and args.batch_size > 1 and len(tx_regions) == 1
                                   and tx_regions[0].kind == "device"
                                   and tx_regions[0].buf_size >= largest_size)
    if args.raw and not (args.named_sender or args.prepared_device_frames):
        header_bytes = 0
        for region in args.tx_mr or ():
            if header_bytes >= UDP_IPV4_HEADER_SIZE:
                break
            if region.kind == "device":
                if args.engine == "dpdk":
                    raise ConfigError("DPDK TX needs 42 CPU-accessible bytes before device segments "
                                      "for the Ethernet/IPv4/UDP header")
                args.named_sender = True
                break
            header_bytes += region.buf_size
    for direction in ("tx", "rx"):
        depth = getattr(args, f"{direction}_depth") if args.roce else 0
        mode = getattr(args, f"{direction}_poll")
        batch = args.batch_size if mode == "indirect" else 1
        if args.roce:
            default_count = max(min(4096, roce_buffers), batch, depth)
        else:
            default_count = default_region_buffer_count(args.engine, batch)
        attr = f"{direction}_mr"
        minimum_size = largest_size
        if args.raw:
            frame = frame_size(args, minimum_size)
            minimum_size = (frame - UDP_IPV4_HEADER_SIZE if direction == "tx" and args.named_sender
                            else max(MIN_ETHERNET_FRAME_SIZE, frame))
        default_size = minimum_size
        if args.engine == "ibverbs" and direction == "rx":
            # Some mlx5 firmware rejects very small strides when creating the RX queue.
            default_size = max(default_size, IBVERBS_DEFAULT_RX_BUFFER_MIN)
        regions = getattr(args, attr) or [Region(default_kind, default_size, default_count, default_affinity)]
        if len(regions) > (4 if args.raw else 1):
            raise ConfigError(f"too many {direction.upper()} segments for {args.transport}")
        if not args.raw and not args.roce and regions[0].kind != "host":
            raise ConfigError("TCP/UDP packet storage uses host memory")
        if args.transport == "udp" and regions[0].buf_size > SOCKET_PAYLOAD_FIELD_MAX:
            raise ConfigError(f"{direction.upper()} UDP buffer size must not exceed 65535 bytes")
        minimum_buffers = max(depth, batch * (2 if args.engine == "dpdk" else 1))
        if sum(region.buf_size for region in regions) < minimum_size:
            raise ConfigError(f"{direction.upper()} memory must cover {minimum_size} bytes "
                              "per packet or message")
        if min(region.num_bufs for region in regions) < minimum_buffers:
            raise ConfigError(f"{direction.upper()} memory does not cover the size and queue depth")
        if args.raw and sum(region.buf_size for region in regions) > RAW_MAX_FRAME_SIZE:
            raise ConfigError(f"{direction.upper()} raw regions exceed the {RAW_MAX_FRAME_SIZE}-byte limit")
        setattr(args, attr, regions)
    args.opaque_payload = any(region.kind == "device" for region in args.tx_mr + args.rx_mr)
    if (args.gpu_workload and (args.role != "client" or args.bidirectional)
            and (len(args.rx_mr) != 1 or args.rx_mr[0].kind not in ("host_pinned", "device"))):
        raise ConfigError("GPU workload requires a single full-frame host_pinned or device RX region")
    if args.topology == "sw-loopback" and (
        [(r.kind, r.buf_size, r.affinity) for r in args.tx_mr]
        != [(r.kind, r.buf_size, r.affinity) for r in args.rx_mr]
    ):
        raise ConfigError("software loopback returns TX storage and requires matching RX/TX layouts")

    pair_count = len(args.interface_pair) if args.interface_pair else 1
    case_count = len(args.sizes) * pair_count
    port_count = args.queues * case_count
    if args.raw:
        data_ports = [(args.server_port, 2 * port_count)]
    elif args.roce:
        data_ports = [(args.server_port, case_count)]
    else:
        data_ports = [(args.server_port, port_count), (args.client_port, port_count)]
        if args.interface_pair:
            validate_socket_pair_bindings(args)
        elif args.client_address == args.server_address and max(args.client_port, args.server_port) < (
            min(args.client_port, args.server_port) + port_count
        ):
            raise ConfigError("client and server port ranges overlap on the same IP")
    for base, count in data_ports:
        if base + count - 1 > 65535:
            raise ConfigError("data port range exceeds 65535")
        if args.control and args.transport in ("tcp", "roce") and base <= args.control[1] < base + count:
            raise ConfigError("TCP control port overlaps a data port range")

    resolve_cpus(args, warnings)
    return list(dict.fromkeys(warnings))


def build_config(args, case: int, *, hardware: bool, rtt: bool,
                 peer_direct_polling: bool = False) -> dict:
    size = args.sizes[case]
    # TCP gets the full buffer capacity from the queue's memory regions.
    socket_payload = min(SOCKET_PAYLOAD_FIELD_MAX, max(args.sizes))
    if args.hardware_rtt and args.role == "server" and not args.bidirectional:
        hardware = False
    config = {"version": 1, "stream_type": "raw" if args.raw else "socket",
              "master_core": args.master_core, "log_level": "warn",
              "memory_regions": [], "interfaces": []}
    if args.raw:
        config["engine"] = args.engine
        if args.topology in ("hw-loopback", "sw-loopback"):
            config["loopback"] = args.topology[:2]

    lanes = []
    interfaces = {}
    for endpoint_index, (endpoint, role, pair_id) in enumerate(args.endpoints):
        server = role == "server"
        other = "client" if server else "server"
        peer_endpoint = f"pair{pair_id}_{other}" if pair_id else other
        local = args.endpoint_addresses.get(endpoint, getattr(args, f"{role}_address"))
        peer = args.endpoint_addresses.get(peer_endpoint, getattr(args, f"{other}_address"))
        interface = args.interfaces.get(endpoint)
        peer_interface = args.interfaces.get(peer_endpoint)
        pair_case = pair_case_index(args, case, pair_id)
        flow_base = args.server_port + pair_case * args.queues * 2
        flow_offset = case * args.queues * len(args.endpoints) if pair_id else 0
        for queue in range(args.queues):
            lane_index = endpoint_index * args.queues + queue
            loopback = args.topology in ("hw-loopback", "sw-loopback")
            name = ("loopback" if loopback else (endpoint if args.raw or args.roce
                                                else f"{endpoint}_{queue}"))
            qid = queue if args.raw or args.roce else 0
            raw_transmits, raw_receives = raw_directions(args, role, args.test == "lat" and rtt)
            if args.topology == "hw-loopback" and server:
                # Use dense queue IDs independently in RX and TX when only one role
                # uses each direction. The two logical ends share one PCI function.
                if raw_transmits:
                    qid += args.queues
            port_index = pair_case * args.queues + queue
            server_port = args.server_port + (pair_case if args.roce else port_index)
            client_port = args.client_port + port_index
            local_port, peer_port = (server_port, client_port) if server else (client_port, server_port)
            flow_id = 1 + flow_offset + lane_index
            forward_port = flow_base + queue
            reverse_port = forward_port + args.queues
            tx_flow, rx_flow = ((reverse_port, forward_port) if server
                                else (forward_port, reverse_port))
            lane = {"role": role, "queue": queue, "qid": qid, "interface": name,
                    "cpu": args.app_cores[lane_index], "server_port": server_port,
                    "tx_udp_port": tx_flow, "local_ip": local, "peer_ip": peer}
            if pair_id:
                lane.update(pair_id=pair_id, netdev=interface.name)
            if args.rx_app_cores:
                lane["rx_app_cpu"] = args.rx_app_cores[lane_index]
            if args.raw:
                lane.update(src_mac=interface.mac, dst_mac=(peer_interface.mac if peer_interface
                                                              else args.peer_mac),
                            rx_flow_id=0 if loopback and args.engine == "dpdk" else flow_id)
            lanes.append(lane)
            if name not in interfaces:
                intf = {"name": name, "address": ((interface.bdf or interface.name)
                                                 if args.raw else local)}
                if not args.raw:
                    uri = f"{args.transport}://{local}"
                    if not args.roce or server:
                        uri += f":{local_port}"
                    intf["socket_config"] = {"mode": role, "local_addr": uri}
                    if args.roce:
                        intf["roce_config"] = {"transport_mode": "RC"}
                    else:
                        intf["socket_config"].update(
                            remote_addr=f"{args.transport}://{peer}:{peer_port}",
                            max_payload_size=socket_payload, retry_connect_s=1,
                        )
                interfaces[name] = intf
            intf = interfaces[name]
            for direction, enabled in (("tx", raw_transmits), ("rx", raw_receives)):
                if args.raw and not enabled:
                    continue
                region_specs = [
                    dict(asdict(region), name=f"{endpoint}_{queue}_{direction}_{index}", access=["local"])
                    for index, region in enumerate(getattr(args, f"{direction}_mr"))
                ]
                if direction == "tx":
                    for region in region_specs:
                        if region["kind"] == "device":
                            region["zero_init"] = True
                lane[direction] = region_specs
                config["memory_regions"].extend(region_specs)
                q = {"name": f"{endpoint}_{direction}_{queue}", "id": qid}
                if not args.roce:
                    q["memory_regions"] = [region["name"] for region in region_specs]
                if direction == "tx" and args.raw and args.pacing_gbps:
                    q["pacing_mbps"] = args.pacing_gbps * 1000
                mode = getattr(args, f"{direction}_poll")
                if mode == "direct":
                    q["poll_mode"] = mode
                else:
                    q.update(cpu_core=getattr(args, f"{direction}_cores")[lane_index],
                             batch_size=args.batch_size)
                    if direction == "rx" and args.raw:
                        q["timeout_us"] = 100
                section = intf.setdefault(direction, {"queues": []})
                section["queues"].append(q)
                if direction == "tx" and hardware and (args.raw or args.roce):
                    # The accurate-send CQ selection puts TX in the same packed
                    # wall-clock format as RX for both raw ibverbs and RoCE.
                    # Perftest sends without WAIT WQEs.
                    section["accurate_send"] = True
                if direction == "rx":
                    if args.transport == "tcp":
                        # SocketEngine takes its I/O CPU from the first RX queue.
                        io_cpu = section["queues"][0].get("cpu_core")
                        lane["tcp_rx_shares_app_cpu"] = io_cpu == lane.get("rx_app_cpu", lane["cpu"])
                    if hardware:
                        section["hardware_timestamps"] = True
                    if args.raw and args.topology != "sw-loopback":
                        section["flow_isolation"] = True
                        section.setdefault("flows", []).append(
                            dict(name=f"{endpoint}_{queue}", id=flow_id,
                                 match={"udp_src": rx_flow, "udp_dst": rx_flow},
                                 action={"type": "queue", "id": qid})
                        )
    config["interfaces"] = list(interfaces.values())
    return {"daqiri": {"cfg": config},
            "perftest": {"test": args.test, "role": args.role, "transport": args.transport,
                         **({"workload": args.gpu_workload} if args.gpu_workload else {}),
                         **({"udp_pacing_gbps": args.pacing_gbps}
                            if args.transport == "udp" and args.pacing_gbps else {}),
                         **({"udp_aligned_phase": True} if args.udp_aligned_phase else {}),
                         "size": frame_size(args, size),
                         "message_size": size if args.raw and args.size_kind == "message" else 0,
                         "named_sender": args.named_sender,
                         "prepared_device_frames": args.prepared_device_frames,
                         "opaque_payload": args.opaque_payload,
                         "batch": 1 if args.tx_poll == "direct" else args.batch_size,
                         "tx_direct": args.tx_poll == "direct", "rx_direct": args.rx_poll == "direct",
                         "bidirectional": args.bidirectional, "hardware": hardware, "rtt": rtt,
                         "direct_roce_rtt": (args.roce and args.test == "lat" and rtt and not hardware
                                             and not args.bidirectional
                                             and args.tx_poll == args.rx_poll == "direct"
                                             and (args.role == "local" or peer_direct_polling)),
                         "hardware_rtt": args.hardware_rtt,
                         "seconds": args.seconds, "warmup_seconds": args.warmup_seconds,
                         "samples": args.samples, "warmup_samples": args.warmup_samples,
                         "realtime_priority": args.realtime_priority or 0,
                         "timeout": args.timeout, "client_ip": args.client_address,
                         "server_ip": args.server_address, "tx_depth": args.tx_depth,
                         "rx_depth": args.rx_depth,
                         "lanes": lanes}}
