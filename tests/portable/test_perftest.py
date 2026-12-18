# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import csv
import importlib
import io
import json
import subprocess
from pathlib import Path
from types import SimpleNamespace

import pytest

ROOT = Path(__file__).resolve().parents[2]
LOCAL_UDP = ["--transport", "udp", "--topology", "same-host",
             "--client-address", "127.0.0.1", "--server-address", "127.0.0.1"]
LOCAL_STREAM = ["--topology", "same-host", "--client-address", "127.0.0.1",
                "--server-address", "127.0.0.2"]
RAW_IBVERBS = ["--transport", "raw", "--engine", "ibverbs", "--topology", "hw-loopback",
               "--interface", "p0"]
LOCAL_RAW_IBVERBS = ["--transport", "raw", "--engine", "ibverbs", "--topology", "same-host",
                     "--client-interface", "p0", "--server-interface", "p1"]
RAW_PAIRS = [*LOCAL_RAW_IBVERBS[:-4], "--interface-pair", "p0,p1", "--interface-pair", "p2,p3"]
PAIRED_RAW_IBVERBS = ["--transport", "raw", "--engine", "ibverbs", "--topology", "two-host",
                      "--interface", "p0", "--peer-mac", "02:00:00:00:00:02",
                      "--control", "192.0.2.2:18500"]


@pytest.fixture
def frontend(monkeypatch):
    monkeypatch.syspath_prepend(str(ROOT / "scripts"))
    monkeypatch.setattr("os.sched_getaffinity", lambda _: set(range(64)))
    monkeypatch.setattr("daqiri_config.perftest.isolated_cpus", lambda: set())
    return importlib.import_module("daqiri_perftest")


@pytest.fixture
def raw_ports(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    ports = {f"p{i}": topology.Interface(f"p{i}", f"0000:03:{i // 8:02x}.{i % 8}",
                                         f"02:00:00:00:00:{i + 1:02x}")
             for i in range(16)}
    ports["p0-alias"] = ports["p0"]
    ports["p0-other"] = topology.Interface("p0-other", ports["p0"].bdf, ports["p0"].mac)
    ports.update({ports[f"p{i}"].bdf: ports[f"p{i}"] for i in range(16)})

    def resolve(name, **_):
        if name not in ports:
            raise topology.ConfigError(f"cannot resolve netdev {name}")
        return ports[name]

    monkeypatch.setattr(topology, "resolve_interface", resolve)


def test_legacy_raw_pair_keeps_names_ports_and_lane_order(frontend, raw_ports):
    args = frontend.parse_args(["bw", *LOCAL_RAW_IBVERBS, "--queues", "2",
                                "--app-cores", "1,2,3,4"])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    server, client = document["daqiri"]["cfg"]["interfaces"]
    assert (server["name"], client["name"]) == ("server", "client")
    assert "tx" not in server and "rx" not in client
    assert [flow["match"]["udp_dst"] for flow in server["rx"]["flows"]] == [18515, 18516]
    lanes = document["perftest"]["lanes"]
    assert [(lane["interface"], lane["queue"], lane["cpu"]) for lane in lanes] == [
        ("server", 0, 1), ("server", 1, 2), ("client", 0, 3), ("client", 1, 4),
    ]
    assert all("pair_id" not in lane for lane in lanes)


@pytest.mark.parametrize("pair", ["p0", "p0,", ",p0", "p0, ,p1", "p0,p1,p2"])
def test_malformed_interface_pair(frontend, pair):
    with pytest.raises(SystemExit) as error:
        frontend.parse_args(["bw", *LOCAL_RAW_IBVERBS[:-4], "--interface-pair", pair])
    assert error.value.code == 2


@pytest.mark.parametrize("pair, match", [
    ("p0,p0", "distinct"), ("p0,p0-other", "distinct"), ("p0,p0-alias", "distinct"),
    ("p0,0000:03:00.0", "distinct"), ("p0,missing", "cannot resolve"),
])
def test_invalid_resolved_interface_pairs(frontend, raw_ports, pair, match):
    with pytest.raises(frontend.ConfigError, match=match):
        frontend.resolve(frontend.parse_args(["bw", *LOCAL_RAW_IBVERBS[:-4],
                                              "--interface-pair", pair]))


@pytest.mark.parametrize("extra, match", [
    (["--client-interface", "p0"], "legacy interface flags"),
    (["--server-interface", "p1"], "legacy interface flags"),
    (["--interface", "p0"], "legacy interface flags"),
    (["--role", "client"], "requires local"),
    (["--topology", "hw-loopback"], "requires local"),
    (["--engine", "dpdk"], "requires local"),
    (["--transport", "roce"], "--engine applies to raw"),
    (["--interface-pair", "p0,p1"] * 7, "at most 8"),
    (["--server-port", "65529", "--queues", "2"], "port range exceeds"),
    (["--physical-port-group", "p0,p1", "--physical-port-group", "p0,p3"], "exactly once"),
])
def test_invalid_interface_pair_options(frontend, raw_ports, extra, match):
    with pytest.raises(frontend.ConfigError, match=match):
        frontend.resolve(frontend.parse_args(["bw", *RAW_PAIRS, *extra]))


def test_interface_pairs_reject_latency_and_duplicates_across_pairs(frontend, raw_ports):
    with pytest.raises(frontend.ConfigError, match="requires local"):
        frontend.resolve(frontend.parse_args(["lat", *RAW_PAIRS]))
    with pytest.raises(frontend.ConfigError, match="distinct"):
        frontend.resolve(frontend.parse_args(["bw", *RAW_PAIRS[:-1], "p2,p0"]))


@pytest.mark.parametrize("transport", ["raw", "tcp", "udp", "roce"])
def test_eight_interface_pairs_allocate_unique_connections_and_queues(
        frontend, raw_ports, monkeypatch, transport):
    topology = importlib.import_module("daqiri_config.perftest")
    ips = [f"192.0.2.{i + 1}" for i in range(16)]

    def run_ip(*args):
        if args[1] == "address":
            return [{"ifname": f"p{i}", "addr_info": [{"local": ip}]} for i, ip in enumerate(ips)]
        return [{"type": "local", "dev": "lo"}]

    monkeypatch.setattr(topology, "run_ip", run_ip)
    command = ["bw", "--topology", "same-host", "--transport", transport, "--queues", "2",
               "--bidirectional", "--sizes", "64,128"]
    if transport == "raw":
        command += ["--engine", "ibverbs"]
    for i in range(0, 16, 2):
        first = f"p{i}" if transport == "raw" else f"p{i}@{ips[i]}"
        command += ["--interface-pair", f"{first},p{i + 1}"]
    args = frontend.parse_args(command)
    frontend.resolve(args)

    ports = set()
    for case in range(2):
        document = frontend.build_config(args, case, hardware=False, rtt=False)
        interfaces = document["daqiri"]["cfg"]["interfaces"]
        lanes = document["perftest"]["lanes"]
        assert len(lanes) == 32
        assert len({(lane["netdev"], lane["queue"]) for lane in lanes}) == 32
        assert len({intf["name"] for intf in interfaces}) == (32 if transport in ("tcp", "udp") else 16)
        if transport == "raw":
            selected = {lane["tx_udp_port"] for lane in lanes}
            assert len(selected) == 32
        else:
            selected = {lane["server_port"] for lane in lanes}
            assert len(selected) == (8 if transport == "roce" else 16)
            for lane in lanes:
                first = (lane["pair_id"] - 1) * 2
                client, server = ips[first:first + 2]
                assert (lane["local_ip"], lane["peer_ip"]) == (
                    (client, server) if lane["role"] == "client" else (server, client))
        assert ports.isdisjoint(selected)
        ports.update(selected)
    if transport == "roce":
        assert 32 * (args.rx_depth + args.tx_depth // args.batch_size) <= topology.ROCE_BURST_SLOTS


@pytest.mark.parametrize("bidirectional", [False, True])
def test_roce_interface_pairs_respect_local_connection_limit(frontend, raw_ports, monkeypatch,
                                                            bidirectional):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "run_ip", lambda *_: [
        {"ifname": f"p{i}", "addr_info": [{"local": f"192.0.2.{i + 1}"}]} for i in range(16)
    ])
    command = ["bw", "--transport", "roce", "--topology", "same-host"]
    for i in range(0, 16, 2):
        command += ["--interface-pair", f"p{i},p{i + 1}"]
    if bidirectional:
        command.append("--bidirectional")

    args = frontend.parse_args([*command, "--queues", "8"])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    assert len(document["perftest"]["lanes"]) == 128

    with pytest.raises(frontend.ConfigError, match="requires 144 local connections.*at most 128"):
        frontend.resolve(frontend.parse_args([*command, "--queues", "9"]))


@pytest.mark.parametrize("transport", ["tcp", "udp", "roce"])
def test_pair_ip_selection_and_repeated_addresses(frontend, raw_ports, monkeypatch, transport):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "run_ip", lambda *_: [
        {"ifname": "p0", "addr_info": [{"local": "127.0.0.1"}, {"local": "127.0.0.2"}]},
    ])
    command = ["bw", "--transport", transport, "--topology", "same-host"]
    with pytest.raises(frontend.ConfigError, match="needs an explicit IPv4 address"):
        frontend.resolve(frontend.parse_args([*command, "--interface-pair", "p0,p0"]))
    with pytest.raises(frontend.ConfigError, match="IPv4 address assigned"):
        frontend.resolve(frontend.parse_args([*command, "--interface-pair", "p0@127.0.0.3,p0@127.0.0.1"]))
    pairs = ["--interface-pair", "p0@127.0.0.1,p0@127.0.0.1"] * 2
    if transport == "roce":
        with pytest.raises(frontend.ConfigError, match="distinct, non-loopback"):
            frontend.resolve(frontend.parse_args([*command, *pairs]))
    else:
        args = frontend.parse_args([*command, *pairs])
        frontend.resolve(args)
        assert args.local_pairs == {1, 2}
        with pytest.raises(frontend.ConfigError, match="socket bind address 127.0.0.1:18516"):
            frontend.resolve(frontend.parse_args([*command, *pairs, "--client-port", "18516"]))


