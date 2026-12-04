# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

import contextlib
import csv
import importlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path
from textwrap import dedent

import pytest

from scripts import run_benchmark_harness as harness

ORIGINAL_READ_IP_ROUTE = harness.read_ip_route


@pytest.fixture
def launcher(tmp_path, monkeypatch):
    fake = tmp_path / "fake perftest.py"
    fake.write_text(dedent('''\
        import json
        import os
        import sys
        from pathlib import Path

        args = sys.argv[1:]
        with open(os.environ["HARNESS_TEST_TRACE"], "a", encoding="utf-8") as trace:
            trace.write(json.dumps(args) + "\\n")

        def value(option):
            return args[args.index(option) + 1]

        size = int(value("--packet-size"))
        if "--dry-run" in args:
            print("checking native configuration", file=sys.stderr)
            if size == 65:
                sys.exit(5)
            engine = value("--engine")
            interfaces = []
            regions = []
            for direction, role, bdf in (("tx", "client", "0000:01:00.0"),
                                         ("rx", "server", "0000:01:00.1")):
                flag = f"--{direction}-mr"
                widths = [int(args[i + 1].split(":")[1]) for i, arg in enumerate(args) if arg == flag]
                if not widths:
                    widths = [max(size, 1024) if direction == "rx" and engine == "ibverbs" else size]
                names = [f"{direction}_{i}" for i in range(len(widths))]
                regions.extend({"name": name, "buf_size": width} for name, width in zip(names, widths))
                interfaces.append({"name": role, "address": bdf,
                                   direction: {"queues": [{"memory_regions": names}]}})
            print("daqiri: " + json.dumps({"cfg": {"engine": engine, "interfaces": interfaces,
                                                   "memory_regions": regions}}))
            sys.exit(0)

        print("worker stdout")
        print("worker stderr", file=sys.stderr)
        if size == 67:
            sys.exit(0)
        path = Path(value("--json"))
        if size == 68:
            path.write_text("{")
            sys.exit(0)

        rows = [
            {"kind": kind, "queue": queue, "direction": "client->server", "seconds": 2.5,
             "packets": packets, "bytes": packets * size, "errors": queue,
             "gbps": packets * size * 8 / 2.5e9, "messages_per_second": packets / 2.5,
             "drain_packets": drain, "drain_bytes": drain * size}
            for queue in range(int(value("--queues")))
            for kind, packets, drain in (("submitted", 100, 0), ("received", 85, 7))
        ]
        counters = [
            {"endpoint_roles": ["server"], "phy_packet_delta": {"rx_packets_phy": 175},
             "stable_gbps_samples": {"rx_bytes_phy": [10.1, 13.1], "tx_bytes_phy": [55]}},
            {"endpoint_roles": ["client"], "phy_packet_delta": {"tx_packets_phy": 200},
             "stable_gbps_samples": {"tx_bytes_phy": [11, 12, 19], "rx_bytes_phy": [90]}},
        ] if size != 69 else []
        if size in (70, 71):
            counters[1]["phy_packet_delta"]["tx_packets_phy"] = float("nan") if size == 70 else "1e309"
        case = {"frame_size": size, "size_kind": "packet", "measurements": rows,
                "counters": counters, "path": "example path",
                "participants": [{"daqiri_version": "test-2026"}]}
        result = {"engine": value("--engine"), "role": "local", "cases": [case]}
        if "--workload" in args:
            window = int(value("--workload-window-packets"))
            length = int(value("--workload-fft-len"))
            result["settings"] = {"workload": {"kind": value("--workload"), "window_packets": window,
                                               "fft_len": length}}
            for row in rows:
                if row["kind"] == "received":
                    windows, partial = divmod(row["packets"], window)
                    payload = window * (size - 42)
                    row["workload"] = {"windows": windows, "partial_packets": partial,
                                       "payload_bytes": windows * payload,
                                       "input_bytes": windows * (payload // (length * 8)) * length * 8}
        report = json.dumps(result)
        path.write_text(report.replace('"1e309"', '1e309'))
        sys.exit(6 if size == 66 else 0)
        '''), encoding="utf-8")
    trace = tmp_path / "calls.jsonl"
    monkeypatch.setenv("HARNESS_TEST_TRACE", str(trace))
    sysfs = tmp_path / "sys"
    endpoints = {
        "enp1s0f0": harness.perftest.Interface("enp1s0f0", "0000:01:00.0"),
        "0000:01:00.1": harness.perftest.Interface("enp1s0f1", "0000:01:00.1"),
    }
    for endpoint in endpoints.values():
        link = sysfs / "class/net" / endpoint.name
        link.mkdir(parents=True)
        (link / "mtu").write_text("1500")
    monkeypatch.setattr(harness, "SYSFS", sysfs)
    monkeypatch.setattr(harness.perftest, "resolve_interface",
                        lambda name, **_kwargs: endpoints[name])
    return fake, trace


def harness_args(launcher, output):
    return ["--perftest", str(launcher), "--output-dir", str(output),
            "--tx-port", "enp1s0f0", "--rx-port", "0000:01:00.1", "--engine", "ibverbs"]


def option_values(command, option):
    return [command[index + 1] for index, value in enumerate(command) if value == option]


def fake_latency_results(argv, role, transport, size, participants):
    samples = int(option_values(argv, "--samples")[0])
    queues = int(option_values(argv, "--queues")[0])
    software = {"samples": samples - 1, "min_ns": 10, "median_ns": 12.5,
                "p95_ns": 16, "p99_ns": 18, "max_ns": 20}
    hardware = {"samples": samples - 1, "min_ns": -9, "median_ns": -3.5,
                "p95_ns": -2, "p99_ns": 0, "max_ns": 3}
    measurements = [{"direction": "client->server", "queue": queue, "timeouts": 1,
                     "software_method": "tx_submit_to_rx_delivery" if transport == "raw" else "application_rtt",
                     "software": software, "hardware_method": "rx_hw_minus_tx_cqe" if queue == 0 else None,
                     "hardware": hardware if queue == 0 else {"samples": 0}} for queue in range(queues)]
    if size == 67 and role == "client":
        measurements[0]["software"] = software | {"max_ns": 21}
    if size == 67 and role == "local":
        measurements[0]["timeouts"] = 0
    settings = {"test": "lat", "transport": transport, "queues": queues, "samples": samples,
                "warmup_samples": int(option_values(argv, "--warmup-samples")[0]), "bidirectional": False}
    case = {"size": size, "size_kind": "packet" if transport == "raw" else "message", "path": None,
            "measurements": measurements, "counters": [], "participants": participants}
    if transport == "raw":
        case["frame_size"] = size
    if role == "client":
        measurements.reverse()
        participants.reverse()
    engine = option_values(argv, "--engine") or ["ibverbs" if transport == "roce" else "socket"]
    Path(option_values(argv, "--json")[0]).write_text(json.dumps({
        "settings": settings, "role": role, "engine": engine[0], "cases": [case],
    }))
    Path(option_values(argv, "--samples-csv")[0]).write_text("size,direction,queue,software_ns\n"
                                                            f"{size},client->server,0,10\n")


