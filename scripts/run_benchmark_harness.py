#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Run unpaced raw Ethernet bandwidth sweeps across two cabled local ports."""

from __future__ import annotations

import argparse
import csv
import ctypes
import json
import math
import os
import shutil
import statistics
import subprocess
import sys
from dataclasses import asdict, dataclass
from itertools import product
from pathlib import Path

if __package__:
    from .daqiri_config import load_document, perftest
    from .daqiri_config.profiles import ETHERNET_HEADER_SIZE
else:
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


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--tx-port", required=True, help="sender netdev or PCI BDF")
    parser.add_argument("--rx-port", required=True, help="receiver netdev or PCI BDF")
    parser.add_argument("--engine", choices=("ibverbs", "dpdk"), action="append", required=True,
                        help="engine to run; repeat to compare both")
    parser.add_argument("--packet-size", type=int, action="append", metavar="BYTES",
                        help="L2 frame bytes excluding FCS; repeat for a sweep (default: 1024)")
    parser.add_argument("--seconds", type=int, default=10, help="measurement seconds (default: 10)")
    parser.add_argument("--warmup-seconds", type=int, default=2, help="warmup seconds (default: 2)")
    parser.add_argument("--repeats", type=int, default=1, help="runs per engine and size (default: 1)")
    parser.add_argument("--queues", type=int, default=1, help="queue pairs per run (default: 1)")
    parser.add_argument("--batch-size", type=int, default=perftest.BW_DEFAULT_BATCH_SIZE,
                        help="indirect poller batch size (default: %(default)s)")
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
    args = parser.parse_args(argv)
    args.packet_size = args.packet_size or [1024]
    if args.tx_port == args.rx_port:
        parser.error("--tx-port and --rx-port must identify distinct PCI ports")
    if len(set(args.engine)) != len(args.engine) or len(set(args.packet_size)) != len(args.packet_size):
        parser.error("engine and packet size selections must be distinct")
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    if not all(64 <= size <= perftest.RAW_MAX_FRAME_SIZE for size in args.packet_size):
        parser.error(f"--packet-size must be in 64..{perftest.RAW_MAX_FRAME_SIZE}")
    if not 1 <= args.batch_size <= 65535:
        parser.error("--batch-size must be in 1..65535")
    return args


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
        except (OSError, ValueError) as exc:
            ports[direction] = {"error": str(exc)}
    return ports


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


def build_plan(args, launcher: list[str], output: Path, memory: MemoryChoice) -> dict:
    ports = discover_port_mtus(args)
    common = launcher + ["bw", "--transport", "raw", "--topology", "same-host", "--role", "local",
                         "--client-interface", args.tx_port, "--server-interface", args.rx_port]
    for option in ("queues", "seconds", "warmup_seconds", "batch_size", "master_core",
                   "app_cores", "tx_cores", "rx_cores"):
        value = getattr(args, option)
        if value is not None:
            common += ["--" + option.replace("_", "-"), str(value)]
    if args.build_dir:
        common += ["--build-dir", str(args.build_dir.resolve())]

    attempts = []
    for engine, size, repeat in product(args.engine, args.packet_size, range(1, args.repeats + 1)):
        name = f"{engine}-{size}B-r{repeat:03}"
        command = common + ["--engine", engine, "--packet-size", str(size)]
        regions = {direction: memory_regions(args, engine, direction, size, memory, port.get("mtu"))
                   for direction, port in ports.items()}
        for direction, segments in regions.items():
            for segment in segments:
                command += [f"--{direction}-mr", segment]
        attempts.append({
            "attempt": name, "engine": engine, "packet_size": size, "repetition": repeat,
            "queues": args.queues, "memory_regions": regions,
            "validation_argv": command + ["--dry-run"],
            "perftest_argv": command + ["--json", str(output / name / "perftest.json")],
        })
    return {
        "schema": 1, "test": "bandwidth", "transport": "raw", "topology": "same-host",
        "offered_load": "unpaced", "tx_port": args.tx_port, "rx_port": args.rx_port,
        "seconds": args.seconds, "warmup_seconds": args.warmup_seconds, "queues": args.queues,
        "memory": asdict(memory), "ports": ports, "attempts": attempts,
    }


def json_text(value) -> str:
    return json.dumps(value, indent=2, allow_nan=False) + "\n"


def dry_run(plan: dict) -> int:
    print(json_text(plan), end="", flush=True)
    failed = False
    for attempt in plan["attempts"]:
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