@pytest.mark.parametrize("transport", ["tcp", "udp"])
def test_socket_pair_bindings_allow_reversed_addresses_with_equal_base_ports(
        frontend, raw_ports, monkeypatch, transport):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "run_ip", lambda *_: [
        {"ifname": "p0", "addr_info": [{"local": "127.0.0.2"}, {"local": "127.0.0.3"}]},
    ])
    command = ["bw", "--transport", transport, "--topology", "same-host",
               "--interface-pair", "p0@127.0.0.2,p0@127.0.0.3",
               "--interface-pair", "p0@127.0.0.3,p0@127.0.0.2",
               "--server-port", "43260", "--queues", "2", "--sizes", "64,128"]
    args = frontend.parse_args([*command, "--client-port", "43260"])
    frontend.resolve(args)
    for case, expected_ports in enumerate(((43260, 43261, 43264, 43265),
                                          (43262, 43263, 43266, 43267))):
        document = frontend.build_config(args, case, hardware=False, rtt=False)
        addresses = [cfg["socket_config"]["local_addr"]
                     for cfg in document["daqiri"]["cfg"]["interfaces"]]
        assert len(addresses) == 8
        assert set(addresses) == {f"{transport}://{ip}:{port}"
                                  for ip in ("127.0.0.2", "127.0.0.3") for port in expected_ports}

    with pytest.raises(frontend.ConfigError, match="socket bind address 127.0.0.2:43264"):
        frontend.resolve(frontend.parse_args([*command, "--client-port", "43264"]))


@pytest.mark.parametrize("bidirectional", [False, True])
def test_interface_pair_configuration_across_sweep(frontend, raw_ports, bidirectional):
    args = frontend.parse_args(["bw", *RAW_PAIRS, "--queues", "2", "--packet-sizes", "1024,8192",
                                "--app-cores", "1,2,3,4,5,6,7,8",
                                "--tx-cores", "11,12,13,14,15,16,17,18",
                                "--rx-cores", "21,22,23,24,25,26,27,28",
                                *(["--bidirectional"] if bidirectional else [])])
    frontend.resolve(args)
    flows, ids = set(), set()
    for case in range(2):
        doc = frontend.build_config(args, case, hardware=False, rtt=False)
        config = doc["daqiri"]["cfg"]
        assert [intf["name"] for intf in config["interfaces"]] == [
            "pair1_server", "pair1_client", "pair2_server", "pair2_client",
        ]
        regions = [region["name"] for region in config["memory_regions"]]
        assert len(set(regions)) == len(regions) == (16 if bidirectional else 8)
        lanes = doc["perftest"]["lanes"]
        assert [lane["cpu"] for lane in lanes] == list(range(1, 9))
        assert [(lane["pair_id"], lane["netdev"], lane["queue"]) for lane in lanes] == [
            (pair_id, name, queue) for pair_id, name in [(1, "p1"), (1, "p0"), (2, "p3"), (2, "p2")]
            for queue in range(2)
        ]
        senders = {(lane["pair_id"], lane["role"], lane["queue"]): lane
                   for lane in lanes if "tx" in lane}
        for index, lane in enumerate(lanes, 1):
            intf = next(intf for intf in config["interfaces"] if intf["name"] == lane["interface"])
            assert ("tx" in intf, "rx" in intf) == (
                bidirectional or lane["role"] == "client", bidirectional or lane["role"] == "server")
            for direction, base in (("tx", 10), ("rx", 20)):
                if direction in lane:
                    assert intf[direction]["queues"][lane["qid"]]["cpu_core"] == base + index
            if "rx" not in lane:
                continue
            flow = intf["rx"]["flows"][lane["queue"]]
            other = "client" if lane["role"] == "server" else "server"
            sender = senders[lane["pair_id"], other, lane["queue"]]
            port = sender["tx_udp_port"]
            assert flow["match"] == {"udp_src": port, "udp_dst": port}
            assert sender["dst_mac"] == lane["src_mac"]
            assert port not in flows and flow["id"] not in ids
            assert lane["rx_flow_id"] == flow["id"]
            flows.add(port)
            ids.add(flow["id"])


def test_physical_port_discovery_uses_switch_identity_and_port(frontend, raw_ports, tmp_path):
    args = frontend.parse_args(["bw", *RAW_PAIRS])
    frontend.resolve(args)
    for netdev, switch, port in [("p0", "adapter1", "p0"), ("p1", "adapter1", "p1"),
                                 ("p2", "adapter1", "p0"), ("p3", "adapter2", "p0")]:
        path = tmp_path / "class/net" / netdev
        path.mkdir(parents=True)
        (path / "phys_switch_id").write_text(switch)
        (path / "phys_port_name").write_text(port)
    assert frontend.physical_port_groups(args.interfaces, tmp_path) == {
        "adapter1/p0": ["p0", "p2"], "adapter1/p1": ["p1"], "adapter2/p0": ["p3"],
    }
    (tmp_path / "class/net/p3/phys_switch_id").unlink()
    with pytest.raises(frontend.ConfigError, match="specify --physical-port-group"):
        frontend.physical_port_groups(args.interfaces, tmp_path)


def test_monitor_keeps_phy_byte_deltas_without_physical_port_group(frontend, monkeypatch):
    monkeypatch.setattr(frontend.shutil, "which", lambda _: None)
    snapshots = iter([
        {"tx_packets_phy": 10, "tx_bytes_phy": 500, "rx_bytes_phy": 100},
        {"tx_packets_phy": 15, "tx_bytes_phy": 2500, "rx_bytes_phy": 10},
    ])
    monkeypatch.setattr(frontend, "phy_counters", lambda _: next(snapshots))
    result = frontend.Monitor("p0").result({}, False)
    assert result["phy_byte_delta"] == {"tx_bytes_phy": 2000, "rx_bytes_phy": None}
    assert result["phy_packet_delta"]["tx_packets_phy"] == 5
    assert "physical_port" not in result


def test_idle_physical_direction_contributes_zero(frontend, monkeypatch):
    monkeypatch.setattr(frontend.shutil, "which", lambda _: None)
    monkeypatch.setattr(frontend, "phy_counters", lambda _: {"tx_bytes_phy": 50, "rx_bytes_phy": 1})
    monkeypatch.setattr(frontend.time, "monotonic_ns", lambda: 2_000_000_000)
    monitor = frontend.Monitor("p0", "switch/p0", ["p0", "p2"])
    monitor.proc = SimpleNamespace(stdout=io.StringIO("tx_bytes_phy: 1,000,000,000 Bps\n--------\n"))
    monitor.read()
    window = {"start_ns": 1_000_000_000, "end_ns": 3_000_000_000}
    assert monitor.result(window, False)["stable_gbps_samples"] == {
        "tx_bytes_phy": [8.0], "rx_bytes_phy": [0.0],
    }