def test_dry_run_validates_each_matrix_cell_without_creating_output(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    output = tmp_path / "results with spaces"
    monkeypatch.setattr(harness, "system_model", lambda: "")
    monkeypatch.setattr(harness, "cuda_devices", lambda: [harness.CudaDevice(0, "NVIDIA GB10", True, False)])
    args = harness_args(fake, output) + [
        "--engine", "dpdk", "--packet-size", "64", "--packet-size", "4096", "--repeats", "2",
        "--batch-size", "8192", "--warmup-seconds", "3", "--seconds", "15", "--queues", "2",
        "--master-core", "0", "--app-cores", "1,2,3,4", "--tx-cores", "5,6", "--rx-cores", "7,8",
        "--dry-run",
    ]
    assert harness.main(args) == 0
    assert not output.exists()
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert [(option_values(call, "--engine")[0], option_values(call, "--packet-size")[0])
            for call in calls] == [(engine, size) for engine in ("ibverbs", "dpdk")
                                   for size in ("64", "4096") for _ in range(2)]
    for call in calls:
        assert call[:7] == ["bw", "--transport", "raw", "--topology", "same-host", "--role", "local"]
        assert "--dry-run" in call and "--json" not in call
        assert "--samples" not in call and "--samples-csv" not in call
        assert option_values(call, "--client-interface") == ["enp1s0f0"]
        assert option_values(call, "--server-interface") == ["0000:01:00.1"]
        assert option_values(call, "--master-core") == ["0"]
        assert option_values(call, "--app-cores") == ["1,2,3,4"]
        assert option_values(call, "--tx-cores") == ["5,6"]
        assert option_values(call, "--rx-cores") == ["7,8"]
        assert option_values(call, "--warmup-seconds") == ["3"]
        assert option_values(call, "--seconds") == ["15"]
        assert option_values(call, "--queues") == ["2"]
    assert option_values(calls[0], "--rx-mr") == ["host_pinned:1024:16384:0"]
    assert option_values(calls[4], "--tx-mr") == ["host_pinned:1518:40960:0"]
    captured = capsys.readouterr()
    assert '"offered_load": "unpaced"' in captured.out
    assert '"perftest_argv"' in captured.out
    assert 'daqiri: {"cfg": {"engine": "dpdk"' in captured.out
    assert "checking native configuration" in captured.err


def test_receive_workload_is_forwarded_and_summarized(launcher, tmp_path, monkeypatch):
    fake, trace = launcher
    output = tmp_path / "workload"
    monkeypatch.setattr(harness, "system_model", lambda: "")
    monkeypatch.setattr(harness, "cuda_devices", lambda: [harness.CudaDevice(0, "NVIDIA GB10", True, False)])
    args = harness_args(fake, output) + [
        "--packet-size", "1024", "--queues", "2", "--workload", "fft",
        "--workload-window-packets", "32", "--workload-fft-len", "64",
    ]
    assert harness.main(args) == 0
    validation, run = [json.loads(line) for line in trace.read_text().splitlines()]
    for command in (validation, run):
        assert option_values(command, "--workload") == ["fft"]
        assert option_values(command, "--workload-window-packets") == ["32"]
        assert option_values(command, "--workload-fft-len") == ["64"]
    plan = json.loads((output / "plan.json").read_text())
    assert plan["offered_load"] == "unpaced"
    assert plan["workload"] == {"kind": "fft", "window_packets": 32, "fft_len": 64}
    with (output / "summary.csv").open() as stream:
        row, = csv.DictReader(stream)
    assert row["workload_kind"] == "fft"
    assert row["workload_window_packets"] == "32"
    assert row["workload_fft_len"] == "64"
    assert row["workload_gemm_dim"] == ""
    assert row["rx_workload_windows"] == "4"
    assert row["rx_workload_partial_packets"] == "42"
    assert int(row["rx_workload_payload_bytes"]) == 4 * 32 * 982
    assert int(row["rx_workload_input_bytes"]) == 4 * (32 * 982 // 512) * 512


@pytest.mark.parametrize(("corruption", "error"), [
    ({"windows": 0}, "inconsistent GPU workload"),
    ({"windows": True}, "missing or invalid GPU workload"),
    ({"partial_packets": 32}, "inconsistent GPU workload"),
    ({"partial_packets": 19}, "inconsistent GPU workload"),
    ({"payload_bytes": 1}, "inconsistent GPU workload"),
    ({"input_bytes": 1}, "inconsistent GPU workload"),
])
def test_harness_rejects_untrustworthy_workload_results(corruption, error):
    workload = {"kind": "gemm", "window_packets": 32, "gemm_dim": 64}
    stats = {"windows": 2, "partial_packets": 21, "payload_bytes": 64 * 982,
             "input_bytes": 2 * 64**2 * 4}
    lane = {"packets": 85, "workload": stats | corruption}
    with pytest.raises(ValueError, match=error):
        harness.summarize_workload([lane], workload, 982)


def test_harness_rejects_a_workload_in_mixed_engine_sweep(tmp_path):
    args = harness_args("perftest", tmp_path / "unused")
    with pytest.raises(SystemExit) as exit:
        harness.parse_args([*args, "--engine", "dpdk", "--workload", "fft"])
    assert exit.value.code == 2


def test_igx_device_memory_and_explicit_regions_take_precedence(launcher, tmp_path, monkeypatch):
    fake, trace = launcher
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "system_model", lambda: "NVIDIA IGX Thor")
    monkeypatch.setattr(harness, "cuda_devices", lambda: [
        harness.CudaDevice(0, "Integrated GPU", True, False),
        harness.CudaDevice(1, "Discrete GPU", False, True),
    ])
    args = harness_args(fake, output) + ["--engine", "dpdk", "--packet-size", "64", "--dry-run"]
    assert harness.main(args) == 0
    tx_override = ["--tx-mr", "host_pinned:43:24576:0", "--tx-mr", "device:21:24576:1"]
    assert harness.main(args + tx_override) == 0
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert option_values(calls[0], "--tx-mr") == ["device:64:4096:1"]
    assert option_values(calls[0], "--rx-mr") == ["device:1024:4096:1"]
    assert option_values(calls[1], "--tx-mr") == ["huge:42:24576", "device:1476:24576:1"]
    assert option_values(calls[1], "--rx-mr") == ["device:1518:24576:1"]
    assert option_values(calls[2], "--tx-mr") == option_values(tx_override, "--tx-mr")
    assert option_values(calls[3], "--tx-mr") == option_values(tx_override, "--tx-mr")
    assert option_values(calls[3], "--rx-mr") == option_values(calls[1], "--rx-mr")


@pytest.mark.parametrize("dma_result,dma_supported,expected_kind", [
    (0, 1, "device"),
    (0, 0, None),
    (1, 0, None),
])
def test_igx_auto_device_memory_requires_dma_buf(monkeypatch, dma_result, dma_supported, expected_kind):
    class CudaDriver:
        def cuInit(self, _flags):
            return 0

        def cuDeviceGetCount(self, count):
            count._obj.value = 1
            return 0

        def cuDeviceGet(self, device, ordinal):
            device._obj.value = ordinal
            return 0

        def cuDeviceGetName(self, name, _size, _device):
            name.value = b"Discrete GPU"
            return 0

        def cuDeviceGetAttribute(self, value, code, _device):
            if code == 124:  # CUDA DMA-BUF capability.
                value._obj.value = dma_supported
                return dma_result
            value._obj.value = int(code == 116)  # Generic GPUDirect RDMA is supported.
            return 0

    monkeypatch.setattr(harness, "system_model", lambda: "NVIDIA IGX Thor")
    monkeypatch.setattr(harness.ctypes, "CDLL", lambda _library: CudaDriver())
    memory = harness.detect_memory()
    assert memory.kind == expected_kind
    if expected_kind is None:
        assert "no CUDA-visible discrete GPU reported DMA-BUF support" in memory.reason


def test_unrecognized_gpu_leaves_memory_defaults_to_the_engine(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    monkeypatch.setattr(harness, "system_model", lambda: "")
    monkeypatch.setattr(harness, "cuda_devices", lambda: [harness.CudaDevice(0, "Other GPU", False, True)])
    args = harness_args(fake, tmp_path / "results") + [
        "--engine", "dpdk", "--rx-mr", "host_pinned:1024:25000", "--dry-run",
    ]
    assert harness.main(args) == 0
    ibverbs, dpdk = [json.loads(line) for line in trace.read_text().splitlines()]
    assert "--tx-mr" not in ibverbs
    assert option_values(dpdk, "--tx-mr") == ["huge:1518:24576:0"]
    for call in (ibverbs, dpdk):
        assert option_values(call, "--rx-mr") == ["host_pinned:1024:25000"]
    assert "could not be established" in capsys.readouterr().err


def test_attempts_preserve_validation_traffic_failures_and_results(launcher, tmp_path, monkeypatch):
    fake, trace = launcher
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(None, 0, "unknown GPU"))
    args = harness_args(fake, output) + ["--queues", "2"]
    for size in (64, 65, 66, 67, 68, 70, 71, 69):
        args += ["--packet-size", str(size)]
    assert harness.main(args) == 1
    assert not (output / "latency.csv").exists()
    with (output / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert [row["status"] for row in rows] == [
        "completed", "validation_failed", "run_failed", "report_invalid",
        "report_invalid", "report_invalid", "report_invalid", "completed",
    ]
    success = rows[0]
    assert success["daqiri_version"] == "test-2026"
    assert success["measurement_seconds"] == "2.5"
    assert success["tx_packets"] == "200"
    assert success["rx_packets"] == "170"
    assert success["rx_drain_packets"] == "14"
    assert success["rx_drain_bytes"] == str(14 * 64)
    assert success["tx_messages_per_second"] == "80.0"
    assert float(success["rx_gbps"]) == pytest.approx(170 * 64 * 8 / 2.5e9)
    assert success["rx_errors"] == "1"
    assert success["tx_phy_packets_delta"] == "200"
    assert success["rx_phy_packets_delta"] == "175"
    assert success["tx_phy_median_gbps"] == "12"
    assert success["rx_phy_median_gbps"] == "11.6"
    assert success["path"] == "example path"
    for row in rows[5:7]:
        assert "invalid TX PHY packet delta" in row["error"]
    assert rows[-1]["tx_phy_packets_delta"] == rows[-1]["tx_phy_median_gbps"] == ""
    assert rows[-1]["tx_phy_samples"] == "0"
    assert rows[1]["validation_exit_code"] == "5"
    assert rows[1]["perftest_exit_code"] == ""
    assert rows[2]["perftest_exit_code"] == "6"
    assert rows[2]["rx_packets"] == "170"
    assert not (output / "ibverbs-65B-r001/stdout.log").exists()
    assert (output / "ibverbs-65B-r001/validation.stderr.log").is_file()
    assert (output / "ibverbs-68B-r001/perftest.json").read_text() == "{"

    attempt = output / "ibverbs-64B-r001"
    record = json.loads((attempt / "attempt.json").read_text())
    assert record["validation_exit_code"] == record["perftest_exit_code"] == 0
    assert record["perftest_argv"][-1] == str(attempt / "perftest.json")
    assert record["validation_argv"][-1] == "--dry-run"
    assert "daqiri:" in (attempt / "configuration.yaml").read_text()
    assert "worker stdout" in (attempt / "stdout.log").read_text()
    assert "worker stderr" in (attempt / "stderr.log").read_text()
    assert len(json.loads((attempt / "perftest.json").read_text())["cases"][0]["measurements"]) == 4
    calls = trace.read_text()
    assert len(calls.splitlines()) == 15
    assert harness.main(args) == 1
    assert trace.read_text() == calls


def test_latency_raw_matrix_validates_each_size_and_repetition(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    assert harness.main(harness_args(fake, output) + [
        "--test", "lat", "--engine", "dpdk", "--packet-size", "64", "--packet-size", "1024", "--repeats", "2",
        "--tx-poll", "indirect", "--rx-cores", "4", "--realtime-priority", "80", "--dry-run",
    ]) == 0
    assert not output.exists()
    plan, _ = json.JSONDecoder().raw_decode(capsys.readouterr().out)
    assert plan["test"] == "latency"
    assert plan["timeout"] == 5
    assert "seconds" not in plan
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert len(calls) == 8
    assert [entry["attempt"] for entry in plan["attempts"]] == [
        f"{engine}-{size}B-r{repeat:03}" for engine in ("ibverbs", "dpdk")
        for size in (64, 1024) for repeat in (1, 2)
    ]
    for call, attempt in zip(calls, plan["attempts"]):
        assert call[0] == "lat"
        assert option_values(call, "--batch-size") == ["1"]
        assert option_values(call, "--samples") == ["10000"]
        assert option_values(call, "--warmup-samples") == ["1000"]
        assert option_values(call, "--realtime-priority") == ["80"]
        assert option_values(call, "--tx-poll") == option_values(call, "--rx-poll") == ["indirect"]
        assert "--seconds" not in call and "--samples-csv" not in call
        assert option_values(attempt["perftest_argv"], "--samples-csv") == [
            str(output / attempt["attempt"] / "samples.csv")
        ]


def test_latency_raw_attempts_preserve_methods_and_status(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    output = tmp_path / "results"
    original = harness.run_logged
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(None, 0, "unknown GPU"))

    def run(argv, stdout, stderr):
        if "--dry-run" in argv:
            return original(argv, stdout, stderr)
        size = int(option_values(argv, "--packet-size")[0])
        assert "--tx-poll" not in argv and "--rx-poll" not in argv
        stdout.touch()
        stderr.touch()
        if size == 66:
            return 6
        fake_latency_results(argv, "local", "raw", size, [{"daqiri_version": "test-2026"}])
        return 0

    monkeypatch.setattr(harness, "run_logged", run)
    args = harness_args(fake, output) + ["--test", "lat", "--samples", "5", "--warmup-samples", "0", "--queues", "2"]
    for size in (64, 65, 66, 67):
        args += ["--packet-size", str(size)]
    assert harness.main(args) == 1
    with (output / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert [row["status"] for row in rows] == ["completed", "validation_failed", "run_failed", "report_invalid"]
    assert rows[0]["wire_evidence"] == "unverified" and rows[0]["path"] == "wire path unverified"
    assert rows[0]["tx_phy_packets_delta"] == rows[0]["measurement_seconds"] == ""
    assert "samples and timeouts" in rows[3]["error"]
    with (output / "latency.csv").open(newline="") as stream:
        first, second = csv.DictReader(stream)
    assert first["queue"] == "0" and second["queue"] == "1"
    assert first["software_method"] == "tx_submit_to_rx_delivery"
    assert first["hardware_method"] == "rx_hw_minus_tx_cqe"
    assert first["hardware_min_ns"] == "-9" and first["hardware_median_ns"] == "-3.5"
    assert second["hardware_samples"] == "0" and second["hardware_method"] == second["hardware_min_ns"] == ""
    assert first["timeouts"] == "1" and first["software_samples"] == "4"
    assert (output / "ibverbs-64B-r001" / "samples.csv").is_file()


def test_failed_dry_run_continues_other_validations(launcher, tmp_path, capsys):
    fake, trace = launcher
    output = tmp_path / "results"
    args = harness_args(fake, output) + [
        "--packet-size", "65", "--packet-size", "66", "--dry-run",
        "--tx-mr", "host_pinned:1024:4096", "--rx-mr", "host_pinned:1024:4096",
    ]
    assert harness.main(args) == 1
    assert not output.exists()
    assert len(trace.read_text().splitlines()) == 2
    assert "validation failed (exit 5)" in capsys.readouterr().err


@pytest.mark.parametrize("engine,size,tx_mtu,tx_regions,diagnostic", [
    ("ibverbs", 64, 1500, ["host_pinned:1000:4096", "host_pinned:1000:4096"],
     "TX netdev enp1s0f0 has MTU 1500, requires at least 1986 for the 2000-byte queue memory layout"),
    ("ibverbs", 4096, 9000, [],
     "RX netdev enp1s0f1 has MTU 1500, requires at least 4082 for the 4096-byte Ethernet frame"),
    ("dpdk", 4096, 9000, [],
     "RX netdev enp1s0f1 has MTU 1500, requires at least 4082 for the 4096-byte Ethernet frame"),
    ("dpdk", 64, 1500, ["huge:64:24576"],
     "64-byte DPDK queue capacity would set MTU 68"),
    ("dpdk", 64, 1500, ["huge:2000:24576"],
     "2000-byte DPDK queue capacity would set MTU 1982"),
])
def test_unprepared_mtu_retains_validation_and_skips_traffic(
        launcher, tmp_path, monkeypatch, engine, size, tx_mtu, tx_regions, diagnostic):
    fake, trace = launcher
    output = tmp_path / "results"
    (harness.SYSFS / "class/net/enp1s0f0/mtu").write_text(str(tx_mtu))
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(None, 0, "unknown GPU"))
    args = harness_args(fake, output)
    args[-1] = engine
    args += ["--packet-size", str(size)]
    for region in tx_regions:
        args += ["--tx-mr", region]
    assert harness.main(args) == 1
    attempts = [json.loads(line) for line in trace.read_text().splitlines()]
    assert len(attempts) == 1 and "--dry-run" in attempts[0]
    with (output / "summary.csv").open(newline="") as stream:
        row, = list(csv.DictReader(stream))
    assert row["status"] == "preflight_failed"
    assert row["validation_exit_code"] == "0"
    assert row["perftest_exit_code"] == ""
    assert diagnostic in row["error"]
    attempt = output / f"{engine}-{size}B-r001"
    assert (attempt / "configuration.yaml").is_file()
    assert diagnostic in json.loads((attempt / "attempt.json").read_text())["error"]
    assert not (attempt / "stdout.log").exists()


def test_dpdk_pads_default_capacity_to_each_port_mtu(launcher, tmp_path, monkeypatch):
    fake, trace = launcher
    output = tmp_path / "results"
    (harness.SYSFS / "class/net/enp1s0f1/mtu").write_text("9000")
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(None, 0, "unknown GPU"))
    args = harness_args(fake, output)
    args[-1] = "dpdk"
    assert harness.main(args + ["--packet-size", "64"]) == 0
    check, run = [json.loads(line) for line in trace.read_text().splitlines()]
    for call in (check, run):
        assert option_values(call, "--tx-mr") == ["huge:1518:24576:0"]
        assert option_values(call, "--rx-mr") == ["huge:9018:24576:0"]
        assert option_values(call, "--packet-size") == ["64"]
    ports = json.loads((output / "plan.json").read_text())["ports"]
    assert ports["tx"]["mtu"] == 1500
    assert ports["rx"]["mtu"] == 9000


def ip_args(launcher, output, *transports):
    return ["--perftest", str(launcher), "--output-dir", str(output), "--tx-port", "eth0", "--rx-port", "eth0",
            "--tx-netns", "sender", "--rx-netns", "receiver", "--tx-address", "192.0.2.1",
            "--rx-address", "192.0.2.2", *(flag for name in transports for flag in ("--transport", name))]


@pytest.fixture
def ip_peers(tmp_path, monkeypatch):
    launcher = tmp_path / "peer.py"
    launcher.touch()
    calls = []

    def inspect(endpoint, peer):
        sender = endpoint["namespace"] == "sender"
        return endpoint | {"mtu": 1500, "bdf": f"0000:01:00.{int(sender)}",
                           "namespace_id": endpoint["namespace"], "route": {"dev": "eth0", "dst": peer}}

    def route(endpoint, peer, *selectors):
        return {"dev": "eth0", "dst": peer}

    def run(commands, directory, prefix, timeout):
        codes = dict.fromkeys(commands, 0)
        calls.append(commands)
        for role, argv in commands.items():
            assert argv[:4] == ["ip", "netns", "exec", "sender" if role == "client" else "receiver"]
            role_dir = directory / role
            transport, = option_values(argv, "--transport")
            size = int(option_values(argv, "--message-size")[0])
            if prefix == "validation":
                (role_dir / "validation.stderr.log").touch()
                local_role, remote_role = ("client", "server") if role == "client" else ("server", "client")
                queues = int(option_values(argv, "--queues")[0])
                interfaces = [{"socket_config": {
                    f"{direction}_addr": f"{transport}://{option_values(argv, f'--{peer}-address')[0]}:"
                    f"{int(option_values(argv, f'--{peer}-port')[0]) + queue}"
                    for direction, peer in (("local", local_role), ("remote", remote_role))}}
                    for queue in range(queues)]
                (role_dir / "validation.stdout.log").write_text(
                    f"daqiri: {json.dumps({'cfg': {'interfaces': interfaces}})}\nperftest:\n  role: {role}\n")
                continue
            if size == 65:
                codes[role] = 7 if role == "client" else -15
                continue
            participants = [{"role": peer, "daqiri_version": "test-2026", "interfaces": {peer: "eth0"}}
                            for peer in ("server", "client")]
            if "lat" in argv:
                fake_latency_results(argv, role, transport, size, participants)
                continue
            measurements = [
                {"kind": kind, "queue": 0, "direction": "client->server", "seconds": seconds,
                 "packets": packets, "bytes": packets * size, "errors": 0,
                 "gbps": packets * size * 8 / (seconds * 1e9), "messages_per_second": packets / seconds,
                 "drain_packets": 0, "drain_bytes": 0}
                for kind, packets, seconds in (("submitted", 100, 3), ("received", 90, 2.5))
            ]
            if size == 67 and role == "client":
                measurements[0]["errors"] = 1
            counters = [{"endpoint_roles": [peer], "phy_packet_delta": {f"{direction}_packets_phy": 3},
                         "stable_gbps_samples": {f"{direction}_bytes_phy": [10, 12]} if size != 68 else {}}
                        for peer, direction in (("server", "rx"), ("client", "tx"))]
            if role == "client":
                measurements.reverse()
                counters.reverse()
                participants.reverse()
            report = {"role": role, "engine": "ibverbs" if transport == "roce" else "socket",
                      "settings": {"transport": transport},
                      "cases": [{"size": size, "size_kind": "message", "measurements": measurements,
                                 "path": "physical path verified by directional PHY counters",
                                 "counters": counters, "participants": participants}]}
            (role_dir / "perftest.json").write_text(json.dumps(report))
        return harness.PeerStatuses(codes, "perftest failed" if any(codes.values()) else None, False)

    monkeypatch.setattr(harness, "inspect_ip_port", inspect)
    monkeypatch.setattr(harness, "read_ip_route", route)
    monkeypatch.setattr(harness, "run_ip_commands", run)
    return launcher, calls


@pytest.mark.parametrize("memory", ["host_pinned", "device"])
def test_ip_dry_run_uses_transport_memory_and_role_controls(ip_peers, tmp_path, monkeypatch, capsys, memory):
    launcher, calls = ip_peers
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(memory, 1, "test"))
    args = ip_args(launcher, output, "roce", "tcp", "udp") + [
        "--message-size", "1200", "--dry-run", "--tx-app-cores", "4", "--rx-app-cores", "5",
        "--tx-cores", "6", "--rx-cores", "7", "--rx-depth", "64", "--tx-depth", "256",
        "--control-port", "22222", "--client-port", "21000", "--server-port", "22000", "--peer-timeout", "8",
    ]
    assert harness.main(args) == 0
    assert not output.exists()
    assert [next(iter(call)) for call in calls] == ["server", "client"] * 3
    for call in calls:
        (role, argv), = call.items()
        assert "--dry-run" in argv and "--json" not in argv
        assert option_values(argv, "--message-size") == ["1200"]
        assert option_values(argv, "--control") == ["192.0.2.2:22222"]
        assert option_values(argv, "--client-port") == ["21000"]
        assert option_values(argv, "--server-port") == ["22000"]
        assert option_values(argv, "--peer-timeout") == ["8"]
        assert option_values(argv, "--app-cores") == ["4" if role == "client" else "5"]
        if option_values(argv, "--transport") == ["roce"]:
            assert option_values(argv, "--default-roce-memory") == [f"{memory}:1"]
            assert all(flag not in argv for flag in ("--tx-mr", "--rx-mr", "--batch-size"))
            assert option_values(argv, "--rx-depth") == ["64"]
            assert option_values(argv, "--tx-depth") == ["256"]
            assert option_values(argv, "--tx-cores") == (["6"] if role == "client" else [])
            assert option_values(argv, "--rx-poll") == (["indirect"] if role == "server" else [])
        else:
            assert all(flag not in argv for flag in ("--tx-mr", "--rx-mr", "--rx-depth", "--tx-depth", "--tx-cores",
                                                     "--default-roce-memory"))
        assert option_values(argv, "--rx-cores") == (["7"] if role == "server" else [])
    assert "server validated YAML" in capsys.readouterr().out


@pytest.mark.skipif(sys.platform != "linux", reason="uses the Linux perftest frontend")
@pytest.mark.parametrize(("transport", "size", "memory", "extra", "expected"), [
    ("tcp", 1_048_576, ("host", 0), [], (32, 128, 1, 4096, 4096)),
    ("roce", 8_000_000, ("host_pinned", 0), [], (32, 33, 33, 33, 33)),
    ("roce", 8_000_000, ("device", 1), [], (32, 33, 33, 33, 33)),
    ("roce", 16_777_216, ("device", 1), [], (16, 16, 16, 16, 16)),
    ("roce", 16_777_216, ("device", 1),
     ["--batch-size", "24", "--tx-depth", "32", "--rx-depth", "48", "--tx-mr", "host_pinned:16777216:64"],
     (24, 32, 48, 64, 48)),
])
def test_ip_large_message_preflight_uses_native_region_sizing(ip_peers, tmp_path, monkeypatch, capsys,
                                                            transport, size, memory, extra, expected):
    monkeypatch.syspath_prepend(str(harness.REPO_ROOT / "scripts"))
    native = importlib.import_module("daqiri_perftest")
    native_config = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(os, "sched_getaffinity", lambda _: set(range(64)))
    monkeypatch.setattr(native_config, "isolated_cpus", lambda: set())
    monkeypatch.setattr(native_config, "socket_interfaces", lambda *_: {})
    monkeypatch.setattr(native_config, "run_ip", lambda *_: [{"dev": "eth0"}])
    monkeypatch.setattr(native, "executable", lambda *_: Path("daqiri_config_validate"))
    monkeypatch.setattr(native.subprocess, "check_output", lambda *_, **__: "ibverbs socket")
    monkeypatch.setattr(native.subprocess, "run", lambda argv, **_: subprocess.CompletedProcess(argv, 0))
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice(*memory, "test"))

    def run(commands, directory, prefix, timeout):
        (role, argv), = commands.items()
        role_dir = directory / role
        with ((role_dir / "validation.stdout.log").open("w") as stdout,
              (role_dir / "validation.stderr.log").open("w") as stderr,
              contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr)):
            status = native.main(argv[6:])
        return harness.PeerStatuses({role: status}, "native validation failed" if status else None, False)

    monkeypatch.setattr(harness, "run_ip_commands", run)
    launcher, _ = ip_peers
    argv = ip_args(launcher, tmp_path / "results", transport)
    assert harness.main([*argv, "--message-size", str(size), "--dry-run", *extra]) == 0
    plan, *validated = capsys.readouterr().out.split("\n# ")
    attempt, = json.loads(plan)["attempts"]
    assert attempt["message_size"] == size
    assert attempt["memory_regions"] == {"tx": option_values(extra, "--tx-mr"), "rx": []}
    assert len(validated) == 2
    batch, tx_depth, rx_depth, tx_count, rx_count = expected
    for output in validated:
        heading, yaml_text = output.split("\n", 1)
        role = heading.split()[1]
        doc = native.yaml.safe_load(yaml_text)
        worker = doc["perftest"]
        assert worker["role"] == role
        assert worker["size"] == size
        assert worker["batch"] == (1 if transport == "roce" and role == "server" else batch)
        assert (worker["tx_depth"], worker["rx_depth"]) == (tx_depth, rx_depth)
        lane, = worker["lanes"]
        for direction, count in (("tx", tx_count), ("rx", rx_count)):
            kind, affinity = ("host_pinned", 0) if direction == "tx" and "--tx-mr" in extra else memory
            region, = lane[direction]
            assert (region["kind"], region["affinity"], region["buf_size"], region["num_bufs"]) == (
                kind, affinity, size, count)
            if transport == "roce" and not extra:
                assert region["buf_size"] * region["num_bufs"] <= 256 * 1024**2


