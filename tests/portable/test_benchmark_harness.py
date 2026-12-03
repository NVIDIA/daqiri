# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

import csv
import json
from textwrap import dedent

import pytest

from scripts import run_benchmark_harness as harness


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
        report = json.dumps({"engine": value("--engine"), "role": "local", "cases": [case]})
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