def test_multi_pair_bandwidth_report_samples_each_physical_port_once(
        frontend, raw_ports, monkeypatch, tmp_path, capsys):
    args = frontend.parse_args(["bw", *RAW_PAIRS, "--bidirectional",
                                "--physical-port-group", "0000:03:00.0,p2",
                                "--physical-port-group", "p1,p3"])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    path, output = tmp_path / "config.yaml", tmp_path / "result.yaml"
    path.write_text(frontend.yaml.safe_dump(document))
    window = {"start_ns": 1_000_000_000, "end_ns": 4_000_000_000, "elapsed_ns": 3_000_000_000}
    rows = [
        {key: lane[key] for key in ("pair_id", "interface", "netdev", "queue")}
        | {"kind": kind, "direction": direction, "packets": 10, "bytes": 10240, "errors": 0,
           "drain_packets": 1 if kind == "received" else 0, "drain_bytes": 0}
        for lane in document["perftest"]["lanes"]
        for kind, direction in zip(("submitted", "received"),
                                   ("client->server", "server->client") if lane["role"] == "client"
                                   else ("server->client", "client->server"))
    ]
    output.write_text(frontend.yaml.safe_dump(
        {"bandwidth": rows, "window": window, "role": "local", "version": "test"}))
    names = []

    class Monitor(frontend.Monitor):
        def __init__(self, name, physical_port, members):
            names.append(name)
            self.name, self.physical_port, self.members = name, physical_port, members
            self.proc = None
            self.before = dict.fromkeys((*frontend.PHY_PACKETS, *frontend.PHY_BYTES), 0)
            self.rows = [(3_000_000_000, "tx_bytes_phy", 1e9),
                         (3_000_000_000, "rx_bytes_phy", 2e9)]

    monkeypatch.setattr(frontend, "Monitor", Monitor)
    monkeypatch.setattr(frontend, "phy_counters", lambda _: {
        "tx_packets_phy": 40, "rx_packets_phy": 50, "tx_bytes_phy": 40000, "rx_bytes_phy": 50000,
    })
    monkeypatch.setattr(frontend.subprocess, "run", lambda *_, **__: subprocess.CompletedProcess([], 0))
    _, participants = frontend.run_case(args, Path("worker"), path, output, None, False, 0)
    measurements, _, counters = frontend.collect(args, participants, 1024, False)
    assert names == ["p0", "p1"]
    assert [port["member_interfaces"] for port in counters] == [["p0", "p2"], ["p1", "p3"]]
    assert len({(row["pair_id"], row["direction"], row["queue"], row["kind"])
                for row in measurements}) == len(measurements) == 8
    assert all(row["seconds"] == 3 for row in measurements)
    path_label = frontend.path_label(args, counters, measurements, False)
    assert path_label == "physical path verified by directional PHY counters"
    aggregate = frontend.wire_bandwidth(counters)
    assert aggregate == {"tx_gbps": 16, "rx_gbps": 32}
    case = {"measurements": measurements, "counters": counters, "wire_bandwidth": aggregate,
            "participants": [item | {"daqiri_version": item["version"]} for item in participants],
            "path": path_label, "size": 1024}
    frontend.print_report({"settings": frontend.settings(args), "engine": "ibverbs",
                           "role": "local", "cases": [case]})
    assert "Aggregate wire throughput" in capsys.readouterr().out
    del counters[0]["stable_gbps_samples"]["rx_bytes_phy"]
    assert frontend.wire_bandwidth(counters) == {"tx_gbps": 16, "rx_gbps": None}
    counters[0]["phy_byte_delta"]["tx_bytes_phy"] = 100
    assert frontend.path_label(args, counters, measurements, False) == "wire path unverified"


@pytest.mark.parametrize("paired", [False, True])
def test_raw_receive_workload_report_keeps_all_columns(frontend, raw_ports, capsys, paired):
    ports = RAW_PAIRS if paired else LOCAL_RAW_IBVERBS
    args = frontend.parse_args(["bw", *ports, "--packet-size", "106",
                                "--workload", "fft", "--workload-fft-len", "10"])
    frontend.resolve(args)
    row = {"direction": "client->server", "queue": 0, "kind": "received",
           "packets": 2051, "messages_per_second": 205.1, "gbps": 0.000174, "errors": 0,
           "drain_packets": 0, "workload": {"windows": 2, "payload_bytes": 131072,
                                           "input_bytes": 131040, "partial_packets": 3}}
    if paired:
        row.update(pair_id=2, netdev="p3")
    case = {"size": 106, "participants": [], "measurements": [row], "counters": [],
            "wire_bandwidth": {"tx_gbps": None, "rx_gbps": None}, "path": "test path"}
    frontend.print_report({"settings": frontend.settings(args), "engine": "ibverbs",
                           "role": "local", "cases": [case]})
    table = capsys.readouterr().out.split("GPU receive workload", 1)[1].splitlines()
    pair_headings = " Pair Interface" if paired else ""
    assert " ".join(table[1].split()) == (
        f"Frame B{pair_headings} Direction Q Windows Payload B Compute input B Partial packets")
    assert table[3].split() == ["106", *(("2", "p3") if paired else ()), "client->server", "0",
                                "2", "131,072", "131,040", "3"]


def test_socket_queue_pairs_have_distinct_ports_and_regions(frontend):
    args = frontend.parse_args(["bw", *LOCAL_UDP, "--queues", "2", "--sizes", "64,1024"])
    frontend.resolve(args)
    document = frontend.build_config(args, 1, hardware=False, rtt=False)
    config = document["daqiri"]["cfg"]
    assert [x["socket_config"]["local_addr"] for x in config["interfaces"]] == [
        "udp://127.0.0.1:18517", "udp://127.0.0.1:18518",
        "udp://127.0.0.1:19517", "udp://127.0.0.1:19518",
    ]
    assert len({r["name"] for r in config["memory_regions"]}) == 8
    assert all(r["buf_size"] == 1024 for r in config["memory_regions"])