def summarize_report(report_path: Path, attempt: dict) -> dict:
    report = json.loads(report_path.read_text(encoding="utf-8"))
    case, = report["cases"]
    if (report["engine"] != attempt["engine"] or report["role"] != "local"
            or case["size_kind"] != "packet" or case["frame_size"] != attempt["packet_size"]):
        raise ValueError("perftest JSON does not match this engine, role and packet size")
    version = ", ".join(dict.fromkeys(peer["daqiri_version"] for peer in case["participants"]))
    row = {"path": case["path"], "daqiri_version": version}
    intervals = set()
    for direction, role, kind in (("tx", "client", "submitted"), ("rx", "server", "received")):
        lanes = [lane for lane in case["measurements"] if lane["kind"] == kind
                 and lane["direction"] == "client->server"]
        if sorted(lane["queue"] for lane in lanes) != list(range(attempt["queues"])):
            raise ValueError(f"perftest JSON has missing or duplicate {direction.upper()} measurement queues")
        intervals.update(lane["seconds"] for lane in lanes)
        for metric in APPLICATION_METRICS:
            value = sum(lane[metric] for lane in lanes)
            if not math.isfinite(value) or value < 0:
                raise ValueError(f"perftest JSON has an invalid {direction.upper()} {metric} total")
            row[f"{direction}_{metric}"] = value

        counter = next((entry for entry in case["counters"] if role in entry["endpoint_roles"]), {})
        delta = counter.get("phy_packet_delta", {}).get(f"{direction}_packets_phy")
        if delta is not None and (type(delta) is not int or delta < 0):
            raise ValueError(f"perftest JSON has an invalid {direction.upper()} PHY packet delta")
        row[f"{direction}_phy_packets_delta"] = delta
        rates = counter.get("stable_gbps_samples", {}).get(f"{direction}_bytes_phy", [])
        row[f"{direction}_phy_samples"] = len(rates)
        if rates:
            if not all(math.isfinite(rate) and rate >= 0 for rate in rates):
                raise ValueError(f"perftest JSON has invalid {direction.upper()} PHY rate samples")
            row[f"{direction}_phy_median_gbps"] = statistics.median(rates)
    seconds, = intervals
    if not math.isfinite(seconds) or seconds <= 0:
        raise ValueError("perftest JSON has an invalid measurement interval")
    return row | {"measurement_seconds": seconds}


def run_logged(argv: list[str], stdout: Path, stderr: Path) -> int:
    with stdout.open("wb") as out, stderr.open("wb") as err:
        return subprocess.run(argv, stdout=out, stderr=err, check=False).returncode


def require_prepared_mtu(configuration: Path, attempt: dict, tx_port: str, rx_port: str) -> None:
    config = load_document(configuration)["daqiri"]["cfg"]
    interfaces = {entry["name"]: entry for entry in config["interfaces"]}
    buffer_sizes = {region["name"]: region["buf_size"] for region in config["memory_regions"]}
    for role, direction, binding in (("client", "tx", tx_port), ("server", "rx", rx_port)):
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
    row = {key: attempt[key] for key in ("attempt", "engine", "packet_size", "repetition", "queues")}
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
        if not row["perftest_exit_code"] or report.exists():
            try:
                measurements = summarize_report(report, attempt)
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


def run_plan(plan: dict, output: Path) -> int:
    try:
        output.mkdir(parents=True)
    except FileExistsError as exc:
        raise ValueError(f"results directory already exists: {output}; choose a new --output-dir") from exc
    (output / "plan.json").write_text(json_text(plan), encoding="utf-8")
    failed = False
    with (output / "summary.csv").open("w", encoding="utf-8", newline="") as csv_out:
        writer = csv.DictWriter(csv_out, fieldnames=SUMMARY_COLUMNS)
        writer.writeheader()
        for attempt in plan["attempts"]:
            directory = output / attempt["attempt"]
            print(f"Running {attempt['attempt']}", file=sys.stderr, flush=True)
            row = run_attempt(attempt, directory, plan["tx_port"], plan["rx_port"])
            writer.writerow(row)
            csv_out.flush()
            if row["status"] != "completed":
                failed = True
                print(f"{attempt['attempt']}: {row['error']} ({directory})", file=sys.stderr)
            if row["status"] == "interrupted":
                return 130
    print(f"Results written to {output}", file=sys.stderr)
    return int(failed)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        launcher = launcher_argv(args)
        output = args.output_dir.resolve()
        memory = (MemoryChoice(None, 0, "both memory layouts explicitly overridden")
                  if args.tx_mr and args.rx_mr else detect_memory())
        print(f"Payload memory: {memory.reason}", file=sys.stderr, flush=True)
        plan = build_plan(args, launcher, output, memory)
        return dry_run(plan) if args.dry_run else run_plan(plan, output)
    except (OSError, ValueError) as exc:
        print(f"benchmark harness: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