@pytest.mark.parametrize(("transports", "size", "maximum"), [
    (("udp",), 65_508, 65_507),
    (("roce", "tcp", "udp"), 1_048_576, 65_507),
    (("roce", "tcp"), 2_147_483_648, 2_147_483_647),
])
def test_ip_message_size_must_fit_every_selected_transport(tmp_path, capsys, transports, size, maximum):
    argv = ip_args(tmp_path / "launcher.py", tmp_path / "results", *transports)
    with pytest.raises(SystemExit) as error:
        harness.parse_args([*argv, "--message-size", str(size)])
    assert error.value.code == 2
    assert f"--message-size must be in 1..{maximum}" in capsys.readouterr().err


def test_ip_reports_preserve_roles_status_and_wire_evidence(ip_peers, tmp_path, monkeypatch):
    launcher, calls = ip_peers
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "detect_memory", lambda: pytest.fail("TCP/UDP should skip CUDA detection"))
    args = ip_args(launcher, output, "tcp", "udp")
    for size in (65, 67, 68, 4096):
        args += ["--message-size", str(size)]
    assert harness.main(args) == 1
    with (output / "summary.csv").open(newline="") as stream:
        rows = {(row["transport"], int(row["message_size"])): row for row in csv.DictReader(stream)}
    failure_row = rows["tcp", 65]
    assert failure_row["status"] == "run_failed"
    assert failure_row["server_perftest_exit_code"] == "-15"
    assert failure_row["client_perftest_exit_code"] == "7"
    assert rows["tcp", 67]["status"] == "report_invalid"
    assert "disagree on measurements" in rows["tcp", 67]["error"]
    assert rows["tcp", 68]["status"] == "completed"
    assert rows["tcp", 68]["tx_phy_packets_delta"] == "3"
    assert rows["tcp", 68]["wire_evidence"] == "unverified"
    assert rows["tcp", 68]["path"] == "wire path unverified"
    assert rows["udp", 4096]["status"] == "preflight_failed"
    assert "1472 bytes" in rows["udp", 4096]["error"]
    assert rows["udp", 4096]["client_validation_exit_code"] == "0"
    assert not (output / "udp-4096B-r001/client/perftest.json").exists()
    assert len([call for call in calls if len(call) == 2]) == 7
    assert all(list(call) == ["server", "client"] for call in calls if len(call) == 2)
    result = rows["tcp", 4096]
    assert result["status"] == "completed"
    assert result["wire_evidence"] == "directional_phy_samples"
    assert result["packet_size"] == result["measurement_seconds"] == ""
    assert result["tx_packets"] == "100" and result["rx_packets"] == "90"
    assert result["tx_measurement_seconds"] == "3" and result["rx_measurement_seconds"] == "2.5"
    attempt = output / "tcp-4096B-r001"
    for role in ("server", "client"):
        assert f"role: {role}" in (attempt / role / "configuration.yaml").read_text()
        assert json.loads((attempt / role / "perftest.json").read_text())["role"] == role
    assert json.loads((attempt / "attempt.json").read_text())["ports"]["tx"]["bdf"] == "0000:01:00.1"