@pytest.mark.parametrize(("kind", "memory", "shape", "input_bytes"), [
    ("fft", "host_pinned", {"fft_len": 1024}, 8_339_456),
    ("gemm", "device", {"gemm_dim": 1024}, 4_194_304),
    ("gemm_fp16", "device", {"gemm_dim": 1024}, 2_097_152),
])
def test_receive_workload_resolves_exact_wire_payload_and_gpu_shape(frontend, monkeypatch, kind, memory,
                                                                    shape, input_bytes):
    config = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(config, "resolve_interface",
                        lambda *_, **kw: config.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args(["bw", *RAW_IBVERBS, "--packet-size", "8192",
                               "--rx-mr", f"{memory}:8192:4096:1", "--workload", kind])
    frontend.resolve(args)
    settings = {"kind": kind, "window_packets": 1024, **shape}
    assert frontend.settings(args)["workload"] == settings
    assert config.workload_input_bytes(settings, 8150) == input_bytes
    worker = frontend.build_config(args, 0, hardware=False, rtt=False)["perftest"]
    assert worker["workload"] == settings
    receiving, = (lane for lane in worker["lanes"] if "rx" in lane)
    assert receiving["rx"][0]["affinity"] == 1
    assert receiving["rx"][0]["kind"] == memory


@pytest.mark.parametrize(("roles", "knobs", "match"), [
    (["bw", *RAW_IBVERBS], ["--workload-window-packets", "10"], "active --workload"),
    (["lat", *RAW_IBVERBS], ["--workload", "fft"], "requires raw ibverbs bandwidth"),
    (["bw", *LOCAL_UDP], ["--workload", "fft"], "requires raw ibverbs bandwidth"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--workload-fft-len", "1"], "at least 2"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--workload-window-packets", "65536"], "1..65535"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--workload-gemm-dim", "64"], "requires gemm"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--packet-size", "64",
                           "--workload-window-packets", "32"], "needs 8192 payload bytes"),
    (["bw", *RAW_IBVERBS], ["--workload", "gemm", "--workload-gemm-dim", "65"], "multiple of 8"),
    (["bw", *RAW_IBVERBS], ["--workload", "gemm_fp16", "--packet-size", "64"], "needs 2097152 payload"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--rx-mr", "host:1024:4096"], "single full-frame"),
    (["bw", *RAW_IBVERBS], ["--workload", "fft", "--rx-mr", "host_pinned:512:4096",
                           "--rx-mr", "device:512:4096"], "single full-frame"),
])
def test_rejects_unsupported_or_undersized_receive_workloads(frontend, monkeypatch, roles, knobs, match):
    config = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(config, "resolve_interface",
                        lambda *_, **kw: config.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    with pytest.raises(frontend.ConfigError, match=match):
        frontend.resolve(frontend.parse_args([*roles, *knobs]))


def test_paired_receive_workloads_require_equal_settings(frontend, monkeypatch):
    config = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(config, "resolve_interface",
                        lambda *_, **kw: config.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    common = ["bw", "--transport", "raw", "--engine", "ibverbs", "--topology", "two-host",
              "--interface", "p0", "--peer-mac", "02:00:00:00:00:02", "--control", "192.0.2.1:18500",
              "--message-size", "1024", "--workload", "fft", "--workload-window-packets", "800"]
    server = frontend.parse_args([*common, "--role", "server"])
    client = frontend.parse_args([*common, "--role", "client", "--rx-mr", "host:1066:4096"])
    for args in (server, client):
        frontend.resolve(args)
    assert frontend.settings(server) == frontend.settings(client)
    assert frontend.build_config(server, 0, hardware=False, rtt=False)["perftest"]["message_size"] == 1024
    different = frontend.parse_args([*common, "--role", "client", "--workload-fft-len", "128"])
    frontend.resolve(different)
    assert frontend.settings(server) != frontend.settings(different)


@pytest.mark.parametrize("extra, match", [
    (["--rx-poll", "direct"], "direct polling requires"),
    (["--queues", "2", "--client-port", "18516"], "port ranges overlap"),
    (["--tx-mr", "device:1024:4096"], "host memory"),
    (["--interface", "lo"], "local same-host runs use"),
])
def test_invalid_topology_and_queue_options(frontend, extra, match):
    with pytest.raises(frontend.ConfigError, match=match):
        frontend.resolve(frontend.parse_args(["bw", *LOCAL_UDP, *extra]))


def test_pacing_accepts_maximum_rate(frontend):
    args = frontend.parse_args(["bw", *RAW_IBVERBS, "--pacing-gbps", "4294"])
    assert args.pacing_gbps == 4294


@pytest.mark.parametrize("value", ["-1", "1.5", "4295", "10,20"])
def test_invalid_pacing_rate(frontend, capsys, value):
    with pytest.raises(SystemExit) as error:
        frontend.parse_args(["bw", *RAW_IBVERBS, "--pacing-gbps", value])
    assert error.value.code == 2
    assert "--pacing-gbps: expected a whole Gbps value from 0 to 4294" in capsys.readouterr().err


@pytest.mark.parametrize("command", [
    ["lat", *RAW_IBVERBS],
    ["lat", *LOCAL_UDP],
    ["bw", "--transport", "raw", "--engine", "dpdk", "--topology", "sw-loopback"],
    *(["bw", "--transport", transport, *LOCAL_STREAM] for transport in ("roce", "tcp")),
])
def test_nonzero_pacing_requires_raw_ibverbs_or_udp_bandwidth(frontend, capsys, command):
    assert frontend.parse_args([*command, "--pacing-gbps", "0"]).pacing_gbps == 0
    with pytest.raises(SystemExit) as error:
        frontend.parse_args([*command, "--pacing-gbps", "10"])
    assert error.value.code == 2
    assert "--pacing-gbps requires bw --transport raw --engine ibverbs" in capsys.readouterr().err


@pytest.mark.parametrize(("role", "topology", "aligned"), [
    ("local", "same-host", False), ("client", "same-host", True), ("server", "same-host", True),
    ("client", "two-host", False), ("server", "two-host", False),
])
@pytest.mark.parametrize("rate", [0, 4])
def test_udp_pacing_is_worker_only_and_matches_peer_settings(frontend, monkeypatch, role, topology, aligned, rate):
    monkeypatch.setattr("daqiri_config.perftest.socket_interfaces", lambda *_: {})
    command = ["bw", "--transport", "udp", "--topology", topology,
               "--client-address", "127.0.0.1", "--server-address", "127.0.0.2",
               "--role", role, "--message-size", "1000", "--batch-size", "16"]
    if role != "local":
        command += ["--control", "127.0.0.1:18500"]
    unpaced = frontend.parse_args(command)
    paced = frontend.parse_args([*command, "--pacing-gbps", str(rate)])
    for args in (unpaced, paced):
        frontend.resolve(args)
    baseline = frontend.build_config(unpaced, 0, hardware=False, rtt=False)
    document = frontend.build_config(paced, 0, hardware=False, rtt=False)
    assert document["perftest"].pop("udp_pacing_gbps", None) == (rate or None)
    assert document["perftest"].pop("udp_aligned_phase", None) == (aligned or None)
    assert document == baseline
    assert baseline["perftest"]["batch"] == 16 and baseline["perftest"]["size"] == 1000
    unpaced_settings = frontend.settings(unpaced, for_peer=True)
    assert "requested_pacing_gbps" not in unpaced_settings and "udp_aligned_phase" not in unpaced_settings
    peer_settings = frontend.settings(paced, for_peer=True)
    assert peer_settings.get("requested_pacing_gbps") == (rate or None)
    assert peer_settings.get("udp_aligned_phase") == (aligned or None)


@pytest.mark.parametrize(("accepts_alignment", "offset", "diagnostic"), [
    (False, ["0", "0"], "peer settings or roles do not match"),
    (True, ["1", "0"], "requires a shared monotonic clock"),
])
def test_udp_alignment_rejects_incompatible_peers_before_traffic(frontend, monkeypatch, capsys,
                                                                accepts_alignment, offset, diagnostic):
    monkeypatch.setattr("daqiri_config.perftest.socket_interfaces", lambda *_: {})
    monkeypatch.setattr(frontend, "executable", lambda *args: Path("/unused"))
    monkeypatch.setattr(frontend.subprocess, "check_output", lambda *a, **kw: "socket")
    monkeypatch.setattr(frontend.subprocess, "run", lambda *a, **kw: subprocess.CompletedProcess(a, 0))
    monkeypatch.setattr(frontend, "tuning_preflight", lambda _: [])
    monkeypatch.setattr(frontend, "cpu_clock", lambda: {"boot": "test", "offset": ["0", "0"]})
    monkeypatch.setattr(frontend, "run_case", lambda *args: pytest.fail("incompatible peers must not launch"))

    class Peer:
        def __init__(self, *_):
            pass

        def exchange(self, hello):
            settings = hello["settings"].copy()
            assert settings["udp_aligned_phase"] is True and "requested_pacing_gbps" not in settings
            if not accepts_alignment:
                settings.pop("udp_aligned_phase")
            return hello | {"role": "server", "settings": settings, "clock": {"boot": "test", "offset": offset}}

    monkeypatch.setattr(frontend, "Peer", Peer)
    assert frontend.main(["bw", *LOCAL_UDP, "--role", "client", "--pacing-gbps", "0"]) == 1
    assert diagnostic in capsys.readouterr().err


def test_zero_pacing_matches_omitted_pacing(frontend, raw_ports):
    omitted = frontend.parse_args(["bw", *RAW_IBVERBS])
    zero = frontend.parse_args(["bw", *RAW_IBVERBS, "--pacing-gbps", "0"])
    frontend.resolve(omitted)
    frontend.resolve(zero)
    baseline = frontend.build_config(omitted, 0, hardware=False, rtt=False)
    assert frontend.build_config(zero, 0, hardware=False, rtt=False) == baseline
    (interface,) = baseline["daqiri"]["cfg"]["interfaces"]
    assert all("pacing_mbps" not in queue for queue in interface["tx"]["queues"])


@pytest.mark.parametrize(("topology", "role", "bidirectional", "tx_queue_counts"), [
    (RAW_IBVERBS, "local", False, {"loopback": 2}),
    (RAW_IBVERBS, "local", True, {"loopback": 4}),
    (LOCAL_RAW_IBVERBS, "local", False, {"server": 0, "client": 2}),
    (LOCAL_RAW_IBVERBS, "local", True, {"server": 2, "client": 2}),
    (PAIRED_RAW_IBVERBS, "client", False, {"client": 2}),
    (PAIRED_RAW_IBVERBS, "server", False, {"server": 0}),
    (PAIRED_RAW_IBVERBS, "client", True, {"client": 2}),
    (PAIRED_RAW_IBVERBS, "server", True, {"server": 2}),
])
def test_pacing_configures_transmitting_queues(frontend, raw_ports, topology, role,
                                               bidirectional, tx_queue_counts):
    command = ["bw", *topology, "--role", role, "--queues", "2", "--pacing-gbps", "10"]
    if bidirectional:
        command.append("--bidirectional")
    args = frontend.parse_args(command)
    frontend.resolve(args)
    interfaces = frontend.build_config(args, 0, hardware=False, rtt=False)["daqiri"]["cfg"]["interfaces"]
    assert {intf["name"]: [queue["pacing_mbps"] for queue in intf.get("tx", {}).get("queues", [])]
            for intf in interfaces} == {name: [10000] * count for name, count in tx_queue_counts.items()}
    assert all("pacing_mbps" not in queue for intf in interfaces
               for queue in intf.get("rx", {}).get("queues", []))


@pytest.mark.parametrize(("command", "tx_direct", "rx_direct"), [
    (["lat", *RAW_IBVERBS], True, True),
    (["lat", *RAW_IBVERBS, "--rx-poll", "indirect", "--rx-cores", "5"], True, False),
    (["lat", *RAW_IBVERBS, "--tx-poll", "indirect"], False, True),
    (["bw", *RAW_IBVERBS], False, False),
    (["lat", "--transport", "roce", "--topology", "same-host", "--client-address", "192.0.2.1",
      "--server-address", "192.0.2.2"], True, True),
    (["lat", "--transport", "raw", "--engine", "dpdk", "--topology", "sw-loopback"], False, False),
    (["lat", *LOCAL_UDP], False, False),
])
def test_polling_defaults_and_overrides(frontend, monkeypatch, command, tx_direct, rx_direct):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    monkeypatch.setattr(topology, "socket_interfaces", lambda *_: {})
    monkeypatch.setattr(topology, "run_ip", lambda *_: [{}])
    args = frontend.parse_args(command)
    frontend.resolve(args)
    config = frontend.build_config(args, 0, hardware=False, rtt=False)
    assert (config["perftest"]["tx_direct"], config["perftest"]["rx_direct"]) == (tx_direct, rx_direct)
    for direction, direct in (("tx", tx_direct), ("rx", rx_direct)):
        for interface in config["daqiri"]["cfg"]["interfaces"]:
            for queue in interface.get(direction, {}).get("queues", []):
                assert (queue.get("poll_mode") == "direct") is direct


@pytest.mark.parametrize(("test", "flags", "depth"), [
    ("bw", [], 1024),
    ("bw", ["--rx-mr", "host_pinned:64:512"], 512),
    ("bw", ["--rx-depth", "128"], 128),
    ("bw", ["--queues", "2"], 1019),
    ("bw", ["--role", "server", "--queues", "2", "--bidirectional"], 1019),
    ("bw", ["--queues", "2", "--bidirectional", "--tx-poll", "direct"], 383),
    ("lat", [], 1),
    ("lat", ["--rx-depth", "32"], 32),
])
def test_roce_receive_depth(frontend, monkeypatch, test, flags, depth):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "socket_interfaces", lambda *_: {})
    monkeypatch.setattr(topology, "run_ip", lambda *_: [{}])
    args = frontend.parse_args([test, "--transport", "roce", "--topology", "same-host",
                               "--client-address", "192.0.2.1", "--server-address", "192.0.2.2",
                               "--size", "64", *flags])
    frontend.resolve(args)
    config = frontend.build_config(args, 0, hardware=False, rtt=False)
    assert config["perftest"]["rx_depth"] == depth


def test_roce_latency_receive_depth_checks_all_queues(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "socket_interfaces", lambda *_: {})
    monkeypatch.setattr(topology, "run_ip", lambda *_: [{}])
    args = frontend.parse_args(["lat", "--transport", "roce", "--topology", "same-host",
                               "--client-address", "192.0.2.1", "--server-address", "192.0.2.2",
                               "--queues", "3", "--rx-depth", "512", "--size", "64"])
    with pytest.raises(frontend.ConfigError, match="shared burst pool budget"):
        frontend.resolve(args)


def test_rejects_ambiguous_bdf_without_netdev(frontend, tmp_path):
    topology = importlib.import_module("daqiri_config.perftest")
    for name in ("p1", "p2"):
        (tmp_path / "bus/pci/devices/0000:03:00.0/net" / name).mkdir(parents=True)
    with pytest.raises(frontend.ConfigError, match="multiple netdevs"):
        topology.resolve_interface("03:00.0", tmp_path, raw=True)


def test_hardware_loopback_uses_one_port_and_disjoint_flows(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p1", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([
        "lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "hw-loopback",
        "--interface", "p1", "--tx-poll", "direct", "--rx-poll", "direct",
        "--queues", "2", "--bidirectional",
        "--tx-mr", "host:64:1024", "--tx-mr", "device:1024:1024",
    ])
    frontend.resolve(args)
    config = frontend.build_config(args, 0, hardware=True, rtt=False)["daqiri"]["cfg"]
    (interface,) = config["interfaces"]
    assert interface["rx"]["hardware_timestamps"]
    assert interface["tx"]["accurate_send"]
    assert len({flow["match"]["udp_dst"] for flow in interface["rx"]["flows"]}) == 4
    assert {queue["id"] for queue in interface["rx"]["queues"]} == {0, 1, 2, 3}
    tx = interface["tx"]["queues"][0]
    assert tx["poll_mode"] == "direct"
    assert "cpu_core" not in tx and "batch_size" not in tx
    assert len(tx["memory_regions"]) == 2
    (fallback,) = frontend.build_config(args, 0, hardware=False, rtt=False)["daqiri"]["cfg"]["interfaces"]
    assert "hardware_timestamps" not in fallback["rx"]
    assert "accurate_send" not in fallback["tx"]


def test_roce_hardware_latency_requests_realtime_cqs(frontend, monkeypatch):
    monkeypatch.setattr("daqiri_config.perftest.socket_interfaces", lambda *_: {})
    monkeypatch.setattr("daqiri_config.perftest.run_ip", lambda *_: [{}])
    args = frontend.parse_args([
        "lat", "--transport", "roce", "--topology", "same-host",
        "--client-address", "192.0.2.1", "--server-address", "192.0.2.2",
    ])
    frontend.resolve(args)
    for hardware in (True, False):
        config = frontend.build_config(args, 0, hardware=hardware, rtt=False)
        for interface in config["daqiri"]["cfg"]["interfaces"]:
            assert interface["tx"].get("accurate_send", False) is hardware
            assert interface["rx"].get("hardware_timestamps", False) is hardware


@pytest.mark.parametrize("bidirectional", [False, True])
def test_hardware_rtt_enables_timestamps_on_initiators(frontend, monkeypatch, bidirectional):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    command = ["lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "two-host",
               "--interface", "p0", "--peer-mac", "02:00:00:00:00:02", "--control", "127.0.0.1:18500",
               "--hardware-rtt", "--tx-poll", "direct", "--rx-poll", "direct"]
    if bidirectional:
        command.append("--bidirectional")
    for role in ("client", "server"):
        args = frontend.parse_args([*command, "--role", role])
        frontend.resolve(args)
        assert frontend.settings(args)["hardware_rtt"] is True
        document = frontend.build_config(args, 0, hardware=True, rtt=True)
        (interface,) = document["daqiri"]["cfg"]["interfaces"]
        timestamped = role == "client" or bidirectional
        assert document["perftest"]["hardware_rtt"] is True
        assert document["perftest"]["hardware"] is timestamped
        assert interface["rx"].get("hardware_timestamps", False) is timestamped
        assert interface["tx"].get("accurate_send", False) is timestamped


def test_hardware_rtt_rejects_socket_transport(frontend):
    with pytest.raises(frontend.ConfigError, match="requires paired raw ibverbs latency roles"):
        frontend.resolve(frontend.parse_args(["lat", *LOCAL_UDP, "--role", "client", "--hardware-rtt"]))


def test_realtime_latency_reports_application_cpu_isolation(frontend, monkeypatch):
    monkeypatch.setattr("daqiri_config.perftest.isolated_cpus", lambda: {6, 7, 8, 10})
    command = ["lat", *LOCAL_UDP, "--realtime-priority", "80"]
    args = frontend.parse_args([*command, "--app-cores", "7,8"])
    baseline = frontend.resolve(args)
    assert all("kernel isolation mask" not in warning for warning in baseline)
    config = frontend.build_config(args, 0, hardware=False, rtt=False)
    assert config["perftest"]["realtime_priority"] == 80

    args = frontend.parse_args([*command, "--app-cores", "7,9"])
    assert frontend.resolve(args) == [*baseline, "Explicit benchmark CPUs outside the kernel isolation mask 9"]


def test_cpu_defaults_assign_distinct_isolated_cpus_to_paired_roles(frontend, monkeypatch):
    monkeypatch.setattr("daqiri_config.perftest.isolated_cpus", lambda: {6, 7, 8, 9})
    command = ["lat", *LOCAL_UDP]
    server = frontend.parse_args([*command, "--role", "server"])
    client = frontend.parse_args([*command, "--role", "client"])
    for args in (server, client):
        frontend.resolve(args)
        assert args.master_core not in {6, 7, 8, 9}
    assert server.benchmark_cpus == {6, 7}
    assert client.benchmark_cpus == {8, 9}


@pytest.mark.parametrize(("isolated", "app", "rx", "warning"), [
    ({6, 7, 8, 9, 20}, [6, 7], [8, 9], None),
    ({6, 7, 20}, [6, 7], [1, 2], "Too few isolated CPUs for the benchmark layout (2 available, 4 requested)."),
    ({20}, [1, 2], [3, 4], "No isolated CPUs are available in the process affinity mask."),
    (set(), [1, 2], [3, 4], "No isolated CPUs detected. Using the process's allowed CPUs."),
])
def test_cpu_defaults_respect_affinity_and_warn_about_isolation(frontend, monkeypatch,
                                                               isolated, app, rx, warning):
    monkeypatch.setattr("daqiri_config.perftest.isolated_cpus", lambda: isolated)
    monkeypatch.setattr("os.sched_getaffinity", lambda _: set(range(10)))
    args = frontend.parse_args(["bw", *LOCAL_UDP])
    notices = frontend.resolve(args)
    assert args.master_core == 0
    assert args.app_cores == app
    assert args.rx_cores == rx
    assert notices == ["IPv4 loopback endpoints use the local kernel path"] + ([warning] if warning else [])


def test_tcp_receive_lane_cpu_sharing(frontend):
    args = frontend.parse_args(["bw", "--transport", "tcp", *LOCAL_STREAM, "--queues", "2",
                               "--app-cores", "4,5,6,7", "--rx-cores", "4,8,9,7"])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    lanes = document["perftest"]["lanes"]
    assert [lane["tcp_rx_shares_app_cpu"] for lane in lanes] == [True, False, False, True]


@pytest.mark.parametrize("test, priority", [("lat", "0"), ("lat", "99"), ("bw", "80")])
def test_invalid_realtime_priority(frontend, test, priority):
    with pytest.raises(SystemExit):
        frontend.parse_args([test, *LOCAL_UDP, "--realtime-priority", priority])