def test_paired_latency_keeps_each_queue_once_per_attempt(ip_peers, tmp_path, monkeypatch):
    launcher, calls = ip_peers
    output = tmp_path / "results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    args = ip_args(launcher, output, "roce", "tcp", "udp") + [
        "--test", "lat", "--samples", "5", "--warmup-samples", "0", "--timeout", "3", "--peer-timeout", "8",
        "--queues", "2", "--repeats", "2", "--rx-cores", "7", "--tx-app-cores", "4", "--rx-app-cores", "5",
    ]
    for size in (64, 65, 67):
        args += ["--message-size", str(size)]
    assert harness.main(args) == 1
    for call in calls:
        for role, argv in call.items():
            assert argv[6] == "lat"
            assert option_values(argv, "--batch-size") == ["1"]
            assert option_values(argv, "--samples") == ["5"]
            assert option_values(argv, "--warmup-samples") == ["0"]
            assert option_values(argv, "--timeout") == ["3"]
            assert option_values(argv, "--app-cores") == ["4" if role == "client" else "5"]
            assert option_values(argv, "--rx-cores") == (["7"] if role == "server" else [])
            assert option_values(argv, "--rx-poll") == (["indirect"] if role == "server" else [])
            assert "--tx-poll" not in argv
            assert ("--samples-csv" in argv) == ("--dry-run" not in argv)
    with (output / "summary.csv").open(newline="") as stream:
        summary = list(csv.DictReader(stream))
    assert len(summary) == 18
    for row in summary:
        assert row["status"] == {"64": "completed", "65": "run_failed", "67": "report_invalid"}[row["message_size"]]
        if row["status"] == "report_invalid":
            assert "disagree on measurements" in row["error"]
    with (output / "latency.csv").open(newline="") as stream:
        results = list(csv.DictReader(stream))
    assert [(row["attempt"], row["queue"]) for row in results] == [
        (f"{transport}-64B-r{repeat:03}", str(queue)) for transport in ("roce", "tcp", "udp")
        for repeat in (1, 2) for queue in (0, 1)
    ]
    assert {row["software_method"] for row in results} == {"application_rtt"}
    plan = json.loads((output / "plan.json").read_text())
    for attempt in plan["attempts"]:
        assert attempt["timeout_seconds"] == 2 * 60 + 180 + 3 * 8
    for role in ("server", "client"):
        assert (output / "roce-64B-r001" / role / "samples.csv").is_file()
    parsed = harness.parse_args(args + ["--attempt-timeout", "17"])
    assert parsed.attempt_timeout == 17