def test_raw_ibverbs_message_sizes_use_payload_only_tx(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    command = ["lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "hw-loopback",
               "--interface", "p0"]
    args = frontend.parse_args([*command, "--message-sizes", "8,1358"])
    frontend.resolve(args)
    assert args.size_kind == "message"
    assert args.tx_mr[0].buf_size == 1358
    assert args.rx_mr[0].buf_size == 1400
    first = frontend.build_config(args, 0, hardware=True, rtt=False)["perftest"]
    assert (first["size"], first["message_size"]) == (50, 8)
    assert first["named_sender"]
    second = frontend.build_config(args, 1, hardware=True, rtt=False)["perftest"]
    assert (second["size"], second["message_size"]) == (1400, 1358)

    args = frontend.parse_args([*command, "--packet-size", "1400"])
    frontend.resolve(args)
    assert args.size_kind == "packet"
    assert args.tx_mr[0].buf_size == args.rx_mr[0].buf_size == 1400
    packet = frontend.build_config(args, 0, hardware=True, rtt=False)["perftest"]
    assert (packet["size"], packet["message_size"]) == (1400, 0)


@pytest.mark.parametrize("test, flags, frame_bytes, tx_bytes, rx_bytes", [
    ("lat", ["--packet-size", "64"], 64, 64, 1024),
    ("bw", ["--packet-size", "128"], 128, 128, 1024),
    ("lat", ["--message-size", "22"], 64, 22, 1024),
    ("bw", ["--packet-sizes", "64,1400"], 64, 1400, 1400),
    ("lat", ["--packet-size", "64", "--rx-mr", "host_pinned:64:4096"], 64, 64, 64),
])
def test_raw_ibverbs_rx_buffer_default(frontend, monkeypatch, test, flags,
                                       frame_bytes, tx_bytes, rx_bytes):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([test, *RAW_IBVERBS, *flags])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    server, client = document["perftest"]["lanes"]
    assert document["perftest"]["size"] == frame_bytes
    assert client["tx"][0]["buf_size"] == tx_bytes
    assert server["rx"][0]["buf_size"] == rx_bytes


def test_raw_gpu_packet_uses_named_header_and_opaque_buffers(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([
        "lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "hw-loopback",
        "--interface", "p0", "--packet-size", "64", "--tx-mr", "device:22:4096",
        "--rx-mr", "device:1400:4096",
    ])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=True, rtt=False)
    worker = document["perftest"]
    assert worker["named_sender"] and worker["opaque_payload"]
    assert (worker["size"], worker["message_size"]) == (64, 0)
    server, client = worker["lanes"]
    assert client["tx"][0]["buf_size"] == 22 and client["tx"][0]["zero_init"]
    assert "zero_init" not in server["rx"][0]
    (interface,) = document["daqiri"]["cfg"]["interfaces"]
    assert server["rx_flow_id"] == interface["rx"]["flows"][0]["id"]


@pytest.mark.parametrize(("selector", "region", "polling", "batch", "prepared"), [
    (["--packet-sizes", "64,512"], "device:512:4096", "indirect", "32", True),
    (["--packet-sizes", "64,512"], "device:470:4096", "indirect", "32", False),
    (["--packet-size", "64"], "device:64:4096", "indirect", "1", False),
    (["--packet-size", "64"], "device:64:4096", "direct", "32", False),
    (["--message-size", "22"], "device:64:4096", "indirect", "32", False),
])
def test_raw_device_bandwidth_prepares_complete_frames_when_eligible(
        frontend, monkeypatch, selector, region, polling, batch, prepared):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([
        "bw", *RAW_IBVERBS, *selector, "--tx-mr", region, "--rx-mr", "device:1400:4096",
        "--tx-poll", polling, "--batch-size", batch,
    ])
    frontend.resolve(args)
    for case, size in enumerate(args.sizes):
        document = frontend.build_config(args, case, hardware=False, rtt=False)
        worker = document["perftest"]
        assert worker["prepared_device_frames"] is prepared
        assert worker["named_sender"] is not prepared
        assert worker["size"] == (size if args.size_kind == "packet" else size + 42)
        _, client = worker["lanes"]
        assert client["tx"][0]["zero_init"]


def test_raw_dpdk_device_payload_requires_host_header(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda name, **_: topology.Interface(name, "0000:03:00.0", "02:00:00:00:00:01"))
    command = ["bw", "--transport", "raw", "--engine", "dpdk", "--topology", "two-host",
               "--interface", "p0", "--role", "client", "--peer-mac", "02:00:00:00:00:02",
               "--control", "127.0.0.1:18500", "--packet-size", "64"]
    with pytest.raises(frontend.ConfigError, match="CPU-accessible bytes"):
        frontend.resolve(frontend.parse_args([*command, "--tx-mr", "device:64:4096"]))
    args = frontend.parse_args([*command, "--tx-mr", "huge:42:4096", "--tx-mr", "device:22:4096"])
    frontend.resolve(args)
    assert args.opaque_payload and not args.named_sender


def test_named_sender_rx_storage_covers_ethernet_padding(frontend, monkeypatch):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([
        "lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "hw-loopback",
        "--interface", "p0", "--message-size", "8", "--rx-mr", "host:50:1024",
    ])
    with pytest.raises(frontend.ConfigError, match="RX memory must cover 60 bytes"):
        frontend.resolve(args)


def test_explicit_size_flags_follow_transport(frontend):
    message = frontend.parse_args(["bw", *LOCAL_UDP, "--message-size", "1400"])
    legacy = frontend.parse_args(["bw", *LOCAL_UDP, "--size", "1400"])
    for args in (message, legacy):
        frontend.resolve(args)
    assert frontend.settings(message) == frontend.settings(legacy)
    assert frontend.build_config(message, 0, hardware=False, rtt=False)["perftest"]["size"] == 1400

    with pytest.raises(frontend.ConfigError, match="require raw Ethernet"):
        frontend.resolve(frontend.parse_args(["bw", *LOCAL_UDP, "--packet-size", "1400"]))
    dpdk = frontend.parse_args([
        "bw", "--transport", "raw", "--engine", "dpdk", "--topology", "sw-loopback",
        "--message-size", "1400",
    ])
    frontend.resolve(dpdk)
    config = frontend.build_config(dpdk, 0, hardware=False, rtt=False)["perftest"]
    assert (config["size"], config["message_size"], config["named_sender"]) == (1442, 1400, False)
    assert dpdk.tx_mr[0].buf_size == dpdk.rx_mr[0].buf_size == 1442
    with pytest.raises(SystemExit):
        frontend.parse_args(["bw", *LOCAL_UDP, "--packet-size", "128", "--message-size", "64"])


@pytest.mark.parametrize("transport", ["tcp", "roce"])
@pytest.mark.parametrize(("mode", "size_flag"), [("bw", "--message-sizes"), ("lat", "--sizes")])
def test_large_stream_message_sweeps(frontend, transport, mode, size_flag):
    sizes = [65536, 1048576, 8388608]
    args = frontend.parse_args([mode, "--transport", transport, *LOCAL_STREAM, size_flag,
                               ",".join(map(str, sizes))])
    frontend.resolve(args)
    for case, size in enumerate(sizes):
        document = frontend.build_config(args, case, hardware=False, rtt=False)
        assert document["perftest"]["size"] == size
        config = document["daqiri"]["cfg"]
        assert all(region["buf_size"] == sizes[-1] for region in config["memory_regions"])
        for interface in config["interfaces"]:
            socket = interface["socket_config"]
            if transport == "tcp":
                assert socket["max_payload_size"] == 65535
            else:
                assert "max_payload_size" not in socket
                assert interface["roce_config"]["transport_mode"] == "RC"


@pytest.mark.parametrize(("transport", "size_flag"), [("tcp", "--size"), ("roce", "--message-size")])
def test_large_stream_explicit_regions(frontend, transport, size_flag):
    command = ["lat", "--transport", transport, *LOCAL_STREAM, size_flag, "1048576",
               "--tx-mr", "host:2097152:128", "--rx-mr"]
    args = frontend.parse_args([*command, "host:1048576:32"])
    frontend.resolve(args)
    document = frontend.build_config(args, 0, hardware=False, rtt=False)
    for lane in document["perftest"]["lanes"]:
        assert (lane["tx"][0]["buf_size"], lane["tx"][0]["num_bufs"]) == (2097152, 128)
        assert (lane["rx"][0]["buf_size"], lane["rx"][0]["num_bufs"]) == (1048576, 32)

    with pytest.raises(frontend.ConfigError, match="RX memory must cover 1048576 bytes"):
        frontend.resolve(frontend.parse_args([*command, "host:1048575:32"]))


@pytest.mark.parametrize(("size", "extra", "expected"), [
    (65536, [], (32, 128, 1024, 4096, 4096)),
    (8388608, [], (32, 32, 32, 32, 32)),
    (16777216, [], (16, 16, 16, 16, 16)),
    (16777216, ["--batch-size", "24"], (24, 24, 16, 24, 24)),
    (16777216, ["--batch-size", "40", "--tx-depth", "64", "--rx-depth", "48"],
     (40, 64, 48, 64, 48)),
    (16777216, ["--tx-mr", "host_pinned:16777216:256", "--rx-mr", "host_pinned:16777216:64"],
     (32, 128, 64, 256, 64)),
    (2147483647, [], (1, 1, 1, 1, 1)),
])
def test_roce_large_message_buffer_defaults(frontend, size, extra, expected):
    args = frontend.parse_args(["bw", "--transport", "roce", *LOCAL_STREAM,
                               "--message-sizes", f"1024,{size}", *extra])
    frontend.resolve(args)
    assert (args.batch_size, args.tx_depth, args.rx_depth,
            args.tx_mr[0].num_bufs, args.rx_mr[0].num_bufs) == expected


@pytest.mark.parametrize(("transport", "placement", "message"), [
    ("tcp", "device:1", "--default-roce-memory requires RoCE"),
    ("roce", "huge:1", "expected host_pinned:affinity or device:affinity"),
    ("roce", "device:65536", "invalid memory region size, buffer count or affinity"),
])
def test_rejects_invalid_default_roce_memory(frontend, capsys, transport, placement, message):
    with pytest.raises(SystemExit) as error:
        frontend.parse_args(["bw", "--transport", transport, *LOCAL_STREAM, "--default-roce-memory", placement])
    assert error.value.code == 2
    assert message in capsys.readouterr().err


@pytest.mark.parametrize(("transport_args", "size_args", "match"), [
    (LOCAL_UDP, ["--message-size", "65508"], "between 1 and 65507 bytes"),
    (LOCAL_UDP, ["--rx-mr", "host:65536:32"], "UDP buffer size must not exceed 65535"),
    (["--transport", "raw", "--engine", "dpdk", "--topology", "sw-loopback"],
     ["--packet-size", "9101"], "between 64 and 9100 bytes"),
    (["--transport", "raw", "--engine", "dpdk", "--topology", "sw-loopback"],
     ["--message-size", "9059"], "between 1 and 9058 bytes"),
])
def test_datagram_and_raw_size_limits(frontend, transport_args, size_args, match):
    with pytest.raises(frontend.ConfigError, match=match):
        frontend.resolve(frontend.parse_args(["bw", *transport_args, *size_args]))


def test_timestamp_capabilities_and_clock_domains(frontend):
    header = "Configurations:           Default    Current    Next Boot\n"
    assert frontend.firmware_state(header + "* REAL_TIME_CLOCK_ENABLE False(0) False(0) True(1)") is False
    assert frontend.firmware_state(header + "REAL_TIME_CLOCK_ENABLE False(0) True(1) False(0)") is True
    assert frontend.firmware_state(header + "OTHER_SETTING True(1) True(1) True(1)") is False
    assert frontend.firmware_state("Configurations: Next Boot\nREAL_TIME_CLOCK_ENABLE True(1)") is None
    clocks = {"client": {"identity": "ptp0", "offset": 0, "uncertainty": 100},
              "server": {"identity": "ptp1", "offset": 500, "uncertainty": 100}}
    assert frontend.comparable_hardware(clocks)
    clocks["server"]["offset"] = 900
    assert not frontend.comparable_hardware(clocks)
    assert frontend.shared_cpu_clock({"boot": "a", "offset": ["0", "0"]},
                                     {"boot": "a", "offset": ["0", "0"]})
    assert not frontend.shared_cpu_clock({"boot": "a", "offset": ["0", "0"]},
                                         {"boot": "a", "offset": ["7", "0"]})


def test_phc_sampling_uses_shortest_kernel_bracket(frontend, monkeypatch):
    def ioctl(fd, request, buffer):
        assert fd == 4 and request == frontend.PTP_SYS_OFFSET_EXTENDED
        for index, timestamp in enumerate((100, 241, 380, 400, 462, 500)):
            frontend.PTP_CLOCK_TIME.pack_into(buffer, 16 + 16 * index, 1, timestamp, 0)

    monkeypatch.setattr(frontend.fcntl, "ioctl", ioctl)
    assert frontend.sample_phc_offset(4) == {"offset": 12, "uncertainty": 50, "method": "kernel_extended"}


def test_phc_sampling_falls_back_when_kernel_brackets_are_unavailable(frontend, monkeypatch):
    def ioctl(*_):
        raise OSError("extended timestamps unavailable")

    clock = iter([100, 300] * 9)
    monkeypatch.setattr(frontend.fcntl, "ioctl", ioctl)
    monkeypatch.setattr(frontend.time, "time_ns", lambda: next(clock))
    monkeypatch.setattr(frontend.time, "clock_gettime_ns", lambda _: 220)
    assert frontend.sample_phc_offset(4) == {"offset": 20, "uncertainty": 100, "method": "userspace_bracket"}


def test_tuning_collects_warnings_and_failed_checks(frontend, monkeypatch):
    args = frontend.parse_args(["bw", *LOCAL_UDP])
    frontend.resolve(args)

    def run(command, **kwargs):
        assert command[-2] == "--check"
        if command[-1] == "numa":
            return subprocess.CompletedProcess(command, 1, "", "missing dependency\n")
        return subprocess.CompletedProcess(command, 0, "", "stamp - INFO - good\nstamp - WARNING - slow\n")

    monkeypatch.setattr(frontend.subprocess, "run", run)
    warnings = []
    assert frontend.tuning_preflight(args, warnings.append) == warnings
    assert warnings == ["stamp - WARNING - slow",
                        "tune_system.py --check numa exited 1 (missing dependency)"]


def test_software_and_hardware_share_probe_rows(frontend):
    args = frontend.parse_args(["lat", *LOCAL_UDP])
    measurement = {"direction": "client->server", "queue": 0, "timeouts": 1,
                   "probes": [[0, 100, -4], [2, 200, 10]]}
    rows, probes, _ = frontend.collect(args, [{"role": "local", "latency": [measurement]}], 64, False)
    assert rows[0]["software"]["median_ns"] == 150
    assert rows[0]["hardware"]["min_ns"] == -4
    assert rows[0]["hardware"]["median_ns"] == 3
    assert rows[0]["software"]["samples"] == rows[0]["hardware"]["samples"] == 2
    assert [(p["software_ns"], p["hardware_ns"]) for p in probes] == [(100, -4), (200, 10)]


def test_hardware_rtt_labels_reply_timestamp_in_reports(frontend, monkeypatch, capsys):
    monkeypatch.setattr("daqiri_config.perftest.resolve_interface", lambda *_args, **_kwargs:
                        importlib.import_module("daqiri_config.perftest").Interface(
                            "p0", "0000:03:00.0", "02:00:00:00:00:01"))
    args = frontend.parse_args([
        "lat", "--transport", "raw", "--engine", "ibverbs", "--topology", "same-host",
        "--role", "client", "--interface", "p0", "--peer-mac", "02:00:00:00:00:02",
        "--control", "127.0.0.1:18500", "--hardware-rtt", "--packet-size", "64",
    ])
    frontend.resolve(args)
    latency = {"direction": "client->server", "queue": 0, "timeouts": 0, "probes": [[0, 100, 80]]}
    rows, probes, _ = frontend.collect(args, [{"role": "client", "latency": [latency]}], 64, True)
    frontend.print_report({"settings": frontend.settings(args), "engine": "ibverbs", "role": "client",
                           "cases": [{"size": 64, "measurements": rows, "participants": [
                               {"role": "client", "daqiri_version": "test",
                                "configuration": frontend.build_config(args, 0, hardware=True, rtt=True),
                                "interfaces": {"client": "p0"}}]}]})
    method = "reply_rx_hw_minus_request_tx_cqe"
    assert rows[0]["hardware_method"] == probes[0]["hardware_method"] == method
    assert probes[0]["software_method"] == "application_rtt"
    output = capsys.readouterr().out
    assert output.index("Queue configuration") < output.index("Latency (us)")
    assert "p0 (0000:03:00.0)" in output
    assert "host_pinned:64:4096:0" in output
    assert "SW RTT" in output and "0.100" in output
    assert "HW RTT" in output and "0.080" in output


def test_hardware_loopback_report_uses_each_lanes_direction(frontend, monkeypatch, capsys):
    topology = importlib.import_module("daqiri_config.perftest")
    interface = topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01")
    monkeypatch.setattr(topology, "resolve_interface", lambda *_, **__: interface)
    args = frontend.parse_args(["lat", *RAW_IBVERBS, "--packet-size", "64"])
    frontend.resolve(args)
    latency = {"direction": "client->server", "queue": 0, "timeouts": 0, "probes": [[0, 100, 80]]}
    rows, _, _ = frontend.collect(args, [{"role": "local", "latency": [latency]}], 64, False)
    frontend.print_report({"settings": frontend.settings(args), "engine": "ibverbs", "role": "local",
                           "cases": [{"size": 64, "measurements": rows, "participants": [
                               {"role": "local", "daqiri_version": "test",
                                "configuration": frontend.build_config(args, 0, hardware=True, rtt=False),
                                "interfaces": {"server": "p0", "client": "p0"}}]}]})
    output = capsys.readouterr().out
    queues = [line.split()[:3] for line in output.splitlines() if line.startswith(("server ", "client "))]
    assert queues == [["server", "0", "RX"], ["client", "0", "TX"]]
    assert "SW one-way" in output and "HW one-way" in output


def test_bandwidth_report_groups_application_and_nic_rates(frontend, capsys):
    args = frontend.parse_args(["bw", *LOCAL_UDP, "--message-sizes", "64,512"])
    frontend.resolve(args)
    row = {"direction": "client->server", "queue": 0, "kind": "received", "packets": 20,
           "messages_per_second": 2e6, "gbps": 1.024, "errors": 0, "drain_packets": 3}
    cases = [{"size": size, "participants": [], "measurements": [row], "path": "verified",
              "counters": [{"interface": "p0", "stable_gbps_samples": rates}]}
             for size, rates in ((64, {"rx_bytes_phy": [1.2, 1.4]}), (512, {}))]
    frontend.print_report({"settings": frontend.settings(args), "engine": "socket", "role": "local",
                           "cases": cases})
    output = capsys.readouterr().out
    assert output.index("Workload") < output.index("Application bandwidth") < output.index("NIC throughput")
    assert output.count("Application bandwidth") == output.count("NIC throughput") == 1
    assert "Mmsg/s" in output and "1.024" in output
    assert "rx_bytes_phy" in output and "1.300" in output and "unavailable" in output


@pytest.mark.parametrize(("requested_rate", "peer_rate"), [
    (10, 10), (10, 12), (10, 0), (0, 0),
])
def test_paired_pacing_negotiation_and_report(frontend, raw_ports, monkeypatch, tmp_path, capsys,
                                              requested_rate, peer_rate):
    monkeypatch.setattr(frontend, "executable", lambda *args: Path("/unused"))
    monkeypatch.setattr(frontend.subprocess, "check_output", lambda *a, **kw: "ibverbs")
    monkeypatch.setattr(frontend.subprocess, "run", lambda *a, **kw: subprocess.CompletedProcess(a, 0))
    monkeypatch.setattr(frontend, "tuning_preflight", lambda _: [])
    monkeypatch.setattr(frontend, "cpu_clock", lambda: {"boot": None})

    class Peer:
        def __init__(self, *_):
            pass

        def exchange(self, hello):
            peer_settings = hello["settings"].copy()
            assert peer_settings.pop("requested_pacing_gbps", None) == (requested_rate or None)
            if peer_rate:
                peer_settings["requested_pacing_gbps"] = peer_rate
            return hello | {"role": "server", "settings": peer_settings}

    sent = {"direction": "client->server", "queue": 0, "kind": "submitted", "packets": 1_000_000,
            "bytes": 1_000_000_000, "errors": 1, "drain_packets": 0, "drain_bytes": 0}
    received = sent | {"kind": "received", "packets": 999_000, "bytes": 999_000_000,
                       "errors": 2, "drain_packets": 37, "drain_bytes": 37_000}
    tx_counter = {"interface": "p0", "endpoint_roles": ["client"],
                  "phy_packet_delta": {"tx_packets_phy": 1_000_050, "rx_packets_phy": 0},
                  "stable_gbps_samples": {"tx_bytes_phy": [8.4, 8.6]}}
    rx_counter = {"interface": "p1", "endpoint_roles": ["server"],
                  "phy_packet_delta": {"tx_packets_phy": 0, "rx_packets_phy": 1_000_050},
                  "stable_gbps_samples": {"rx_bytes_phy": [8.4, 8.6]}}

    def run(*_):
        return 0, [{"role": role, "version": "test", "configuration": {}, "local_route": False,
                    "window": {"elapsed_ns": 1_000_000_000}, "bandwidth": [row.copy()],
                    "counters": [counter]}
                   for role, row, counter in (("client", sent, tx_counter), ("server", received, rx_counter))]

    monkeypatch.setattr(frontend, "Peer", Peer)
    monkeypatch.setattr(frontend, "run_case", run)
    report = tmp_path / "bandwidth.json"
    status = frontend.main(["bw", *PAIRED_RAW_IBVERBS, "--role", "client", "--packet-size", "1000",
                            "--seconds", "1", "--pacing-gbps", str(requested_rate), "--json", str(report)])
    output = capsys.readouterr()
    if requested_rate != peer_rate:
        assert status == 1
        assert "peer settings or roles do not match" in output.err
        assert "Starting benchmark" not in output.err
        assert not report.exists()
        return

    assert status == 0
    assert f"requested {requested_rate:,} Gbps per TX queue" in output.out
    rx_row = next(line.split() for line in output.out.splitlines() if "received" in line)
    assert rx_row[-5:] == ["999,000", "0.999", "7.992", "2", "37"]
    assert "rx_bytes_phy" in output.out and "8.500" in output.out
    assert "physical path verified by directional PHY counters" in output.out
    result = json.loads(report.read_text())
    assert result["settings"]["requested_pacing_gbps"] == requested_rate
    (case,) = result["cases"]
    assert case["measurements"] == [sent | {"seconds": 1.0, "gbps": 8.0, "messages_per_second": 1e6},
                                   received | {"seconds": 1.0, "gbps": 7.992, "messages_per_second": 999e3}]
    assert case["counters"] == [tx_counter | {"role": "client"}, rx_counter | {"role": "server"}]
    assert case["path"] == "physical path verified by directional PHY counters"


@pytest.mark.parametrize("role,rx_poll,peer_direct,protocol,expected", [
    ("client", "direct", True, 2, True),
    ("client", "direct", False, 2, False),
    ("server", "indirect", True, 2, False),
    ("server", "direct", True, 1, None),
])
def test_roce_rtt_negotiates_direct_polling(frontend, monkeypatch, capsys,
                                          role, rx_poll, peer_direct, protocol, expected):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "socket_interfaces", lambda *_: {})
    monkeypatch.setattr(topology, "run_ip", lambda *_: [{}])
    monkeypatch.setattr(frontend, "executable", lambda *args: Path("/unused"))
    monkeypatch.setattr(frontend.subprocess, "check_output", lambda *a, **kw: "ibverbs")
    monkeypatch.setattr(frontend.subprocess, "run", lambda *a, **kw: subprocess.CompletedProcess(a, 0))
    monkeypatch.setattr(frontend, "tuning_preflight", lambda _: [])
    monkeypatch.setattr(frontend, "cpu_clock", lambda: {"boot": None})

    class Peer:
        def __init__(self, *_):
            pass

        def exchange(self, hello):
            assert hello["settings"]["protocol"] == 2
            assert hello["direct_polling"] == (rx_poll == "direct")
            return hello | {"role": "server" if role == "client" else "client",
                            "settings": hello["settings"] | {"protocol": protocol},
                            "direct_polling": peer_direct}

    selected = []

    def run(args, worker, path, output, peer, hardware, case):
        config = frontend.yaml.safe_load(path.read_text())
        selected.append(config["perftest"]["direct_roce_rtt"])
        measurement = {"direction": "client->server", "queue": 0,
                       "timeouts": 0, "probes": [[0, 100, None]]}
        return 0, [{"version": "test", "role": role, "latency": [measurement],
                    "local_route": False, "configuration": config}]

    monkeypatch.setattr(frontend, "Peer", Peer)
    monkeypatch.setattr(frontend, "run_case", run)
    status = frontend.main(["lat", "--transport", "roce", "--topology", "two-host",
                            "--role", role, "--client-address", "192.0.2.1",
                            "--server-address", "192.0.2.2", "--control", "192.0.2.2:18500",
                            "--message-size", "64", "--rx-poll", rx_poll])
    if expected is None:
        assert status == 1
        assert "peer settings or roles do not match" in capsys.readouterr().err
        assert selected == []
    else:
        assert status == 0
        assert selected == [expected]