@pytest.mark.parametrize("options,diagnostic", [
    (["--samples", "0"], "--samples must be in"),
    (["--warmup-samples", "-1"], "--warmup-samples must be in"),
    (["--timeout", "301"], "--timeout must be in 1..300"),
    (["--realtime-priority", "99"], "--realtime-priority must be in 1..98"),
    (["--seconds", "1"], "require --test bw"),
    (["--batch-size", "2"], "latency requires --batch-size 1"),
    (["--engine", "dpdk", "--tx-poll", "direct"], "direct polling requires raw ibverbs or RoCE"),
    (["--rx-cores", "3", "--rx-poll", "direct"], "--rx-cores requires indirect polling"),
])
def test_latency_validates_parameters_before_running(options, diagnostic, capsys):
    with pytest.raises(SystemExit) as exc:
        harness.parse_args(harness_args("perftest", "results") + ["--test", "lat", *options])
    assert exc.value.code == 2
    assert diagnostic in capsys.readouterr().err


@pytest.mark.parametrize("route", [{"dev": "lo", "type": "local"}, {"dev": "eth1", "gateway": "192.0.2.12"}])
def test_ip_inspection_rejects_loopback_and_gateway_route(monkeypatch, route):
    replies = ["net:[123]", "/sys/bus/pci/devices/0000:01:00.1",
               json.dumps([{"link_type": "ether", "flags": ["UP", "LOWER_UP"], "mtu": 9000,
                            "addr_info": [{"family": "inet", "local": "192.0.2.1"}]}]), json.dumps([route])]

    def run(argv, **kwargs):
        assert argv[:4] == ["ip", "netns", "exec", "sender"]
        if "address" in argv:
            assert argv[4:] == ["ip", "-j", "address", "show", "dev", "eth1"]
        return subprocess.CompletedProcess(argv, 0, replies.pop(0), "")

    monkeypatch.setattr(harness.subprocess, "run", run)
    with pytest.raises(ValueError, match="expected a direct route"):
        harness.inspect_ip_port({"namespace": "sender", "netdev": "eth1", "address": "192.0.2.1"}, "192.0.2.2")