def test_hardware_failure_reruns_after_preflight(frontend, monkeypatch, tmp_path, capsys):
    topology = importlib.import_module("daqiri_config.perftest")
    monkeypatch.setattr(topology, "resolve_interface",
                        lambda *_, **kw: topology.Interface("p0", "0000:03:00.0", "02:00:00:00:00:01"))
    monkeypatch.setattr(frontend, "executable", lambda *args: Path("/unused"))
    monkeypatch.setattr(frontend.subprocess, "check_output", lambda *a, **kw: "ibverbs")
    monkeypatch.setattr(frontend.subprocess, "run",
                        lambda *a, **kw: subprocess.CompletedProcess(a, 0))
    monkeypatch.setattr(frontend, "hardware_info",
                        lambda *a, **kw: dict.fromkeys(("client", "server"),
                                                      {"identity": "ptp0", "enabled": True}))

    def preflight(args):
        frontend.warn("advisory tuning finding")
        return ["advisory tuning finding"]

    monkeypatch.setattr(frontend, "tuning_preflight", preflight)
    attempts = []

    def run(args, worker, path, output, peer, hardware, case):
        stderr = capsys.readouterr().err
        attempts.append(hardware)
        if hardware:
            assert stderr.index("advisory tuning finding") < stderr.index("Starting benchmark")
            return frontend.TIMESTAMP_UNAVAILABLE, []
        assert "Repeating with CPU timing" in stderr
        measurement = {"direction": "client->server", "queue": 0,
                       "timeouts": 0, "probes": [[0, 100, None]]}
        return 0, [{"version": "test", "role": "local", "latency": [measurement],
                    "local_route": False, "configuration": {}}]

    monkeypatch.setattr(frontend, "run_case", run)
    report, samples = tmp_path / "data.json", tmp_path / "probes.csv"
    assert frontend.main(["lat", "--transport", "raw", "--engine", "ibverbs",
                          "--topology", "hw-loopback", "--interface", "p0",
                          "--json", str(report), "--samples-csv", str(samples)]) == 0
    assert attempts == [True, False]
    result = json.loads(report.read_text())["cases"][0]
    assert result["measurements"][0]["hardware"] == {"samples": 0}
    with samples.open() as stream:
        assert list(csv.DictReader(stream))[0]["hardware_ns"] == ""