def test_ip_preflight_rejects_two_functions_on_the_same_physical_port():
    ports = {direction: {"namespace": direction, "namespace_id": direction, "netdev": "eth0",
                         "bdf": f"0000:01:00.{index}", "phys_switch_id": "abc", "phys_port_name": "p0"}
             for index, direction in enumerate(("tx", "rx"))}
    with pytest.raises(ValueError, match="same physical port"):
        harness.require_prepared_ip_ports(ports, {"transport": "tcp"})


def test_ip_policy_routing_checks_each_native_tcp_tuple(ip_peers, tmp_path, monkeypatch):
    launcher, calls = ip_peers
    output = tmp_path / "results"
    route_queries = []

    def policy_route(argv, **kwargs):
        assert argv[:3] == ["ip", "netns", "exec"]
        namespace = argv[3]
        *_, peer, _, local, protocol_key, transport, sport_key, sport, dport_key, dport = argv
        assert (protocol_key, transport, sport_key, dport_key) == ("ipproto", "tcp", "sport", "dport")
        route_queries.append((namespace, local, peer, sport, dport))
        route = {"dev": "lo" if sport == "21001" else "eth0", "dst": peer}
        return subprocess.CompletedProcess(argv, 0, json.dumps([route]), "")

    monkeypatch.setattr(harness, "read_ip_route", ORIGINAL_READ_IP_ROUTE)
    monkeypatch.setattr(harness.subprocess, "run", policy_route)
    assert harness.main(ip_args(launcher, output, "tcp") + [
        "--queues", "2", "--client-port", "21000", "--server-port", "22000",
    ]) == 1
    assert route_queries == [
        ("receiver", "192.0.2.2", "192.0.2.1", "22000", "21000"),
        ("receiver", "192.0.2.2", "192.0.2.1", "22001", "21001"),
        ("sender", "192.0.2.1", "192.0.2.2", "21000", "22000"),
        ("sender", "192.0.2.1", "192.0.2.2", "21001", "22001"),
    ]
    assert len(calls) == 2  # Only server and client native validation.
    record = json.loads((output / "tcp-1024B-r001/attempt.json").read_text())
    assert record["status"] == "preflight_failed"
    assert "client queue 1 (192.0.2.1:21001 to 192.0.2.2:22001)" in record["error"]
    assert record["ports"]["tx"]["route"]["dev"] == "eth0"
    assert record["socket_routes"]["client"][1]["route"]["dev"] == "lo"


def test_udp_route_mtu_caps_payload_with_jumbo_netdev(ip_peers, tmp_path, monkeypatch):
    launcher, calls = ip_peers
    output = tmp_path / "results"
    inspect = harness.inspect_ip_port
    monkeypatch.setattr(harness, "inspect_ip_port", lambda *args: inspect(*args) | {"mtu": 9000})
    monkeypatch.setattr(harness, "read_ip_route", lambda *args: {"dev": "eth0", "metrics": [{"mtu": 1500}]})
    assert harness.main(ip_args(launcher, output, "udp") + ["--message-size", "4096"]) == 1
    assert len(calls) == 2
    record = json.loads((output / "udp-4096B-r001/attempt.json").read_text())
    assert record["status"] == "preflight_failed"
    assert "path MTU 1500 (netdev MTU 9000)" in record["error"]
    assert "1472 bytes" in record["error"]
    assert record["socket_routes"]["server"][0]["route"]["metrics"] == [{"mtu": 1500}]


@pytest.mark.skipif(sys.platform != "linux", reason="exercises Linux process groups")
@pytest.mark.parametrize("mode", ["complete", "failed", "timeout", "interrupt"])
def test_ip_supervisor_cleans_up_descendants(tmp_path, mode):
    (tmp_path / "server").mkdir()
    (tmp_path / "client").mkdir()
    pid_file = tmp_path / "worker.pid"
    server = dedent(f'''\
        import os, pathlib, signal, subprocess, sys, time
        child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        pathlib.Path({str(pid_file)!r}).write_text(str(child.pid))
    ''')
    if mode == "interrupt":
        server += "os.kill(os.getppid(), signal.SIGINT)\n"
    if mode in ("interrupt", "timeout"):
        server += "time.sleep(30)\n"
    exit_code = 7 if mode == "failed" else 0
    client = dedent(f'''\
        import pathlib, sys, time
        while not pathlib.Path({str(pid_file)!r}).exists(): time.sleep(0.01)
        sys.exit({exit_code})
    ''')
    result = harness.run_ip_commands({"server": [sys.executable, "-c", server],
                                      "client": [sys.executable, "-c", client]}, tmp_path, "perftest",
                                     1 if mode == "timeout" else 3)
    assert result.interrupted == (mode == "interrupt")
    if mode != "interrupt":
        assert result.codes["client"] == exit_code
    if mode == "complete":
        assert result.codes["server"] == 0
        assert result.error is None
    else:
        assert {"failed": "client exited 7", "timeout": "timed out", "interrupt": "interrupted"}[mode] in result.error
    pid = int(pid_file.read_text())
    status = Path(f"/proc/{pid}/stat")

    def still_live():
        try:
            return not status.read_text().split(") ", 1)[1].startswith("Z ")
        except FileNotFoundError:
            return False

    try:
        deadline = time.monotonic() + 1
        while time.monotonic() < deadline:
            if not still_live():
                break
            time.sleep(0.02)
        else:
            pytest.fail("worker remained live after its launcher exited")
    finally:
        if still_live():
            os.kill(pid, 9)


@pytest.mark.skipif(sys.platform != "linux", reason="exercises Linux process groups")
def test_ip_supervisor_stops_server_if_the_client_cannot_launch(tmp_path):
    (tmp_path / "server").mkdir()
    (tmp_path / "client").mkdir()
    status = harness.run_ip_commands({"server": [sys.executable, "-c", "import time; time.sleep(30)"],
                                      "client": [str(tmp_path / "missing")]}, tmp_path, "perftest", 4)
    assert "cannot start or supervise client" in status.error
    assert status.codes == {"server": -15, "client": None}
