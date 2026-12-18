# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

import contextlib
import csv
import hashlib
import importlib
import json
import os
import signal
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
        if "--hardware-rtt" in args:
            role = value("--role")
            bdf = {"client": "0000:01:00.0", "server": "0000:01:00.1"}[role]
            if "--dry-run" in args:
                queues = {"queues": [{"memory_regions": ["packet"]}]}
                cfg = {"engine": "ibverbs", "interfaces": [
                    {"name": role, "address": bdf, "tx": queues, "rx": queues}],
                    "memory_regions": [{"name": "packet", "buf_size": size}]}
                print("daqiri: " + json.dumps({"cfg": cfg}))
                sys.exit(0)
            samples = int(value("--samples"))
            software = {"samples": samples, "min_ns": 2100, "median_ns": 2200,
                        "p95_ns": 2300, "p99_ns": 2400, "max_ns": 2500}
            hardware = {key: val - 100 if key.endswith("_ns") else val for key, val in software.items()}
            lane = {"direction": "client->server", "queue": 0, "timeouts": 0,
                    "software_method": "application_rtt", "software": software,
                    "hardware_method": "reply_rx_hw_minus_request_tx_cqe" if size == 64 else None,
                    "hardware": hardware if size == 64 else {"samples": 0}}
            participants = [
                {"role": "client", "daqiri_version": "test-2026", "interfaces": {"client": "enp1s0f0"}},
                {"role": "server", "daqiri_version": "test-2026", "interfaces": {"server": "enp1s0f1"}},
            ]
            settings = {"transport": "raw", "topology": "same-host", "test": "lat",
                        "hardware_rtt": True, "bidirectional": False, "queues": 1,
                        "samples": samples, "warmup_samples": int(value("--warmup-samples"))}
            result = {"role": role, "engine": "ibverbs", "settings": settings, "cases": [
                {"frame_size": size, "size_kind": "packet", "measurements": [lane],
                 "counters": [], "path": None, "participants": participants}]}
            Path(value("--json")).write_text(json.dumps(result))
            Path(value("--samples-csv")).write_text("sequence,software_ns,hardware_ns\\n0,2200,2100\\n")
            sys.exit(0)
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
            if "--bidirectional" in args:
                interfaces[0]["rx"] = interfaces[1]["rx"]
                interfaces[1]["tx"] = interfaces[0]["tx"]
            print("daqiri: " + json.dumps({"cfg": {"engine": engine, "interfaces": interfaces,
                                                   "memory_regions": regions}}))
            sys.exit(0)

        print("worker stdout")
        print("worker stderr", file=sys.stderr)
        adaptive_bidirectional = "--bidirectional" in args and os.environ.get("HARNESS_BIDI_ADAPTIVE")
        if adaptive_bidirectional and size == 106 and value("--pacing-gbps") == "0":
            diagnostic = os.environ.get("HARNESS_BIDI_UNPACED_FAILURE",
                                        "daqiri_perftest: zero received traffic in server->client queue 0")
            print(diagnostic, file=sys.stderr)
            sys.exit(1)
        if size == 67:
            sys.exit(0)
        path = Path(value("--json"))
        if size == 68:
            path.write_text("{")
            sys.exit(0)

        elapsed = int(value("--seconds")) if "--pacing-gbps" in args else 2.5
        rows = [
            {"kind": kind, "queue": queue, "direction": "client->server", "seconds": elapsed,
             "packets": packets, "bytes": packets * size, "errors": queue,
             "gbps": packets * size * 8 / (elapsed * 1e9), "messages_per_second": packets / elapsed,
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
        if size == 73:
            repeat = path.parent.name[-1]
            case["path"] = ("wire path unverified" if repeat == "3"
                            else "physical path verified by directional PHY counters")
            for row in rows:
                if row["kind"] == "received":
                    row["drain_packets"] = {"1": 15, "2": 16, "3": 14}[repeat]
        result = {"engine": value("--engine"), "role": "local", "cases": [case]}
        if "--pacing-gbps" in args:
            rate, queues = int(value("--pacing-gbps")), int(value("--queues"))
            result["settings"] = {"requested_pacing_gbps": rate + (size == 72), "test": "bw",
                                  "topology": "same-host", "transport": "raw", "bidirectional": False,
                                  "queues": queues, "seconds": elapsed,
                                  "warmup_seconds": int(value("--warmup-seconds"))}
            for row in rows:
                row["errors"] = 0
                if row["kind"] == "received":
                    loss = rate == 10 and path.parent.name.endswith("r002") and row["queue"] == 0
                    row["drain_packets"] = 15 - loss
                    row["drain_bytes"] = row["drain_packets"] * size
            if counters:
                phy_gbps = (rate or 20) * queues
                if rate == 12 or (size, rate) == (106, 11):
                    phy_gbps *= 0.73
                elif (size, rate) == (106, 9):
                    phy_gbps *= 110 / 130
                else:
                    phy_gbps = {(128, 38): 33.235, (320, 46): 43.711}.get((size, rate), phy_gbps)
                for counter, direction in zip(counters, ("rx", "tx")):
                    counter["phy_packet_delta"][f"{direction}_packets_phy"] = 150 * queues + (direction == "rx")
                    counter["stable_gbps_samples"][f"{direction}_bytes_phy"] = [phy_gbps] * 3
            if size in (106, 107):
                loss = rate == 0 or rate > 10 or (rate == 10 and path.parent.name.endswith("r002"))
                for row in rows:
                    if row["kind"] == "received" and loss:
                        row["drain_packets"] -= 1
                        row["drain_bytes"] -= size
                if rate and size == 107:
                    case["counters"] = []
            if size == 8064 and not rate:
                counters[0]["stable_gbps_samples"]["rx_bytes_phy"] = [97.0, 98.0, 99.0]
                counters[1]["stable_gbps_samples"]["tx_bytes_phy"] = [98.0, 99.0, 100.0]
        if "--workload" in args:
            window = int(value("--workload-window-packets"))
            length = int(value("--workload-fft-len"))
            result.setdefault("settings", {})["workload"] = {
                "kind": value("--workload"), "window_packets": window, "fft_len": length,
            }
            for row in rows:
                if row["kind"] == "received":
                    windows, partial = divmod(row["packets"], window)
                    payload = window * (size - 42)
                    row["workload"] = {"windows": windows, "partial_packets": partial,
                                       "payload_bytes": windows * payload,
                                       "input_bytes": windows * (payload // (length * 8)) * length * 8}
        if "--bidirectional" in args:
            rate = int(value("--pacing-gbps")) if "--pacing-gbps" in args else 0
            result["settings"] = {"test": "bw", "topology": "same-host", "transport": "raw",
                                  "bidirectional": True, "queues": int(value("--queues")),
                                  "requested_pacing_gbps": rate}
            rows += [dict(row, direction="server->client") for row in rows]
            case["path"] = "physical path verified by directional PHY counters"
            for counter, tx, rx in zip(counters, (201, 200), (200, 201)):
                counter["interface"] = "example-" + counter["endpoint_roles"][0]
                counter["phy_packet_delta"] = {"tx_packets_phy": tx, "rx_packets_phy": rx}
            for row in rows:
                row["errors"] = 0
                if row["kind"] == "received":
                    row["drain_packets"] = 15
                    row["drain_bytes"] = 15 * size
            if rate:
                server_tx = client_tx = rate * int(value("--queues"))
                if rate == 7:
                    server_tx -= 3
                    client_tx += 3
                if (size, rate) == (128, 5):
                    server_tx = client_tx = 8.7
                for counter, tx_rate, rx_rate in zip(counters, (server_tx, client_tx), (client_tx, server_tx)):
                    counter["stable_gbps_samples"] = {"tx_bytes_phy": [tx_rate], "rx_bytes_phy": [rx_rate]}
                if rate == 8:
                    next(row for row in rows if row["kind"] == "received"
                         and row["direction"] == "server->client")["drain_packets"] -= 1
            if adaptive_bidirectional:
                result["settings"].update(seconds=elapsed, warmup_seconds=int(value("--warmup-seconds")))
                if rate >= 9:
                    next(row for row in rows if row["kind"] == "received"
                         and row["direction"] == "server->client")["drain_packets"] -= 1
                if not rate and size == 298:
                    # Both PHY ends agree, but one application TX packet never made it onto the wire.
                    counters[0]["phy_packet_delta"]["tx_packets_phy"] = 199
                    counters[1]["phy_packet_delta"]["rx_packets_phy"] = 199
                    next(row for row in rows if row["kind"] == "received"
                         and row["direction"] == "server->client")["drain_packets"] -= 1
        report = json.dumps(result)
        path.write_text(report.replace('"1e309"', '1e309'))
        sys.exit(6 if size == 66 else 0)
        '''), encoding="utf-8")
    trace = tmp_path / "calls.jsonl"
    monkeypatch.setenv("HARNESS_TEST_TRACE", str(trace))
    sysfs = tmp_path / "sys"
    endpoints = {
        "enp1s0f0": harness.perftest.Interface("enp1s0f0", "0000:01:00.0", "02:00:00:00:00:01"),
        "0000:01:00.1": harness.perftest.Interface("enp1s0f1", "0000:01:00.1", "02:00:00:00:00:02"),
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


def recipe_args(tmp_path, launcher, cases, *, defaults="", output="suite", bind_ports=True):
    recipe = tmp_path / "recipe.yaml"
    ports = "  tx_port: enp1s0f0\n  rx_port: 0000:01:00.1\n" if bind_ports else ""
    recipe.write_text(dedent("""\
        schema: 1
        title: Cabled results
        platform: Test platform
        defaults:
        """) + ports + defaults + "cases:\n" + dedent(cases), encoding="utf-8")
    return (recipe, tmp_path / output,
            ["--recipe", str(recipe), "--output-dir", str(tmp_path / output), "--perftest", str(launcher)])


def test_bidirectional_recipe_sums_directions_and_checks_evidence(launcher, tmp_path, capsys):
    fake, trace = launcher
    _, output, args = recipe_args(tmp_path, fake, """
        - id: both-ways
          title: Bidirectional sweep
          options:
            engine: ibverbs
            bidirectional: true
            packet_size: 1024
            queues: 2
        """)
    assert harness.main(args) == 0
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert all("--bidirectional" in call for call in calls)
    case = output / "both-ways"
    plan = json.loads((case / "plan.json").read_text())
    attempt, = plan["attempts"]
    assert plan["bidirectional"] is attempt["bidirectional"] is True
    directory = case / attempt["attempt"]
    row = json.loads((directory / "attempt.json").read_text())
    assert row["rx_gbps"] == pytest.approx(340 * 1024 * 8 / (2.5 * 1e9))
    assert row["rx_phy_median_gbps"] == pytest.approx(101.6)
    assert row["directions"]["client->server"]["rx_phy_median_gbps"] == pytest.approx(11.6)
    assert row["directions"]["server->client"]["rx_phy_median_gbps"] == pytest.approx(90)
    assert harness.benchmark_recipe.wire_verified(row)
    assert harness.benchmark_recipe.counts_close(row)
    with (case / "summary.csv").open(newline="") as stream:
        csv_row, = csv.DictReader(stream)
    assert json.loads(csv_row["directions"]) == row["directions"]
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "Combined RX PHY Gbps" in report and "101.600 | 11.600 | 90.000" in report
    assert "UDP payload (bytes)" in report and "| ibverbs | 982 | 1 / 1 |" in report
    assert "2 queue pairs per port" in report
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report

    native = json.loads((directory / "perftest.json").read_text())
    measurements = native["cases"][0]["measurements"]
    # Opposite packet discrepancies cannot cancel when checking loss.
    fwd, rev = [next(lane for lane in measurements if lane["kind"] == "received" and lane["direction"] == flow)
                for flow in harness.benchmark_recipe.BIDIRECTIONAL_FLOWS]
    fwd["drain_packets"] -= 1
    rev["drain_packets"] += 1
    combined = harness.summarize_raw_report(native, attempt)
    assert combined["tx_packets"] == combined["rx_packets"] + combined["rx_drain_packets"]
    assert not harness.benchmark_recipe.counts_close(combined)

    client, server = (next(group for group in native["cases"][0]["counters"]
                           if group["endpoint_roles"] == [role]) for role in ("client", "server"))
    client_delta = client["phy_packet_delta"]
    server_delta = server["phy_packet_delta"]
    client_delta["rx_packets_phy"] = server_delta["tx_packets_phy"] - 1
    mismatched = harness.summarize_raw_report(native, attempt)
    assert harness.benchmark_recipe.wire_verified(mismatched["directions"]["client->server"])
    assert not harness.benchmark_recipe.wire_verified(mismatched["directions"]["server->client"])
    assert not harness.benchmark_recipe.wire_verified(mismatched)
    original = server_delta["tx_packets_phy"]
    client_delta["rx_packets_phy"] = server_delta["tx_packets_phy"] = original - 1
    too_few = harness.summarize_raw_report(native, attempt)
    assert harness.benchmark_recipe.wire_verified(too_few["directions"]["client->server"])
    assert not harness.benchmark_recipe.wire_verified(too_few["directions"]["server->client"])
    assert not harness.benchmark_recipe.wire_verified(too_few)
    client_delta["rx_packets_phy"] = server_delta["tx_packets_phy"] = original
    del client["stable_gbps_samples"]["rx_bytes_phy"]
    combined = harness.summarize_raw_report(native, attempt)
    assert harness.benchmark_recipe.wire_verified(combined["directions"]["client->server"])
    assert not harness.benchmark_recipe.wire_verified(combined["directions"]["server->client"])
    assert not harness.benchmark_recipe.wire_verified(combined)
    assert "rx_phy_median_gbps" not in combined

    native["settings"]["bidirectional"] = False
    with pytest.raises(ValueError, match="bidirectional bandwidth settings"):
        harness.summarize_raw_report(native, attempt)
    native["settings"]["bidirectional"] = True
    rev["direction"] = "client->server"
    with pytest.raises(ValueError, match="missing or duplicate"):
        harness.summarize_raw_report(native, attempt)


@pytest.mark.parametrize("mode", [
    ["--engine", "dpdk"], ["--engine", "ibverbs", "--test", "lat"],
    ["--transport", "udp"],
    ["--engine", "ibverbs", "--workload", "fft"],
])
def test_bidirectional_rejects_unsupported_modes(tmp_path, capsys, mode):
    args = ["--bidirectional", "--tx-port", "first", "--rx-port", "second",
            "--output-dir", str(tmp_path / "unused"), *mode]
    with pytest.raises(SystemExit) as exc:
        harness.parse_args(args)
    assert exc.value.code == 2
    assert "--bidirectional requires raw ibverbs bandwidth" in capsys.readouterr().err


def test_bidirectional_pacing_requires_rate_and_delivery_in_each_direction(launcher, tmp_path, capsys):
    fake, trace = launcher
    _, output, args = recipe_args(tmp_path, fake, """
        - id: both-ways
          title: Bidirectional pacing
          options:
            engine: ibverbs
            bidirectional: true
            packet_size: 128
            queues: 2
            pacing_gbps: [0, 5, 7, 8]
        """)
    assert harness.main(args) == 0
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert all("--bidirectional" in call and "--pacing-gbps" in call for call in calls)
    case = output / "both-ways"
    plan = json.loads((case / "plan.json").read_text())
    assert [attempt["requested_aggregate_pacing_gbps"] for attempt in plan["attempts"]] == [0, 20, 28, 32]

    def metadata(attempt):
        path = case / attempt["attempt"] / "attempt.json"
        return json.loads(path.read_text()), path

    rows, paths = zip(*(metadata(attempt) for attempt in plan["attempts"]), strict=True)
    unpaced, good, uneven, lossy = rows
    assert unpaced["rate_status"] == "unpaced"
    assert good["loss_status"] == "loss_free" and good["rate_status"] == "reached"
    assert good["tx_phy_median_gbps"] == 17.4
    assert all(side["tx_phy_median_gbps"] == 8.7 and side["rate_status"] == "reached"
               for side in good["directions"].values())
    assert uneven["tx_phy_median_gbps"] == 28 and uneven["rate_status"] == "under_target"
    assert uneven["directions"]["client->server"]["rate_status"] == "reached"
    assert uneven["directions"]["server->client"]["rate_status"] == "under_target"
    assert lossy["rate_status"] == "reached" and lossy["loss_reasons"] == "packet_loss"
    assert lossy["directions"]["client->server"]["loss_status"] == "loss_free"
    assert lossy["directions"]["server->client"]["loss_status"] == "not_loss_free"

    summary = json.loads((case / "no-drop-summary.json").read_text())
    assert summary["frame_sizes"] == [
        {"packet_size": 128, "highest_no_drop_pacing_gbps": 5, "highest_no_drop_aggregate_pacing_gbps": 20}
    ]
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "| 86 | 5 | 20 |" in report
    assert "requested rate in both directions" in report
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report

    # The offline verdict must also decline the rate when the combined record
    # looks qualified but one direction is below the rate threshold.
    good["directions"]["server->client"]["tx_phy_median_gbps"] = 8
    paths[1].write_text(json.dumps(good), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    assert "| 86 | Evidence mismatch |" in capsys.readouterr().out


@pytest.mark.parametrize("failure", [None, "unrelated_diagnostic", "no_carrier"])
def test_bidirectional_adaptive_no_drop(launcher, tmp_path, monkeypatch, capsys, failure):
    fake, _ = launcher
    monkeypatch.setenv("HARNESS_BIDI_ADAPTIVE", "1")
    if failure == "unrelated_diagnostic":
        monkeypatch.setenv("HARNESS_BIDI_UNPACED_FAILURE", "daqiri_perftest: failed to open interface")
    for port, speed in (("enp1s0f0", 50_000), ("enp1s0f1", 30_000)):
        link = harness.SYSFS / "class/net" / port
        (link / "speed").write_text(str(speed))
        (link / "carrier").write_text("0" if failure == "no_carrier" and port == "enp1s0f1" else "1")
    _, output, args = recipe_args(tmp_path, fake, """
        - id: both-ways
          title: Adaptive bidirectional pacing
          options:
            engine: ibverbs
            bidirectional: true
            adaptive_no_drop: true
            packet_size: [106, 298]
            queues: 2
            repeats: 3
        """)
    assert harness.main(args) == int(failure is not None)
    case = output / "both-ways"
    plan = json.loads((case / "plan.json").read_text())
    assert plan["adaptive_no_drop"] == {"repeats": 3, "tx_link_speed_mbps": 50_000, "rx_link_speed_mbps": 30_000}
    attempts = plan["attempts"]
    assert all(attempt["requested_aggregate_pacing_gbps"] == 4 * attempt["requested_pacing_gbps"] for attempt in attempts)
    failed = case / attempts[0]["attempt"]
    metadata = failed / "attempt.json"
    failed_row = json.loads(metadata.read_text())
    assert failed_row["status"] == "run_failed"
    verdict = json.loads((case / "no-drop-summary.json").read_text())
    small, medium = verdict["frame_sizes"]
    if failure:
        assert "zero_rx_queue" not in failed_row
        assert small["unpaced_outcome"] == "inconclusive"
        assert small["highest_verified_pacing_gbps"] is None
        assert not any(a["requested_pacing_gbps"] for a in attempts if a["packet_size"] == 106)
        return

    assert failed_row["zero_rx_queue"] == "server->client queue 0"
    for result in (small, medium):
        assert result["unpaced_outcome"] == "packet_loss"
        assert result["highest_verified_pacing_gbps"] == 6
        assert result["highest_verified_aggregate_pacing_gbps"] == 24
        assert result["highest_verified_rx_phy_median_gbps"] == 24.0
        confirmed = [a["repetition"] for a in attempts
                     if a["packet_size"] == result["packet_size"] and a["requested_pacing_gbps"] == 6]
        assert confirmed == [1, 2, 3]
    assert [a["requested_pacing_gbps"] for a in attempts if a["packet_size"] == 106][:4] == [0, 0, 0, 1]
    unequal = next(a for a in attempts if a["packet_size"] == 106 and a["requested_pacing_gbps"] == 7)
    unequal_row = json.loads((case / unequal["attempt"] / "attempt.json").read_text())
    assert unequal_row["tx_phy_median_gbps"] == 28
    assert harness.benchmark_recipe.adaptive_outcome(unequal_row, plan["pacing_target_fraction"]) == "under_target"
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "| 64 | packet loss | " in report
    assert "requested rate in both directions" in report
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report
    def check_mismatch():
        assert harness.main(["--render-report", str(output)]) == 0
        rendered = capsys.readouterr().out
        assert "1 evidence mismatch" in rendered
        assert "summary does not match the saved attempt evidence" in rendered

    native = failed / "perftest.json"
    native.write_text("{}", encoding="utf-8")
    check_mismatch()
    native.unlink()

    for key, value in (("validation_exit_code", False), ("perftest_exit_code", True)):
        metadata.write_text(json.dumps(failed_row | {key: value}), encoding="utf-8")
        check_mismatch()
    metadata.write_text(json.dumps(failed_row), encoding="utf-8")

    (failed / "stderr.log").write_text("different error", encoding="utf-8")
    check_mismatch()


def test_bidirectional_preflight_validates_reverse_queue_mtu(launcher, tmp_path):
    fake, trace = launcher
    output = tmp_path / "results"
    (harness.SYSFS / "class/net/enp1s0f1/mtu").write_text("9000")
    args = harness_args(fake, output) + [
        "--bidirectional", "--packet-size", "1024",
        "--tx-mr", "host_pinned:1024:4096", "--rx-mr", "host_pinned:2000:4096",
    ]
    assert harness.main(args) == 1
    call, = [json.loads(line) for line in trace.read_text().splitlines()]
    assert "--dry-run" in call
    row = json.loads((output / "ibverbs-1024B-r001/attempt.json").read_text())
    assert row["status"] == "preflight_failed"
    assert "RX netdev enp1s0f0" in row["error"]


def test_recipe_validates_all_cases_without_writing_output(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    _, output, args = recipe_args(tmp_path, fake, """
        - id: first
          title: First
          options:
            packet_size: [65, 66]
        - id: second
          title: Second
          options:
            engine: dpdk
            packet_size: 64
        """, defaults="  engine: ibverbs\n  packet_size: [1024]\n")
    assert harness.main([*args, "--dry-run"]) == 1
    assert not output.exists()
    calls = [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]
    assert [(option_values(call, "--engine"), option_values(call, "--packet-size")) for call in calls] == [
        (["ibverbs"], ["65"]), (["ibverbs"], ["66"]), (["dpdk"], ["64"]),
    ]
    assert all("--dry-run" in call and "--json" not in call for call in calls)
    captured = capsys.readouterr()
    assert "# Recipe case first" in captured.out
    assert "# Recipe case second" in captured.out


def test_recipe_setup_resolves_bindings_and_saves_local_snapshot(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    _, output, args = recipe_args(tmp_path, fake, """
        - id: raw-test
          title: Raw test
          options:
            tx_port: recipe-tx
            master_core: 5
        """, defaults="  engine: ibverbs\n  master_core: 4\n")
    setup = tmp_path / "local.yaml"
    setup.write_text(dedent("""\
        defaults:
          tx_port: setup-tx
          master_core: 6
        raw:
          tx_port: enp1s0f0
          master_core: 7
          app_cores: "1,2"
        ip:
          tx_netns: sender
        cases:
          raw-test:
            master_core: 9
        """), encoding="utf-8")
    assert harness.main([*args, "--setup", str(setup)]) == 0
    assert (output / "setup.yaml").read_bytes() == setup.read_bytes()
    manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["setup"] == {"source_path": str(setup.resolve()), "snapshot": "setup.yaml",
                                 "sha256": hashlib.sha256(setup.read_bytes()).hexdigest()}
    case, = manifest["cases"]
    assert case["options"]["tx_port"] == "recipe-tx"
    assert case["options"]["master_core"] == 5
    assert case["effective_options"]["tx_port"] == "enp1s0f0"
    assert case["effective_options"]["rx_port"] == "0000:01:00.1"
    assert case["effective_options"]["master_core"] == 9
    assert case["effective_options"]["app_cores"] == "1,2"
    assert case["effective_options"]["tx_netns"] is None
    plan = json.loads((output / "raw-test" / "plan.json").read_text(encoding="utf-8"))
    attempt, = plan["attempts"]
    assert option_values(attempt["perftest_argv"], "--master-core") == ["9"]
    assert option_values(attempt["perftest_argv"], "--app-cores") == ["1,2"]


def test_echo_setup_projects_shared_affinity_without_changing_bandwidth(tmp_path):
    recipe = harness.benchmark_recipe
    setup = recipe.SiteSetup(
        tmp_path / "setup.yaml", b"",
        defaults={"master_core": 0, "rx_cores": "5"},
        raw={"tx_port": "first", "rx_port": "second", "app_cores": "1,2", "tx_cores": "3"},
        ip={},
        cases={"echo-pinned": {"tx_app_cores": "6", "rx_app_cores": "7"},
               "echo-invalid": {"tx_cores": "8"}},
    )
    bw = {"engine": "ibverbs", "test": "bw"}
    echo = {"engine": "ibverbs", "test": "lat", "hardware_rtt": True,
            "tx_poll": "direct", "rx_poll": "direct"}

    def parse(case, options):
        parser = harness.point_parser()
        effective = setup.apply(case, options)
        argv = recipe.option_argv(parser, effective)
        return harness.parse_args([*argv, "--output-dir", str(tmp_path / "result")], parser=parser)

    bandwidth = parse("bandwidth", bw)
    assert (bandwidth.app_cores, bandwidth.tx_cores, bandwidth.rx_cores) == ("1,2", "3", "5")

    unpinned = parse("echo", echo)
    assert (unpinned.app_cores, unpinned.tx_cores, unpinned.rx_cores) == (None, None, None)
    assert (unpinned.master_core, unpinned.tx_port, unpinned.rx_port) == (0, "first", "second")

    pinned = parse("echo-pinned", echo)
    assert (pinned.tx_app_cores, pinned.rx_app_cores) == ("6", "7")
    assert parse("echo", echo | {"app_cores": "9,10"}).app_cores == "9,10"
    with pytest.raises(SystemExit) as exc:
        parse("echo-invalid", echo)
    assert exc.value.code == 2


@pytest.mark.parametrize(("setup_text", "diagnostic", "exit_code"), [
    (None, "--tx-port, --rx-port", 2),
    ("raw: {tx_port: named-port}", "--rx-port", 2),
    ("raw: {seconds: 5}", "setup raw has unknown fields: seconds", 1),
    ("defaults: {tx_port: [a, b]}", "setup defaults.tx_port must be a nonempty string", 1),
    ("ip: {rx_netns: sender, rx_netns: receiver}", "duplicate key 'rx_netns'", 1),
    ("cases: {typo: {master_core: 2}}", "setup cases has unknown fields: typo", 1),
])
def test_recipe_setup_rejects_missing_or_invalid_bindings(tmp_path, capsys, setup_text, diagnostic, exit_code):
    _, output, args = recipe_args(tmp_path, tmp_path / "absent", """
        - id: raw-test
          title: Raw test
          options: {engine: ibverbs}
        """, defaults="  repeats: 1\n", bind_ports=False)
    if setup_text is not None:
        setup = tmp_path / "local.yaml"
        setup.write_text(setup_text, encoding="utf-8")
        args += ["--setup", str(setup)]
    if exit_code == 2:
        with pytest.raises(SystemExit) as exc:
            harness.main([*args, "--dry-run"])
        assert exc.value.code == 2
    else:
        assert harness.main([*args, "--dry-run"]) == 1
    assert diagnostic in capsys.readouterr().err
    assert not output.exists()


def test_recipe_bundle_uses_native_attempts_and_can_render_offline(launcher, tmp_path, monkeypatch, capsys):
    fake, _ = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    recipe, output, args = recipe_args(tmp_path, fake, """
        - id: paced
          title: Paced sweep
          options:
            packet_size: [64]
            pacing_gbps: [0, 10, 11, 12]
            repeats: 2
        - id: failed
          title: Failed attempt
          options:
            packet_size: 66
        - id: unpaced
          title: Unpaced count accounting
          options:
            packet_size: 73
            repeats: 3
        """, defaults="  engine: ibverbs\n")
    assert harness.main([*args, "--source-revision", "example source"]) == 1
    manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["platform"] == "Test platform"
    assert manifest["provenance"]["source_revision"] == "example source"
    assert manifest["status"] == "failed"
    assert [(case["id"], case["status"], case["planned_attempts"]) for case in manifest["cases"]] == [
        ("paced", "completed", 8), ("failed", "failed", 1), ("unpaced", "completed", 3),
    ]
    assert manifest["cases"][0]["options"]["engine"] == "ibverbs"
    assert manifest["cases"][0]["effective_options"]["batch_size"] == harness.perftest.BW_DEFAULT_BATCH_SIZE
    assert (output / "recipe.yaml").read_bytes() == recipe.read_bytes()
    assert manifest["recipe"]["sha256"] == hashlib.sha256(recipe.read_bytes()).hexdigest()
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "Source revision example source" in report
    assert "TX port MTU 1500" in report
    assert "setup" not in manifest
    assert not (output / "setup.yaml").exists()
    assert "enp1s0f0" not in report and "0000:01:00.0" not in report
    assert "**Native no-drop verdict.**" in report
    assert "| 22 | 11 | 11 |" in report
    assert "| ibverbs | 24 | 0 / 1 | — | — | — | — | 0 / 1 | 0 / 1 | 1 run failed |" in report
    assert "300 / 255 + 45 | 2 / 3 | 1 / 3" in report
    assert "200 / 170 + 30" in report
    fake.unlink()
    recipe.unlink()
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report


def test_recipe_rejects_unbound_or_missing_no_drop_evidence(launcher, tmp_path, monkeypatch, capsys):
    fake, _ = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    _, output, args = recipe_args(tmp_path, fake, """
        - id: paced
          title: Paced sweep
          options:
            seconds: 10
            packet_size: 64
            pacing_gbps: [5, 11]
            repeats: 2
        - id: other
          title: Other pacing settings
          options:
            seconds: 9
            packet_size: 64
            pacing_gbps: 11
        """, defaults="  engine: ibverbs\n")
    assert harness.main(args) == 0
    winner = "ibverbs-64B-11Gbps-r001/attempt.json"
    path = output / "paced" / winner
    original = path.read_bytes()
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "\n| 22 | 11 | 11 |\n" in report.split("## Other pacing settings", 1)[0]

    # Same engine, size, queue count, repeat and pacing rate, but a different command and case path.
    swapped = (output / "other" / winner).read_bytes()
    for evidence, expected_status in ((swapped, "evidence mismatch"), (b"{", "evidence unavailable"),
                                      (None, "evidence unavailable")):
        if evidence is None:
            path.unlink()
        else:
            path.write_bytes(evidence)
        capsys.readouterr()
        assert harness.main(["--render-report", str(output)]) == 0
        rendered = capsys.readouterr().out.split("## Other pacing settings", 1)[0]
        assert f"1 {expected_status}" in rendered
        assert "| 22 | Evidence mismatch | — |" in rendered
        assert "| ibverbs | 22 | 5 | 5 | 2 / 2 |" in rendered
        assert "\n| 22 | 11 | 11 |\n" not in rendered

    # A stale native verdict cannot substitute for missing measured PHY rates either.
    row = json.loads(original)
    row["tx_phy_median_gbps"] = None
    path.write_text(json.dumps(row), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    assert "| 22 | Evidence mismatch | — |" in capsys.readouterr().out


def test_recipe_interrupt_retains_future_plans(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    _, output, args = recipe_args(tmp_path, fake, """
        - id: first
          title: First
          options:
            packet_size: 64
            pacing_gbps: [5, 11, 15]
            repeats: 2
        - id: later
          title: Later
          options:
            packet_size: 1024
        """, defaults="  engine: ibverbs\n")

    run_logged = harness.run_logged

    def interrupt(argv, stdout, stderr):
        if stderr.parent.name.endswith("11Gbps-r002"):
            raise KeyboardInterrupt
        return run_logged(argv, stdout, stderr)

    monkeypatch.setattr(harness, "run_logged", interrupt)
    assert harness.main(args) == 130
    manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["status"] == "interrupted"
    assert [case["status"] for case in manifest["cases"]] == ["interrupted", "pending"]
    assert (output / "later" / "plan.json").is_file()
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "1 interrupted" in report
    assert "| ibverbs | 22 | 15 | 15 | 0 / 2 |" in report
    assert "**Native no-drop verdict (interrupted).**" in report
    assert "| 22 | 5 | 5 |" in report
    assert "| ibverbs | 982 | 0 / 1 | — | — | — | — | 0 / 1 | 0 / 1 | 1 not run |" in report


@pytest.mark.parametrize(("cases", "defaults", "message", "exit_code"), [
    ("- {id: bad, title: Bad, options: {engine: ibverbs, engine: dpdk}}\n", "",
     "duplicate key 'engine'", 1),
    ("- {id: same, title: First, options: {}}\n- {id: same, title: Second, options: {}}\n", "",
     "duplicate recipe case id", 1),
    ("- {id: ../escape, title: Bad, options: {}}\n", "", "safe lowercase slug", 1),
    ("- {id: com1, title: Bad, options: {}}\n", "", "safe lowercase slug", 1),
    ("- {id: bad, title: Bad, options: {queues: true}}\n", "", "list of scalars", 1),
    ("- {id: bad, title: Bad, options: {packet_size: []}}\n", "", "list of scalars", 1),
    ("- {id: bad, title: Bad, options: {output_dir: elsewhere}}\n", "", "runtime-only recipe option", 2),
    ("- {id: bad, title: Bad, options: {seconds: [2, 10]}}\n", "", "requires a single value", 2),
    ("- {id: bad, title: Bad, options: {adaptive_no_drop: 'true'}}\n", "", "requires a boolean", 2),
    ("- {id: bad, title: Bad, options: {adaptive_no_drop: 1}}\n", "", "requires a boolean", 2),
    ("- {id: bad, title: Bad, options: {seconds: 10}}\n", "  seconds: [2, 10]\n",
     "requires a single value", 2),
])
def test_recipe_rejects_invalid_inputs(tmp_path, capsys, cases, defaults, message, exit_code):
    _, output, args = recipe_args(tmp_path, tmp_path / "absent", cases, defaults=defaults)
    if exit_code == 2:
        with pytest.raises(SystemExit) as exc:
            harness.main(args)
        assert exc.value.code == 2
    else:
        assert harness.main(args) == 1
    assert message in capsys.readouterr().err
    assert not output.exists()


@pytest.mark.parametrize(("profiles", "message", "exit_code"), [
    ("[]", "link_profiles must be a nonempty mapping", 1),
    ("{}", "link_profiles must be a nonempty mapping", 1),
    ("{100: {}}", "expected a string key", 1),
    ('{"0": {}}', "quoted positive integer", 1),
    ('{"100": null}', "100 Gbps must be a mapping", 1),
    ('{"100": {repeats: 1}}', "unknown fields: repeats", 1),
    ('{"100": {cases: [raw-test]}}', "cases must be a mapping", 1),
    ('{"100": {cases: {}}}', "must select at least one recipe case", 1),
    ('{"100": {cases: {missing: {}}}}', "cases has unknown fields: missing", 1),
    ('{"100": {cases: {raw-test: null}}}', "must be an options mapping", 1),
    ('{"100": {cases: {raw-test: {output_dir: elsewhere}}}}', "runtime-only recipe option", 2),
])
def test_recipe_rejects_invalid_link_profiles(tmp_path, capsys, profiles, message, exit_code):
    recipe, output, args = recipe_args(tmp_path, tmp_path / "absent", """
        - {id: raw-test, title: Raw test, options: {engine: ibverbs}}
        """)
    with recipe.open("a", encoding="utf-8") as handle:
        handle.write(f"link_profiles: {profiles}\n")
    args += ["--link-speed-gbps", "100"]
    if exit_code == 2:
        with pytest.raises(SystemExit) as exc:
            harness.main(args)
        assert exc.value.code == 2
    else:
        assert harness.main(args) == 1
    assert message in capsys.readouterr().err
    assert not output.exists()


def test_recipe_link_profile_validates_selected_cases_in_recipe_order(launcher, tmp_path, monkeypatch):
    fake, trace = launcher
    recipe, output, args = recipe_args(tmp_path, fake, """
        - {id: first, title: First, options: {engine: ibverbs, packet_size: 106}}
        - {id: second, title: Second, options: {engine: ibverbs, packet_size: 512}}
        - {id: third, title: Third, options: {engine: ibverbs, packet_size: 1024}}
        """)
    with recipe.open("a", encoding="utf-8") as handle:
        handle.write('link_profiles: {"200": {cases: {third: {}, first: {packet_size: [256, 300]}}}}\n')
    monkeypatch.setattr(harness, "link_speed_mbps", lambda *args: 200_000)
    assert harness.main([*args, "--link-speed-gbps", "200", "--case-family", "raw", "--dry-run"]) == 0
    calls = [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]
    assert [option_values(call, "--packet-size") for call in calls] == [["256"], ["300"], ["1024"]]
    assert all("--dry-run" in call for call in calls)
    assert not output.exists()


@pytest.mark.parametrize("value", ['"true"', "1", "null"])
def test_recipe_requires_boolean_pcie_attachment_policy(tmp_path, capsys, value):
    recipe, output, args = recipe_args(tmp_path, tmp_path / "absent", """
        - {id: raw-test, title: Raw test, options: {engine: ibverbs}}
        """)
    with recipe.open("a", encoding="utf-8") as handle:
        handle.write(f"require_distinct_pcie_attachments: {value}\n")
    assert harness.main(args) == 1
    assert "require_distinct_pcie_attachments must be a boolean" in capsys.readouterr().err
    assert not output.exists()


def test_recipe_preserves_hardware_echo_methods_and_rejects_software_fallback(
    launcher, tmp_path, monkeypatch
):
    fake, trace = launcher

    def run(commands, directory, prefix, timeout):
        log_prefix = "" if prefix == "perftest" else "validation."
        codes = {}
        for role, argv in commands.items():
            with (directory / role / f"{log_prefix}stdout.log").open("wb") as stdout, (
                directory / role / f"{log_prefix}stderr.log"
            ).open("wb") as stderr:
                codes[role] = subprocess.run(argv, stdout=stdout, stderr=stderr, timeout=timeout).returncode
        return harness.PeerStatuses(codes, None, False)

    monkeypatch.setattr(harness, "run_ip_commands", run)
    monkeypatch.setattr(harness.os, "sched_getaffinity", lambda _: {1, 2, 3}, raising=False)
    monkeypatch.setattr(harness.perftest, "isolated_cpus", lambda: {2, 3})
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    _, output, args = recipe_args(tmp_path, fake, """
        - id: echo
          title: Raw echo
          options:
            engine: ibverbs
            test: lat
            hardware_rtt: true
            packet_size: [64, 128]
            samples: 5
            warmup_samples: 1
            tx_poll: direct
            rx_poll: direct
        """)
    assert harness.main(args) == 1

    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    for role, netdev, peer_mac, cpu in (
        ("server", "enp1s0f1", "02:00:00:00:00:01", "2"),
        ("client", "enp1s0f0", "02:00:00:00:00:02", "3"),
    ):
        peer_calls = [call for call in calls if option_values(call, "--role") == [role]]
        assert len(peer_calls) == 4
        for call in peer_calls:
            assert option_values(call, "--interface") == [netdev]
            assert option_values(call, "--peer-mac") == [peer_mac]
            assert option_values(call, "--control") == ["127.0.0.1:18500"]
            assert option_values(call, "--app-cores") == [cpu]
            assert option_values(call, "--tx-poll") == option_values(call, "--rx-poll") == ["direct"]

    assert (output / "echo/ibverbs-64B-r001/client/samples.csv").is_file()
    with (output / "echo/latency.csv").open(newline="", encoding="utf-8") as stream:
        row, = csv.DictReader(stream)
    assert row["software_method"] == "application_rtt"
    assert row["hardware_method"] == "reply_rx_hw_minus_request_tx_cqe"
    assert (row["hardware_min_ns"], row["hardware_median_ns"], row["hardware_p99_ns"]) == ("2000", "2100", "2300")
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "UDP payload (bytes)" in report and "Minimum (ns)" in report
    assert "| ibverbs | 22 | 1 / 1 |" in report
    assert "| ibverbs | 86 | 0 / 1 | 1 report invalid |" in report
    assert "Hardware echo latency" in report
    assert r"application\_rtt" not in report
    error = json.loads((output / "echo/ibverbs-128B-r001/attempt.json").read_text())["error"]
    assert "hardware echo measurements are unavailable" in error


def test_recipe_reports_paired_ip_latency(ip_peers, tmp_path, monkeypatch, capsys):
    fake, _ = ip_peers
    monkeypatch.setattr(harness.benchmark_recipe.socket, "gethostname", lambda: "private-host")
    monkeypatch.setattr(harness, "system_model", lambda: "Test system model")
    _, output, args = recipe_args(tmp_path, fake, """
        - id: tcp-latency
          title: TCP latency
          options:
            test: lat
            transport: tcp
            message_size: [64, 67]
            samples: 5
        """, defaults="  repeats: 1\n", bind_ports=False)
    setup = tmp_path / "local.yaml"
    setup.write_text(dedent("""\
        defaults:
          master_core: 6
        ip:
          tx_port: eth0
          rx_port: eth0
          tx_netns: sender
          rx_netns: receiver
          tx_address: 192.0.2.1
          rx_address: 192.0.2.2
        cases:
          tcp-latency:
            rx_app_cores: 8
        """), encoding="utf-8")
    assert harness.main([*args, "--setup", str(setup)]) == 1
    manifest_file = output / "manifest.json"
    manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
    assert manifest["provenance"]["hostname"] == "private-host"
    assert manifest["cases"][0]["effective_options"]["master_core"] == 6
    assert manifest["cases"][0]["effective_options"]["tx_address"] == "192.0.2.1"
    assert manifest["cases"][0]["effective_options"]["rx_app_cores"] == "8"
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "TX port MTU 1500" in report
    assert "System model Test system model" in report
    for detail in ("private-host", "eth0", "0000:01:00.1", "192.0.2.1", "sender",
                   "master core", "rx app cores", "local.yaml", "setup.yaml"):
        assert detail not in report
    assert "| tcp | 64 | 1 / 1 | — |" in report
    assert "| tcp | 67 | 0 / 1 | 1 report invalid |" in report
    assert r"application\_rtt" not in report
    assert r"rx\_hw\_minus\_tx\_cqe" in report
    assert "client-&gt;server" in report
    assert "Median (ns)" in report
    assert "wire path as unverified by directional PHY evidence" in report

    manifest["cases"][0]["error"] = "could not bind private network endpoint"
    manifest_file.write_text(json.dumps(manifest), encoding="utf-8")
    plan_file = output / "tcp-latency" / "plan.json"
    plan = json.loads(plan_file.read_text(encoding="utf-8"))
    plan["ports"]["tx"]["error"] = "failed to verify private address"
    plan_file.write_text(json.dumps(plan), encoding="utf-8")
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report


@pytest.mark.parametrize("method", ["application_rtt", "tx_submit_to_rx_delivery"])
def test_report_latency_shows_outcomes_and_only_relevant_metrics(method):
    lane = {"direction": "client->server", "queue": 0, "timeouts": 0, "software_method": method,
            "software_samples": 5, "software_min_ns": 11, "software_median_ns": 12,
            "software_p95_ns": 13, "software_p99_ns": 14}
    group = {("ibverbs", 64, None, None): [{"status": "completed", "repetition": 1, "latency": [lane]}]}
    report = "\n".join(harness.benchmark_recipe.render_latency(group, raw=True))
    assert "| ibverbs | 22 | 1 / 1 | — |" in report
    assert r"application\_rtt" not in report
    if method == "application_rtt":
        assert "This case has no one-way or hardware echo latency measurements." in report
        assert "Minimum (ns)" not in report
    else:
        assert r"tx\_submit\_to\_rx\_delivery" in report
        assert "| 11 | 12 | 13 | 14 |" in report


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
        assert "--pacing-gbps" not in call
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


def test_pacing_dry_run_expands_sizes_rates_and_repeats(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    output = tmp_path / "pacing-results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    args = harness_args(fake, output) + [
        "--packet-size", "64", "--packet-size", "1024", "--queues", "2", "--repeats", "2",
        "--pacing-gbps", "0", "--pacing-gbps", "15", "--dry-run",
    ]
    assert harness.main(args) == 0
    assert not output.exists()
    plan, _ = json.JSONDecoder().raw_decode(capsys.readouterr().out)
    assert plan["offered_load"] == "pacing_sweep"
    assert plan["pacing_gbps"] == [0, 15]
    expected = [(size, rate, repeat) for size in (64, 1024) for rate in (0, 15) for repeat in (1, 2)]
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert len(calls) == len(plan["attempts"]) == len(expected)
    for (size, rate, repeat), attempt, call in zip(expected, plan["attempts"], calls):
        assert attempt["attempt"] == f"ibverbs-{size}B-{rate}Gbps-r{repeat:03}"
        assert attempt["requested_pacing_gbps"] == rate
        assert attempt["requested_aggregate_pacing_gbps"] == 2 * rate
        assert option_values(call, "--packet-size") == [str(size)]
        for argv in (call, attempt["perftest_argv"]):
            assert option_values(argv, "--pacing-gbps") == [str(rate)]
        assert "--dry-run" in call


@pytest.mark.parametrize(("engine", "options", "diagnostic"), [
    (["--engine", "ibverbs"], ["--pacing-gbps", "-1"], "expected a whole Gbps value"),
    (["--engine", "ibverbs"], ["--pacing-gbps", "4295"], "expected a whole Gbps value"),
    (["--engine", "ibverbs"], ["--pacing-gbps", "1.5"], "expected a whole Gbps value"),
    (["--engine", "ibverbs"], ["--pacing-gbps", "0", "--pacing-gbps", "0"], "selections must be distinct"),
    (["--engine", "ibverbs"], ["--test", "lat", "--pacing-gbps", "0"], "requires raw ibverbs bandwidth"),
    (["--engine", "dpdk"], ["--pacing-gbps", "1"], "requires raw ibverbs bandwidth"),
    (["--engine", "ibverbs", "--engine", "dpdk"], ["--pacing-gbps", "1"], "requires raw ibverbs bandwidth"),
    (["--transport", "roce"], ["--pacing-gbps", "1"], "requires raw ibverbs bandwidth"),
    (["--engine", "ibverbs"], ["--adaptive-no-drop", "--pacing-gbps", "0"], "not allowed with argument"),
    (["--engine", "ibverbs"], ["--test", "lat", "--adaptive-no-drop"], "requires raw ibverbs bandwidth"),
    (["--engine", "dpdk"], ["--adaptive-no-drop"], "requires raw ibverbs bandwidth"),
    (["--engine", "ibverbs", "--engine", "dpdk"], ["--adaptive-no-drop"], "requires raw ibverbs bandwidth"),
    (["--transport", "roce"], ["--adaptive-no-drop"], "requires raw ibverbs bandwidth"),
    (["--transport", "udp", "--transport", "tcp"], ["--adaptive-no-drop"], "UDP bandwidth exclusively"),
    (["--transport", "udp"], ["--test", "lat", "--adaptive-no-drop"], "UDP bandwidth exclusively"),
    (["--transport", "udp"], ["--pacing-gbps", "1"], "requires raw ibverbs bandwidth exclusively"),
])
def test_pacing_sweep_rejects_invalid_arguments(engine, options, diagnostic, capsys):
    with pytest.raises(SystemExit) as exc:
        harness.parse_args(harness_args("perftest", "results")[:-2] + engine + options)
    assert exc.value.code == 2
    assert diagnostic in capsys.readouterr().err


def test_pacing_sweep_selects_only_rates_passing_all_repeats(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    output = tmp_path / "pacing-results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    base = harness_args(fake, output) + ["--queues", "2", "--repeats", "2"]
    rates = ["--pacing-gbps", "0", "--pacing-gbps", "5", "--pacing-gbps", "10", "--pacing-gbps", "12"]
    assert harness.main(base + rates + ["--packet-size", "64", "--packet-size", "69"]) == 0
    with (output / "summary.csv").open(newline="") as stream:
        rows = {row["attempt"]: row for row in csv.DictReader(stream)}
    assert all(row["status"] == "completed" for row in rows.values())
    assert rows["ibverbs-64B-0Gbps-r001"]["rate_status"] == "unpaced"
    success = rows["ibverbs-64B-5Gbps-r002"]
    assert success["requested_pacing_gbps"] == "5"
    assert success["requested_aggregate_pacing_gbps"] == "10"
    assert float(success["tx_phy_median_gbps"]) == 10
    assert success["loss_status"] == "loss_free"
    assert success["wire_evidence"] == "directional_phy_samples"
    assert rows["ibverbs-64B-10Gbps-r001"]["loss_status"] == "loss_free"
    loss = rows["ibverbs-64B-10Gbps-r002"]
    assert loss["loss_reasons"] == "packet_loss"
    assert loss["loss_status"] == "not_loss_free" and loss["rate_status"] == "reached"
    low = rows["ibverbs-64B-12Gbps-r001"]
    assert low["loss_status"] == "loss_free" and low["rate_status"] == "under_target"
    missing = rows["ibverbs-69B-5Gbps-r001"]
    assert missing["loss_status"] == "loss_free" and missing["rate_status"] == "missing_tx_phy_rate"
    assert missing["wire_evidence"] == "unverified"
    summary = json.loads((output / "no-drop-summary.json").read_text())
    assert summary["queues"] == 2 and summary["pacing_target_fraction"] == 0.98
    assert summary["interrupted"] is False
    assert summary["frame_sizes"] == [
        {"packet_size": 64, "highest_no_drop_pacing_gbps": 5, "highest_no_drop_aggregate_pacing_gbps": 10},
        {"packet_size": 69, "highest_no_drop_pacing_gbps": None, "highest_no_drop_aggregate_pacing_gbps": None},
    ]
    metadata = json.loads((output / "ibverbs-64B-5Gbps-r002/attempt.json").read_text())
    assert metadata["requested_pacing_gbps"] == 5 and metadata["rate_status"] == "reached"


@pytest.mark.parametrize(("size", "cap", "phy_rate"), [(128, 38, 33.235), (320, 46, 43.711)])
def test_raw_pacing_qualifies_on_wire_rate_and_renders_historical_bundles(launcher, tmp_path, capsys,
                                                                        size, cap, phy_rate):
    fake, _ = launcher
    _, output, args = recipe_args(tmp_path, fake, f"""
        - id: paced
          title: Raw wire-rate pacing
          options:
            engine: ibverbs
            packet_size: {size}
            pacing_gbps: {cap}
        """)
    assert harness.main(args) == 0
    case = output / "paced"
    plan_path = case / "plan.json"
    plan = json.loads(plan_path.read_text())
    attempt, = plan["attempts"]
    attempt_path = case / attempt["attempt"] / "attempt.json"
    row = json.loads(attempt_path.read_text())
    summary_path = case / "no-drop-summary.json"
    summary = json.loads(summary_path.read_text())
    result, = summary["frame_sizes"]
    assert row["tx_phy_median_gbps"] == phy_rate
    assert row["tx_phy_packets_delta"] == 150
    assert row["loss_status"] == "loss_free" and row["rate_status"] == "reached"
    assert result["highest_no_drop_pacing_gbps"] == cap
    report = (output / "report.md").read_text(encoding="utf-8")
    assert f"| {size - 42} | {cap} | {cap} |" in report
    assert f"{phy_rate:.3f}" in report
    assert "preamble and interframe gap" in report
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report

    # Reproduce a report recorded before the raw pacing basis was persisted.
    del attempt["pacing_rate_basis"]
    del row["pacing_rate_basis"]
    row["rate_status"] = "under_target"
    result["highest_no_drop_pacing_gbps"] = result["highest_no_drop_aggregate_pacing_gbps"] = None
    for path, data in ((plan_path, plan), (attempt_path, row), (summary_path, summary)):
        path.write_text(json.dumps(data), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    historical = capsys.readouterr().out
    assert "Evidence mismatch" not in historical
    assert f"| {size - 42} | No qualified rate | — |" in historical

    # A row cannot switch the basis of that historical plan.
    row.update(pacing_rate_basis="ethernet_wire", rate_status="reached")
    result["highest_no_drop_pacing_gbps"] = result["highest_no_drop_aggregate_pacing_gbps"] = cap
    for path, data in ((attempt_path, row), (summary_path, summary)):
        path.write_text(json.dumps(data), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    revised = capsys.readouterr().out
    assert "1 evidence mismatch" in revised
    assert f"| {size - 42} | Evidence mismatch | — |" in revised


def test_pacing_sweep_excludes_failed_and_invalid_attempts(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    output = tmp_path / "failure-results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    args = harness_args(fake, output) + [
        "--packet-size", "65", "--packet-size", "66", "--packet-size", "72", "--pacing-gbps", "5",
    ]
    assert harness.main(args) == 1
    with (output / "summary.csv").open(newline="") as stream:
        validation, failed_run, invalid_report = list(csv.DictReader(stream))
    assert validation["status"] == "validation_failed"
    assert failed_run["status"] == "run_failed" and failed_run["loss_status"] == ""
    assert invalid_report["status"] == "report_invalid"
    assert "requested pacing rate" in invalid_report["error"]
    summary = json.loads((output / "no-drop-summary.json").read_text())
    assert [entry["packet_size"] for entry in summary["frame_sizes"]] == [65, 66, 72]
    assert all(entry["highest_no_drop_pacing_gbps"] is None for entry in summary["frame_sizes"])


def test_pacing_sweep_marks_interrupted_summary(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    output = tmp_path / "interrupted-results"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    run_attempt = harness.run_attempt

    def interrupt_attempt(attempt, *args):
        if attempt["requested_pacing_gbps"] == 10 and attempt["repetition"] == 2:
            return {"attempt": attempt["attempt"], "status": "interrupted", "error": "interrupted"}
        return run_attempt(attempt, *args)

    monkeypatch.setattr(harness, "run_attempt", interrupt_attempt)
    args = harness_args(fake, output) + ["--packet-size", "64", "--pacing-gbps", "5", "--pacing-gbps", "10",
                                        "--pacing-gbps", "15", "--repeats", "2"]
    assert harness.main(args) == 130
    summary = json.loads((output / "no-drop-summary.json").read_text())
    assert summary["interrupted"] is True
    assert summary["frame_sizes"][0]["highest_no_drop_pacing_gbps"] == 5
    assert not (output / "ibverbs-64B-15Gbps-r001").exists()


def test_adaptive_dry_run_validates_baselines_and_one_example_per_size(launcher, tmp_path, monkeypatch, capsys):
    fake, trace = launcher
    output = tmp_path / "adaptive-dry-run"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    args = harness_args(fake, output) + ["--adaptive-no-drop", "--packet-size", "106", "--packet-size", "8064",
                                       "--repeats", "2", "--seconds", "30"]
    assert harness.main(args + ["--dry-run"]) == 0
    assert not output.exists()
    plan, _ = json.JSONDecoder().raw_decode(capsys.readouterr().out)
    assert plan["offered_load"] == "adaptive_no_drop"
    assert plan["dry_run_pacing_example_gbps"] == 1
    assert "runtime" in plan["dry_run_note"]
    assert [attempt["requested_pacing_gbps"] for attempt in plan["attempts"]] == [0, 0, 0, 0, 1, 1]
    assert all(attempt["requested_measurement_seconds"] == 30 and attempt["requested_warmup_seconds"] == 2
               for attempt in plan["attempts"])
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert len(calls) == 6
    assert all("--dry-run" in call and option_values(call, "--seconds") == ["30"] for call in calls)


def test_adaptive_recipe_confirms_highest_rate_and_skips_clean_frame(launcher, tmp_path, monkeypatch, capsys):
    fake, _ = launcher
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    for name in ("enp1s0f0", "enp1s0f1"):
        (harness.SYSFS / "class/net" / name / "mtu").write_text("9000")
    (harness.SYSFS / "class/net/enp1s0f0/speed").write_text("50000")
    _, output, args = recipe_args(tmp_path, fake, """
        - id: adaptive
          title: Adaptive raw bandwidth
          options:
            adaptive_no_drop: true
            packet_size: [106, 8064]
            seconds: 30
            queues: 2
            repeats: 2
        """, defaults="  engine: ibverbs\n")
    case_dir = output / "adaptive"
    run_attempt = harness.run_attempt

    def require_persisted_plan(attempt, *args):
        plan = json.loads((case_dir / "plan.json").read_text(encoding="utf-8"))
        assert attempt in plan["attempts"]
        assert option_values(attempt["perftest_argv"], "--seconds") == ["30"]
        return run_attempt(attempt, *args)

    monkeypatch.setattr(harness, "run_attempt", require_persisted_plan)
    assert harness.main(args) == 0
    plan = json.loads((case_dir / "plan.json").read_text(encoding="utf-8"))
    assert plan["adaptive_no_drop"] == {"repeats": 2, "tx_link_speed_mbps": 50_000}
    with (case_dir / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert [row["attempt"] for row in rows] == [attempt["attempt"] for attempt in plan["attempts"]]
    assert [int(row["requested_pacing_gbps"]) for row in rows if row["packet_size"] == "8064"] == [0, 0]
    small = [row for row in rows if row["packet_size"] == "106"]
    assert [int(row["requested_pacing_gbps"]) for row in small[:8]] == [0, 0, 23, 11, 5, 8, 9, 10]
    assert small[8]["loss_reasons"] == "packet_loss" and small[8]["repetition"] == "2"
    under_target = small[3]
    assert under_target["rate_status"] == "under_target"
    assert under_target["loss_reasons"] == "packet_loss"
    verdict = json.loads((case_dir / "no-drop-summary.json").read_text(encoding="utf-8"))
    assert verdict["mode"] == "adaptive_no_drop" and not verdict["interrupted"]
    assert verdict["frame_sizes"] == [
        {"packet_size": 106, "unpaced_outcome": "packet_loss", "unpaced_tx_phy_median_gbps": 40.0,
         "unpaced_rx_phy_median_gbps": 40.0, "highest_verified_pacing_gbps": 9,
         "highest_verified_aggregate_pacing_gbps": 18, "highest_verified_rx_phy_median_gbps": 18 * (110 / 130)},
        {"packet_size": 8064, "unpaced_outcome": "loss_free", "unpaced_tx_phy_median_gbps": 99.0,
         "unpaced_rx_phy_median_gbps": 98.0, "highest_verified_pacing_gbps": None,
         "highest_verified_aggregate_pacing_gbps": None, "highest_verified_rx_phy_median_gbps": None},
    ]
    manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["cases"][0]["planned_attempts"] == len(rows)
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "| 64 | packet loss | 40.000 | 9 | 18 | 15.231 |" in report
    assert "| 8022 | loss free | 98.000 | — | — | — |" in report
    assert "0 / 2 | 1 under target" in report
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report
    native_report = case_dir / "ibverbs-106B-9Gbps-r001" / "perftest.json"
    original_report = native_report.read_bytes()
    altered_report = json.loads(original_report)
    altered_report["cases"][0]["counters"][0]["stable_gbps_samples"]["rx_bytes_phy"] = [17.0] * 3
    native_report.unlink()
    for status in ("unavailable", "mismatch"):
        if status == "mismatch":
            native_report.write_text(json.dumps(altered_report), encoding="utf-8")
        assert harness.main(["--render-report", str(output)]) == 0
        rendered = capsys.readouterr().out
        assert f"1 evidence {status}" in rendered
        assert "summary does not match the saved attempt evidence" in rendered
        assert "| 64 | packet loss |" not in rendered
    native_report.write_bytes(original_report)

    # Even byte-for-byte identical evidence cannot satisfy the same saved attempt twice.
    plan["attempts"].append(plan["attempts"][0])
    (case_dir / "plan.json").write_text(harness.json_text(plan), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 1
    assert "duplicate attempt id" in capsys.readouterr().err


@pytest.mark.parametrize(("field", "diagnostic"), [
    ("seconds", "requested seconds"),
    ("warmup_seconds", "requested warmup_seconds"),
    ("measurement", "lane measurement duration"),
])
def test_adaptive_rejects_incorrect_native_duration(launcher, tmp_path, monkeypatch, field, diagnostic):
    fake, _ = launcher
    output = tmp_path / "adaptive-duration"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    run_logged = harness.run_logged

    def stale_report(argv, stdout, stderr):
        code = run_logged(argv, stdout, stderr)
        if "--json" in argv:
            path = Path(option_values(argv, "--json")[0])
            data = json.loads(path.read_text(encoding="utf-8"))
            if field == "measurement":
                for lane in data["cases"][0]["measurements"]:
                    lane["seconds"] = 1.0
            else:
                data["settings"][field] = 1
            path.write_text(json.dumps(data), encoding="utf-8")
        return code

    monkeypatch.setattr(harness, "run_logged", stale_report)
    args = harness_args(fake, output) + ["--adaptive-no-drop", "--packet-size", "64", "--seconds", "30"]
    assert harness.main(args) == 1
    plan = json.loads((output / "plan.json").read_text(encoding="utf-8"))
    attempt, = plan["attempts"]
    assert attempt["requested_measurement_seconds"] == 30
    assert attempt["requested_warmup_seconds"] == 2
    evidence = json.loads((output / attempt["attempt"] / "attempt.json").read_text(encoding="utf-8"))
    assert evidence["status"] == "report_invalid"
    assert diagnostic in evidence["error"]


def test_adaptive_baseline_requires_distinct_repeats_and_excludes_damaged_phy_evidence():
    one = {"status": "completed", "repetition": 1, "requested_pacing_gbps": 0, "rate_status": "unpaced",
           "loss_status": "loss_free", "loss_reasons": "", "wire_evidence": "directional_phy_samples",
           "validation_exit_code": 0, "perftest_exit_code": 0, "tx_packets": 100, "rx_packets": 98,
           "rx_drain_packets": 2, "tx_errors": 0, "rx_errors": 0, "tx_phy_packets_delta": 110,
           "rx_phy_packets_delta": 109, "tx_phy_samples": 3, "rx_phy_samples": 3,
           "tx_phy_median_gbps": 100.0, "rx_phy_median_gbps": 99.0}
    two = one | {"repetition": 2}
    baseline = harness.benchmark_recipe.adaptive_baseline
    assert baseline([one, two], 2, 0.98) == ("loss_free", [one, two])
    assert baseline([one, one], 2, 0.98) == ("inconclusive", [])
    assert baseline([one, two | {"repetition": 2.0}], 2, 0.98) == ("inconclusive", [])
    assert baseline([one, two | {"loss_reasons": "packet_loss"}], 2, 0.98) == ("inconclusive", [one])
    assert baseline([one, two | {"loss_status": "not_loss_free"}], 2, 0.98) == ("inconclusive", [one])
    # A damaged attempt that mentions packet loss is excluded from the verdict and PHY medians.
    damaged = {key: value for key, value in two.items() if key != "rx_phy_median_gbps"}
    for attempt in (damaged, two | {"tx_phy_samples": 0}, two | {"rx_phy_packets_delta": 95},
                    two | {"tx_phy_median_gbps": float("inf")}, two | {"perftest_exit_code": 1},
                    two | {"requested_measurement_seconds": 30, "measurement_seconds": 1}):
        attempt |= {"loss_status": "not_loss_free", "loss_reasons": "packet_loss"}
        assert baseline([one, attempt], 2, 0.98) == ("inconclusive", [one])
    under_target = one | {"requested_pacing_gbps": 120, "requested_aggregate_pacing_gbps": 120,
                          "rate_status": "under_target"}
    report = harness.benchmark_recipe.render_bandwidth({("ibverbs", 106, 120, 120): [under_target]},
                                                      raw=True, target_fraction=0.98, adaptive_repeats=2)
    assert any(line.endswith("| 1 / 1 | 0 / 2 | 1 under target |") for line in report)


def test_raw_adaptive_recipe_fails_with_completed_attempt_but_no_verified_result(launcher, tmp_path):
    fake, _ = launcher
    _, output, args = recipe_args(tmp_path, fake, """
        - id: adaptive
          title: Adaptive raw bandwidth
          options:
            engine: ibverbs
            packet_size: [64, 69]
            adaptive_no_drop: true
        """)
    assert harness.main(args) == 1
    case = output / "adaptive"
    with (case / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert [(row["status"], row["wire_evidence"]) for row in rows] == [
        ("completed", "directional_phy_samples"), ("completed", "unverified")]
    clean, missing = json.loads((case / "no-drop-summary.json").read_text())["frame_sizes"]
    assert clean["unpaced_outcome"] == "loss_free"
    assert missing["unpaced_outcome"] == "inconclusive"
    assert missing["highest_verified_pacing_gbps"] is None
    assert json.loads((output / "manifest.json").read_text())["cases"][0]["status"] == "failed"


@pytest.mark.parametrize(("link_speed_mbps", "probe_rate"), [(None, 23), (12_000, 12)])
def test_adaptive_requires_wire_evidence_and_preserves_execution_failure(
    launcher, tmp_path, monkeypatch, link_speed_mbps, probe_rate,
):
    fake, _ = launcher
    output = tmp_path / "adaptive-inconclusive"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    if link_speed_mbps is not None:
        (harness.SYSFS / "class/net/enp1s0f0/speed").write_text(str(link_speed_mbps))
    args = harness_args(fake, output) + ["--adaptive-no-drop", "--packet-size", "65", "--packet-size", "69",
                                       "--packet-size", "107"]
    assert harness.main(args) == 1
    plan = json.loads((output / "plan.json").read_text(encoding="utf-8"))
    assert plan["adaptive_no_drop"]["tx_link_speed_mbps"] == link_speed_mbps
    assert [(a["packet_size"], a["requested_pacing_gbps"]) for a in plan["attempts"]] == [
        (65, 0), (69, 0), (107, 0), (107, probe_rate),
    ]
    with (output / "summary.csv").open(newline="") as stream:
        failed, missing_baseline, baseline, missing_probe = list(csv.DictReader(stream))
    assert failed["status"] == "validation_failed"
    assert baseline["loss_reasons"] == "packet_loss"
    assert missing_probe["loss_reasons"] == "packet_loss" and missing_probe["wire_evidence"] == "unverified"
    assert missing_baseline["wire_evidence"] == "unverified"
    summary = json.loads((output / "no-drop-summary.json").read_text(encoding="utf-8"))
    assert [row["unpaced_outcome"] for row in summary["frame_sizes"]] == ["inconclusive", "inconclusive", "packet_loss"]
    assert all(row["highest_verified_pacing_gbps"] is None for row in summary["frame_sizes"])


def test_adaptive_interrupt_preserves_next_confirmation_without_qualifying_probe(launcher, tmp_path, monkeypatch):
    fake, _ = launcher
    output = tmp_path / "adaptive-interrupted"
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "Spark"))
    run_logged = harness.run_logged

    def interrupt(argv, stdout, stderr):
        if stderr.parent.name.endswith("10Gbps-r002"):
            raise KeyboardInterrupt
        return run_logged(argv, stdout, stderr)

    monkeypatch.setattr(harness, "run_logged", interrupt)
    args = harness_args(fake, output) + ["--adaptive-no-drop", "--packet-size", "106", "--repeats", "2"]
    assert harness.main(args) == 130
    plan = json.loads((output / "plan.json").read_text(encoding="utf-8"))
    stopped = plan["attempts"][-1]
    assert stopped["attempt"] == "ibverbs-106B-10Gbps-r002"
    evidence = json.loads((output / stopped["attempt"] / "attempt.json").read_text(encoding="utf-8"))
    assert evidence["status"] == "interrupted"
    summary = json.loads((output / "no-drop-summary.json").read_text(encoding="utf-8"))
    assert summary["interrupted"] and summary["frame_sizes"][0]["highest_verified_pacing_gbps"] is None


@pytest.mark.parametrize(("changes", "loss_reasons", "deltas", "wire_evidence"), [
    ({}, "", (500, 460), "directional_phy_samples"),
    ({2: {"packets": 159}, 3: {"packets": 91}}, "excess_rx_packets|packet_loss",
     (500, 460), "directional_phy_samples"),
    ({2: {"errors": 1}}, "application_errors", (500, 460), "directional_phy_samples"),
    ({2: {"packets": 0, "drain_packets": 180}}, "no_queue_traffic", (500, 460), "directional_phy_samples"),
    ({}, "", (279, 460), "insufficient_directional_phy"),
    ({}, "", (500, 250), "insufficient_directional_phy"),
    ({}, "", (500, 0), "flat_or_incomplete_phy"),
    ({}, "", (500, None), "unverified"),
])
def test_paced_measurements_require_per_queue_delivery_and_directional_wire_evidence(
    changes, loss_reasons, deltas, wire_evidence,
):
    measurements = [
        {"kind": kind, "queue": queue, "direction": "client->server", "seconds": 2,
         "packets": packets, "drain_packets": drain, "errors": 0,
         "drain_bytes": drain * 64, "bytes": packets * 64, "gbps": 5, "messages_per_second": packets / 2}
        for kind, queue, packets, drain in (
            ("submitted", 0, 100, 0), ("submitted", 1, 180, 0),
            ("received", 1, 160, 20), ("received", 0, 90, 10),
        )
    ]
    for index, patch in changes.items():
        measurements[index].update(patch)
    counters = [
        {"endpoint_roles": [role], "phy_packet_delta": {f"{direction}_packets_phy": delta},
         "stable_gbps_samples": {f"{direction}_bytes_phy": [9.8, 9.8, 9.8]}}
        for direction, role, delta in zip(("tx", "rx"), ("client", "server"), deltas)
    ]
    case = {"measurements": measurements, "counters": counters,
            "participants": [{"daqiri_version": "test-2026"}], "path": "example path"}
    row = harness.summarize_measurements(case, {"queues": 2, "requested_aggregate_pacing_gbps": 10},
                                         assess_pacing=True)
    assert row["loss_reasons"] == loss_reasons
    assert row["loss_status"] == ("not_loss_free" if loss_reasons else "loss_free")
    assert row["wire_evidence"] == wire_evidence
    assert row["rate_status"] == "reached"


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
    assert not (output / "no-drop-summary.json").exists()
    with (output / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert tuple(rows[0]) == harness.SUMMARY_COLUMNS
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


def fake_adaptive_udp_results(argv, directory, role, size, participants):
    rate = int(option_values(argv, "--pacing-gbps")[0])
    seconds = int(option_values(argv, "--seconds")[0])
    warmup = int(option_values(argv, "--warmup-seconds")[0])
    queues = int(option_values(argv, "--queues")[0])
    repeat = int(directory.name.rsplit("-r", 1)[1])
    measurements = []
    tx_rates = (13, 11) if rate == 0 else (13.5, 11.7) if rate == 12 else (rate,) * queues
    loss = rate in (0, 11) or rate == 10 and repeat == 2
    for queue, tx_rate in enumerate(tx_rates):
        tx = round(tx_rate * seconds * 1e9 / (size * 8))
        drain = 25
        for kind, packets, drained in (("submitted", tx, 0), ("received", tx - drain - loss, drain)):
            measurements.append(dict(kind=kind, queue=queue, direction="client->server", seconds=seconds,
                                     packets=packets, bytes=packets * size, errors=0, drain_packets=drained,
                                     drain_bytes=drained * size, gbps=packets * size * 8 / (seconds * 1e9),
                                     messages_per_second=packets / seconds))
    counters = [{"endpoint_roles": [peer], "phy_packet_delta": {f"{direction}_packets_phy": 150_000_000},
                 "stable_gbps_samples": {f"{direction}_bytes_phy": [40, 40]}}
                for peer, direction in (("server", "rx"), ("client", "tx"))]
    settings = dict(transport="udp", test="bw", topology="same-host", bidirectional=False, queues=queues,
                    udp_aligned_phase=True,
                    seconds=seconds, warmup_seconds=warmup, requested_pacing_gbps=rate)
    for peer in participants:
        peer_role = peer["role"]
        peer["configuration"] = harness.load_document(directory / peer_role / "configuration.yaml")
        peer["window"] = {"start_ns": 1_000_000_000, "end_ns": (seconds + 1) * 10**9,
                          "elapsed_ns": seconds * 10**9}
    report = {"role": role, "engine": "socket", "settings": settings,
              "cases": [dict(size=size, size_kind="message", measurements=measurements,
                             path="wire path unverified", counters=counters, participants=participants)]}
    (directory / role / "perftest.json").write_text(json.dumps(report), encoding="utf-8")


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
                config = {"role": role}
                if "--pacing-gbps" in argv:
                    rate = int(option_values(argv, "--pacing-gbps")[0])
                    config.update(test="bw", transport=transport, size=size, bidirectional=False,
                                  udp_aligned_phase=True,
                                  seconds=int(option_values(argv, "--seconds")[0]),
                                  warmup_seconds=int(option_values(argv, "--warmup-seconds")[0]),
                                  lanes=[{"role": role, "queue": queue} for queue in range(queues)])
                    if rate:
                        config["udp_pacing_gbps"] = rate
                (role_dir / "validation.stdout.log").write_text(
                    f"daqiri: {json.dumps({'cfg': {'interfaces': interfaces}})}\nperftest:\n"
                    + "".join(f"  {key}: {json.dumps(value) if not isinstance(value, str) else value}\n"
                              for key, value in config.items()), encoding="utf-8")
                continue
            if size == 65:
                codes[role] = 7 if role == "client" else -15
                continue
            participants = [{"role": peer, "daqiri_version": "test-2026", "interfaces": {peer: "eth0"}}
                            for peer in ("server", "client")]
            if "lat" in argv:
                fake_latency_results(argv, role, transport, size, participants)
                continue
            if "--pacing-gbps" in argv:
                fake_adaptive_udp_results(argv, directory, role, size, participants)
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
                         "phy_byte_delta": {f"{direction}_bytes_phy": 100 * size},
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


def link_test_pcie_device(netdev, bdf, *ancestors):
    device = harness.SYSFS / "devices" / Path(*ancestors, bdf)
    device.mkdir(parents=True, exist_ok=True)
    netdev_path = harness.SYSFS / "class/net" / netdev
    netdev_path.mkdir(parents=True, exist_ok=True)
    (netdev_path / "device").symlink_to(device, target_is_directory=True)
    (netdev_path / "mtu").write_text("9000")


@pytest.mark.parametrize(("speed", "family", "count"), [(100, None, 19), (200, None, 19), (100, "ip", 12)])
def test_spark_recipe_uses_negotiated_link_speed(launcher, ip_peers, tmp_path, monkeypatch, capsys,
                                                speed, family, count):
    fake, trace = launcher
    recipe = harness.REPO_ROOT / "benchmarks/recipes/dgx-spark-cabled.yaml"
    output = tmp_path / "spark-suite"
    setup = tmp_path / "setup.yaml"
    setup.write_text(dedent("""\
        raw:
          tx_port: enp1s0f0
          rx_port: 0002:01:00.1
        ip:
          tx_port: eth0
          rx_port: eth0
          tx_netns: sender
          rx_netns: receiver
          tx_address: 192.0.2.1
          rx_address: 192.0.2.2
        cases:
          raw-ibverbs-direct-echo:
            rx_port: enp1s0f2
          udp-4-pairs:
            tx_app_cores: "8,9,10,11"
        """), encoding="utf-8")
    link_test_pcie_device("enp1s0f0", "0000:01:00.0", "pci0000:00", "0000:00:00.0")
    link_test_pcie_device("enp1s0f1", "0002:01:00.1", "pci0002:00", "0002:00:00.0")
    link_test_pcie_device("enp1s0f2", "0000:01:00.1", "pci0000:00", "0000:00:00.0")
    resolve_interface = harness.perftest.resolve_interface
    raw_interfaces = {
        "0002:01:00.1": harness.perftest.Interface("enp1s0f1", "0002:01:00.1", "02:00:00:00:00:02"),
        "enp1s0f2": harness.perftest.Interface("enp1s0f2", "0000:01:00.1", "02:00:00:00:00:03"),
    }

    def resolve(binding, **kwargs):
        return raw_interfaces[binding] if binding in raw_interfaces else resolve_interface(binding, **kwargs)

    monkeypatch.setattr(harness.perftest, "resolve_interface", resolve)
    inspect_ip_port = harness.inspect_ip_port
    ip_devices = {"sender": ("pci0002:00", "0002:01:00.0"), "receiver": ("pci0000:00", "0000:01:00.1")}

    def inspect(endpoint, peer):
        return inspect_ip_port(endpoint, peer) | {"bdf": ip_devices[endpoint["namespace"]][1]}

    def read_in_namespace(namespace, *argv):
        assert argv == ("readlink", "-e", str(harness.SYSFS / "class/net/eth0/device"))
        root, bdf = ip_devices[namespace]
        return str(harness.SYSFS / "devices/platform/test-controller" / root / bdf)

    monkeypatch.setattr(harness, "inspect_ip_port", inspect)
    monkeypatch.setattr(harness, "read_in_namespace", read_in_namespace)
    monkeypatch.setattr(harness.os, "sched_getaffinity", lambda pid: {0, 1, 2}, raising=False)
    monkeypatch.setattr(harness.perftest, "isolated_cpus", lambda: set())
    monkeypatch.setattr(harness, "detect_memory", lambda: harness.MemoryChoice("host_pinned", 0, "test"))
    monkeypatch.setattr(harness, "link_speed_mbps", lambda *args: speed * 1000)
    monkeypatch.setattr(harness, "ethernet_pause", lambda *args: {"rx": "off", "tx": "off"})
    monkeypatch.setattr(harness, "run_plan", lambda plan, output, *, prepared: 0)
    args = ["--recipe", str(recipe), "--output-dir", str(output), "--setup", str(setup),
            "--perftest", str(fake), "--require-no-pause"]
    if family:
        args.extend(["--case-family", family])
    assert harness.main(args) == 0
    manifest = json.loads((output / "manifest.json").read_text())
    assert len(manifest["cases"]) == count
    assert manifest["link_preflight"] == {"require_no_pause": True, "require_distinct_pcie_attachments": True}
    assert (output / "recipe.yaml").read_bytes() == recipe.read_bytes()
    assert (output / "setup.yaml").read_bytes() == setup.read_bytes()
    raw = [case for case in manifest["cases"] if "engine" in case["options"]]
    assert {case["options"]["transport"] for case in manifest["cases"] if case not in raw} == {"roce", "tcp", "udp"}
    for case in manifest["cases"]:
        plan = json.loads((output / case["plan"]).read_text())
        preflight = plan["link_preflight"]
        assert "required_speed_gbps" not in preflight
        assert {port["speed_mbps"] for port in preflight["ports"].values()} == {speed * 1000}
        assert all(port["pause"] == {"rx": "off", "tx": "off"} for port in preflight["ports"].values())
        if case["id"] == "raw-ibverbs-direct-echo":
            assert "require_distinct_pcie_attachments" not in preflight
            assert "pcie_attachment" not in preflight["ports"]["rx"]
            assert plan["ports"]["rx"]["netdev"] == "enp1s0f2"
        else:
            assert preflight["require_distinct_pcie_attachments"] is True
            assert {port["pcie_attachment"] for port in preflight["ports"].values()} == {"pci0000:00", "pci0002:00"}
    if family == "ip":
        assert not raw
    else:
        bidirectional = [case["options"] for case in manifest["cases"] if case["options"].get("bidirectional")]
        assert [(options["queues"], options["packet_size"]) for options in bidirectional] == [
            (1, [4160, 8064]),
            (2, [4096, 8192]),
        ]
        assert [case["id"] for case in raw] == [f"raw-ibverbs-{name}" for name in (
            "bandwidth", "bidirectional", "bidirectional-2-pairs", "direct-echo", "gpu-baseline", "fft", "gemm")]
        bandwidth = raw[0]
        sizes = [106, 298, 1066, 4138, 8234]
        assert bandwidth["options"]["packet_size"] == bandwidth["effective_options"]["packet_size"] == sizes
        plan = json.loads((output / bandwidth["plan"]).read_text())
        assert plan["adaptive_no_drop"]["tx_link_speed_mbps"] == speed * 1000
        assert [attempt["packet_size"] for attempt in plan["attempts"]] == [size for size in sizes for _ in range(3)]
        assert all(attempt["requested_pacing_gbps"] == 0 for attempt in plan["attempts"])
    assert not trace.exists()
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    report = capsys.readouterr().out
    assert f"negotiated link {speed} Gbps" in report
    assert "Required link speed" not in report
    assert "Required distinct PCIe attachments for bandwidth cases" in report
    assert "pci0000:00" not in report and "pci0002:00" not in report
    assert all(port["netdev"] not in report for port in plan["ports"].values())
    assert "Case `udp-4-pairs`" in report


@pytest.mark.parametrize(("rx_ancestors", "error"), [
    (("pci0000:00", "0000:00:00.0"), "must use distinct PCIe attachments for bandwidth"),
    (("platform", "test-controller"), "does not identify a device under a PCIe root"),
    (None, "could not verify PCIe attachment"),
])
def test_pcie_attachment_policy_fails_before_dry_run(launcher, tmp_path, monkeypatch, capsys, rx_ancestors, error):
    fake, trace = launcher
    link_test_pcie_device("enp1s0f0", "0000:01:00.0", "pci0000:00", "0000:00:00.0")
    if rx_ancestors:
        link_test_pcie_device("enp1s0f1", "0000:01:00.1", *rx_ancestors)
    monkeypatch.setattr(harness, "link_speed_mbps", lambda *args: 100_000)
    recipe, output, args = recipe_args(tmp_path, fake, """
        - {id: echo, title: Echo, options: {engine: ibverbs, test: lat}}
        - {id: bandwidth, title: Bandwidth, options: {engine: ibverbs}}
        """)
    with recipe.open("a", encoding="utf-8") as handle:
        handle.write("require_distinct_pcie_attachments: true\n")
    assert harness.main([*args, "--link-speed-gbps", "100", "--dry-run"]) == 1
    stderr = capsys.readouterr().err
    assert "recipe case bandwidth" in stderr and error in stderr
    assert not output.exists() and not trace.exists()


@pytest.mark.parametrize(("selection", "message"), [
    ([], "recipe requires --link-speed-gbps. Available speeds in Gbps: 100, 200"),
    (["--link-speed-gbps", "50"], "no link profile for 50 Gbps. Available speeds in Gbps: 100, 200"),
    (["--link-speed-gbps", "200", "--case-family", "ip"], "link profile at 200 Gbps contains no ip cases"),
])
def test_recipe_rejects_empty_or_unknown_link_selection(tmp_path, capsys, selection, message):
    recipe, output, args = recipe_args(tmp_path, tmp_path / "absent", """
        - {id: raw-case, title: Raw sweep, options: {engine: ibverbs}}
        """)
    with recipe.open("a", encoding="utf-8") as handle:
        handle.write('link_profiles: {"100": {}, "200": {cases: {raw-case: {}}}}\n')
    assert harness.main([*args, *selection]) == 1
    assert message in capsys.readouterr().err
    assert not output.exists()


@pytest.mark.parametrize(("family", "speed", "pause", "error"), [
    ("raw", 100_000, "off", None),
    ("ip", 100_000, "off", None),
    ("ip", 200_000, "off", "RX receiver/eth0 link speed is 200 Gbps, expected 100 Gbps"),
    ("ip", 100_000, "on", "RX receiver/eth0 must report Ethernet RX and TX pause off"),
    ("ip", None, "off", "RX receiver/eth0 link speed is unavailable, expected 100 Gbps"),
])
def test_recipe_family_and_link_guards(launcher, ip_peers, tmp_path, monkeypatch, capsys,
                                       family, speed, pause, error):
    raw_launcher, raw_trace = launcher
    ip_launcher, ip_calls = ip_peers
    for name in ("enp1s0f0", "enp1s0f1"):
        (harness.SYSFS / "class/net" / name / "speed").write_text("100000")
    pause_queries = []

    def read_in_namespace(namespace, *argv, required=True):
        if argv[0] == "cat":
            assert Path(argv[1]).parts[-2:] == ("eth0", "speed")
            actual = 100_000 if namespace == "sender" else speed
            return str(actual) if actual is not None else ""
        assert argv == ("ethtool", "-a", "eth0")
        pause_queries.append(namespace)
        rx_pause = pause if namespace == "receiver" else "off"
        return f"Pause parameters for eth0:\nAutonegotiate: off\nRX: {rx_pause}\nTX: off\n"

    monkeypatch.setattr(harness, "read_in_namespace", read_in_namespace)
    if family == "raw":
        monkeypatch.setattr(harness, "ethernet_pause", lambda netdev, namespace: {"rx": "off", "tx": "off"})
    recipe, output, args = recipe_args(tmp_path, raw_launcher if family == "raw" else ip_launcher, """
        - id: raw-test
          title: Raw test
          options: { engine: ibverbs, packet_size: 64 }
        - id: ip-test
          title: IP test
          options:
            transport: tcp
            message_size: 512
            tx_port: eth0
            rx_port: eth0
            tx_netns: sender
            rx_netns: receiver
            tx_address: 192.0.2.1
            rx_address: 192.0.2.2
        """)
    assert harness.main([*args, "--case-family", family, "--link-speed-gbps", "100", "--require-no-pause"]) == bool(error)
    if error:
        assert error in capsys.readouterr().err
        assert not output.exists() and not ip_calls and not raw_trace.exists()
        return
    selected = f"{family}-test"
    manifest = json.loads((output / "manifest.json").read_text())
    assert manifest["case_family"] == family
    assert [case["id"] for case in manifest["cases"]] == [selected]
    assert manifest["link_preflight"] == {"required_speed_gbps": 100, "require_no_pause": True}
    preflight = json.loads((output / selected / "plan.json").read_text())["link_preflight"]
    assert {direction: (port["netdev"], port["namespace"]) for direction, port in preflight["ports"].items()} == (
        {"tx": ("enp1s0f0", None), "rx": ("enp1s0f1", None)} if family == "raw"
        else {"tx": ("eth0", "sender"), "rx": ("eth0", "receiver")})
    for port in preflight["ports"].values():
        assert port["speed_mbps"] == 100_000 and port["pause"] == {"rx": "off", "tx": "off"}
    assert (output / "recipe.yaml").read_bytes() == recipe.read_bytes()
    assert pause_queries == (["sender", "receiver"] * 2 if family == "ip" else [])
    assert bool(ip_calls) == (family == "ip")
    assert raw_trace.exists() == (family == "raw")


@pytest.mark.parametrize("changed", ["speed", "pause", "attachment"])
def test_recipe_rechecks_link_before_each_case(launcher, tmp_path, monkeypatch, changed):
    fake, trace = launcher
    rx_checks = 0

    def link_speed(netdev, namespace=None):
        nonlocal rx_checks
        if netdev == "enp1s0f1":
            rx_checks += 1
            # Initial suite preflight and the first case pass. Only the second case sees the change.
            if rx_checks == 3 and changed == "speed":
                return 200_000
        return 100_000

    def ethernet_pause(netdev, namespace):
        rx_pause = "on" if netdev == "enp1s0f1" and rx_checks == 3 and changed == "pause" else "off"
        return {"rx": rx_pause, "tx": "off"}

    def pcie_attachment(netdev, namespace, bdf):
        return "pci0000:00" if netdev == "enp1s0f0" or rx_checks == 3 else "pci0002:00"

    monkeypatch.setattr(harness, "link_speed_mbps", link_speed)
    monkeypatch.setattr(harness, "ethernet_pause", ethernet_pause)
    recipe, output, args = recipe_args(tmp_path, fake, """
        - id: first
          title: Initial case
          options: { engine: ibverbs, packet_size: 64 }
        - id: second
          title: Changed link
          options: { engine: ibverbs, packet_size: 74 }
        - id: third
          title: Recovered link
          options: { engine: ibverbs, packet_size: 84 }
        """)
    if changed == "attachment":
        monkeypatch.setattr(harness, "pcie_attachment", pcie_attachment)
        with recipe.open("a", encoding="utf-8") as handle:
            handle.write("require_distinct_pcie_attachments: true\n")
    assert harness.main([*args, "--link-speed-gbps", "100", "--require-no-pause"]) == 1
    assert rx_checks == 4
    calls = [json.loads(line) for line in trace.read_text().splitlines()]
    assert [option_values(call, "--packet-size") for call in calls] == [["64"], ["64"], ["84"], ["84"]]
    manifest = json.loads((output / "manifest.json").read_text())
    assert [case["status"] for case in manifest["cases"]] == ["completed", "failed", "completed"]
    skipped = output / "second"
    plan = json.loads((skipped / "plan.json").read_text())
    preflight = plan["link_preflight"]
    if changed == "speed":
        assert preflight["ports"]["rx"]["speed_mbps"] == 200_000
        assert "expected 100 Gbps" in preflight["error"]
    elif changed == "pause":
        assert preflight["ports"]["rx"]["pause"] == {"rx": "on", "tx": "off"}
        assert "must report Ethernet RX and TX pause off" in preflight["error"]
    else:
        assert all(port["pcie_attachment"] == "pci0000:00" for port in preflight["ports"].values())
        assert "must use distinct PCIe attachments for bandwidth" in preflight["error"]
    assert manifest["cases"][1]["error"] == preflight["error"]
    assert not (skipped / "summary.csv").exists()
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "Link preflight failed. See the case plan for details." in report
    assert "enp1s0f1" not in report and preflight["error"] not in report
    assert "pci0000:00" not in report and "pci0002:00" not in report


def test_recipe_link_guard_uses_verified_rates_for_adaptive_search(monkeypatch):
    settings = {"repeats": 3, "tx_link_speed_mbps": 200_000, "rx_link_speed_mbps": None}
    ports = {"tx": {"netdev": "enp1s0f0"}, "rx": {"netdev": "enp1s0f1"}}
    plan = {"adaptive_no_drop": settings, "ports": ports}
    monkeypatch.setattr(harness, "link_speed_mbps", lambda netdev, namespace: 100_000)
    harness.require_recipe_link_settings(plan, {"required_speed_gbps": 100}, {})
    assert plan["adaptive_no_drop"] == {
        "repeats": 3, "tx_link_speed_mbps": 100_000, "rx_link_speed_mbps": 100_000,
    }


def test_udp_adaptive_recipe_requires_each_tx_queue_at_target_and_falls_back(ip_peers, tmp_path, monkeypatch, capsys):
    launcher, calls = ip_peers
    monkeypatch.setattr(harness, "link_speed_mbps", lambda netdev, namespace: 50_000)
    _, output, args = recipe_args(tmp_path, launcher, """
        - id: udp-adaptive
          title: UDP adaptive bandwidth
          options:
            transport: udp
            adaptive_no_drop: true
            message_size: 1000
            queues: 2
            seconds: 30
            repeats: 3
            tx_port: eth0
            rx_port: eth0
            tx_netns: sender
            rx_netns: receiver
            tx_address: 192.0.2.1
            rx_address: 192.0.2.2
        """)
    assert harness.main(args) == 0
    case = output / "udp-adaptive"
    plan = json.loads((case / "plan.json").read_text())
    attempts = plan["attempts"]
    rates = [(attempt["requested_pacing_gbps"], attempt["repetition"]) for attempt in attempts]
    assert rates == [(0, 1), (0, 2), (0, 3), (12, 1), (6, 1), (9, 1), (10, 1), (11, 1),
                     (10, 2), (9, 2), (9, 3)]
    runs = [command for command in calls if len(command) == 2]
    assert len(runs) == len(attempts)
    files = set()
    for attempt, run in zip(attempts, runs):
        for role, argv in run.items():
            assert option_values(argv, "--pacing-gbps") == [str(attempt["requested_pacing_gbps"])]
            result_file, = option_values(argv, "--json")
            assert Path(result_file) == case / attempt["attempt"] / role / "perftest.json"
            files.add(result_file)
    assert len(files) == 2 * len(attempts)
    with (case / "summary.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    under_target = rows[3]
    assert under_target["tx_gbps"] == "25.2" and under_target["tx_phy_median_gbps"] == "40.0"
    assert under_target["tx_min_queue_payload_gbps"] == "11.7"
    assert under_target["rate_status"] == "under_target" and under_target["loss_status"] == "loss_free"
    assert rows[8]["loss_reasons"] == "packet_loss"
    verdict, = json.loads((case / "no-drop-summary.json").read_text())["message_sizes"]
    assert verdict["message_size"] == 1000 and verdict["unpaced_outcome"] == "packet_loss"
    assert verdict["unpaced_tx_payload_median_gbps"] == 24
    assert verdict["highest_verified_pacing_gbps"] == 9
    assert verdict["highest_verified_rx_payload_median_gbps"] < 18
    assert verdict["highest_verified_rx_phy_median_gbps"] == 40
    report = (output / "report.md").read_text(encoding="utf-8")
    assert "Message (bytes)" in report and "L2 frame (bytes)" not in report
    assert "Verified app RX Gbps" in report and "Verified RX PHY Gbps" in report
    assert "| 1 / 1 | 0 / 3 | 1 under target |" in report
    capsys.readouterr()
    assert harness.main(["--render-report", str(output)]) == 0
    assert capsys.readouterr().out == report

    native_report = case / "udp-1000B-9Gbps-r001" / "client" / "perftest.json"
    original_report = json.loads(native_report.read_text(encoding="utf-8"))
    native_report.unlink()
    assert harness.main(["--render-report", str(output)]) == 0
    rendered = capsys.readouterr().out
    assert "1 evidence unavailable" in rendered
    assert "summary does not match the saved attempt evidence" in rendered
    assert "| 1000 | packet loss |" not in rendered

    original_report["cases"][0]["measurements"][0]["gbps"] = 11
    native_report.write_text(json.dumps(original_report), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    rendered = capsys.readouterr().out
    assert "1 evidence mismatch" in rendered
    assert "summary does not match the saved attempt evidence" in rendered
    assert "| 1000 | packet loss |" not in rendered

    # Both report files can agree on the recorded evidence yet show different phase starts.
    other = native_report.parents[1] / "server" / "perftest.json"
    native = json.loads(other.read_text(encoding="utf-8"))
    first = native["cases"][0]["participants"][0]["window"]
    for key in ("start_ns", "end_ns"):
        first[key] += 1
    for role, path in (("client", native_report), ("server", other)):
        path.write_text(json.dumps(native | {"role": role}), encoding="utf-8")
    assert harness.main(["--render-report", str(output)]) == 0
    rendered = capsys.readouterr().out
    assert "1 evidence mismatch" in rendered
    assert "| 1000 | packet loss |" not in rendered


def test_udp_adaptive_recipe_fails_with_completed_attempt_but_no_verified_result(ip_peers, tmp_path, monkeypatch):
    launcher, _ = ip_peers
    original = fake_adaptive_udp_results

    def omit_wire_evidence(argv, directory, role, size, participants):
        original(argv, directory, role, size, participants)
        native_result = directory / role / "perftest.json"
        payload = json.loads(native_result.read_text())
        payload["cases"][0]["counters"] = []
        native_result.write_text(json.dumps(payload))

    monkeypatch.setattr(sys.modules[__name__], "fake_adaptive_udp_results", omit_wire_evidence)
    monkeypatch.setattr(harness, "link_speed_mbps", lambda netdev, namespace: 50_000)
    output = tmp_path / "adaptive-udp-unverified"
    assert harness.main(ip_args(launcher, output, "udp") + [
        "--adaptive-no-drop", "--message-size", "1000", "--queues", "2", "--seconds", "30",
    ]) == 1
    with (output / "summary.csv").open(newline="") as stream:
        attempt, = csv.DictReader(stream)
    assert attempt["status"] == "completed" and attempt["wire_evidence"] == "unverified"
    verdict, = json.loads((output / "no-drop-summary.json").read_text())["message_sizes"]
    assert verdict["unpaced_outcome"] == "inconclusive"
    assert verdict["highest_verified_pacing_gbps"] is None


@pytest.mark.parametrize(("field", "value", "diagnostic"), [
    ("udp_pacing_gbps", 2, "requested pacing rate"),
    ("udp_aligned_phase", False, "UDP bandwidth settings"),
    ("seconds", 25, "requested seconds"),
    ("role", "client", "UDP bandwidth settings"),
])
def test_udp_adaptive_dry_run_checks_config_of_each_role(ip_peers, tmp_path, monkeypatch, capsys,
                                                         field, value, diagnostic):
    launcher, calls = ip_peers
    monkeypatch.setattr(harness, "link_speed_mbps", lambda *args: None)
    original = harness.run_ip_commands

    def run(commands, directory, prefix, timeout):
        result = original(commands, directory, prefix, timeout)
        if "server" in commands and option_values(commands["server"], "--pacing-gbps") == ["1"]:
            path = directory / "server" / "validation.stdout.log"
            document = harness.load_document(path)
            document["perftest"][field] = value
            path.write_text(json.dumps(document), encoding="utf-8")
        return result

    monkeypatch.setattr(harness, "run_ip_commands", run)
    output = tmp_path / "udp-adaptive-dry-run"
    args = ip_args(launcher, output, "udp") + ["--adaptive-no-drop", "--message-size", "1000", "--dry-run"]
    assert harness.main(args) == 1
    result = capsys.readouterr()
    assert diagnostic in result.err
    assert [option_values(argv, "--pacing-gbps") for call in calls for argv in call.values()] == [
        ["0"], ["0"], ["1"], ["1"],
    ]
    assert not output.exists()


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


@pytest.mark.parametrize(("packet_delta", "tx_bytes", "rx_bytes", "path", "evidence"), [
    (None, 100_000, 100_000, "wire", "unverified"),
    (60, None, 100_000, "wire", "unverified"),
    (1, 64, 64, "wire", "insufficient_directional_phy"),
    (60, 92_000, 91_999, "wire", "insufficient_directional_phy"),
    (60, 91_999, 92_000, "wire", "insufficient_directional_phy"),
    (60, 92_000, 92_000, "wire", "directional_phy_samples"),
    (60, 100_000, 100_000, "local kernel path", "local_route"),
])
def test_paired_tcp_wire_proof_uses_phy_bytes(
        ip_peers, tmp_path, monkeypatch, packet_delta, tx_bytes, rx_bytes, path, evidence):
    launcher, _ = ip_peers
    output = tmp_path / "results"
    run_ip_commands = harness.run_ip_commands

    def run(commands, directory, prefix, timeout):
        statuses = run_ip_commands(commands, directory, prefix, timeout)
        if prefix == "perftest":
            for role in commands:
                report_file = directory / role / "perftest.json"
                report = json.loads(report_file.read_text())
                case, = report["cases"]
                case["path"] = path
                received, = (row for row in case["measurements"] if row["kind"] == "received")
                received.update(drain_packets=2, drain_bytes=2000)
                for counter in case["counters"]:
                    peer, = counter["endpoint_roles"]
                    direction, volume = ("tx", tx_bytes) if peer == "client" else ("rx", rx_bytes)
                    counter["phy_packet_delta"] = {f"{direction}_packets_phy": packet_delta}
                    if volume is None:
                        counter.pop("phy_byte_delta")
                    else:
                        counter["phy_byte_delta"] = {f"{direction}_bytes_phy": volume}
                report_file.write_text(json.dumps(report))
        return statuses

    monkeypatch.setattr(harness, "run_ip_commands", run)
    assert harness.main(ip_args(launcher, output, "tcp") + ["--message-size", "1000"]) == 0
    attempt = json.loads((output / "tcp-1000B-r001/attempt.json").read_text())
    assert attempt["status"] == "completed"
    assert attempt["wire_evidence"] == evidence
    assert attempt["path"] == {
        "directional_phy_samples": "physical path verified by directional PHY samples",
        "local_route": "local kernel path",
    }.get(evidence, "wire path unverified")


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


def linux_process_is_live(pid):
    try:
        return not Path(f"/proc/{pid}/stat").read_text().split(") ", 1)[1].startswith("Z ")
    except FileNotFoundError:
        return False


@pytest.mark.skipif(sys.platform != "linux", reason="exercises Linux process groups")
def test_raw_recipe_sigterm_stops_descendants_and_records_interruption(launcher, tmp_path):
    fake, _ = launcher
    marker = tmp_path / "worker.json"
    worker = dedent(f'''\
        import json, os, signal, time
        from pathlib import Path

        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        marker = Path({str(marker)!r})
        temporary = marker.with_suffix(".tmp")
        temporary.write_text(json.dumps([os.getppid(), os.getpid()]))
        temporary.replace(marker)
        time.sleep(30)
    ''')
    waiting = tmp_path / "waiting.py"
    waiting.write_text(dedent(f'''\
        import os, subprocess, sys

        if "--dry-run" in sys.argv:
            os.execv(sys.executable, [sys.executable, {str(fake)!r}, *sys.argv[1:]])
        sys.exit(subprocess.call([sys.executable, "-c", {worker!r}]))
    '''))
    _, output, args = recipe_args(tmp_path, waiting, '''
        - id: stopped
          title: Stopped
          options: {engine: ibverbs, packet_size: 64}
    ''')
    bindings = {name: vars(harness.perftest.resolve_interface(name))
                for name in ("enp1s0f0", "0000:01:00.1")}
    entry = dedent(f'''\
        import sys
        from pathlib import Path
        from scripts import run_benchmark_harness as harness

        harness.SYSFS = Path({str(harness.SYSFS)!r})
        bindings = {bindings!r}
        harness.perftest.resolve_interface = lambda name, **kwargs: harness.perftest.Interface(**bindings[name])
        harness.detect_memory = lambda: harness.MemoryChoice("host_pinned", 0, "test")
        raise SystemExit(harness.main(sys.argv[1:]))
    ''')
    with subprocess.Popen([sys.executable, "-c", entry, *args], cwd=harness.REPO_ROOT) as runner:
        try:
            deadline = time.monotonic() + 10
            while not marker.exists() and runner.poll() is None and time.monotonic() < deadline:
                time.sleep(0.02)
            assert marker.exists(), "the fake worker never started"
            runner.send_signal(signal.SIGTERM)
            assert runner.wait(timeout=10) == 130
            pids = json.loads(marker.read_text())
            deadline = time.monotonic() + 2
            while any(map(linux_process_is_live, pids)) and time.monotonic() < deadline:
                time.sleep(0.02)
            assert not any(map(linux_process_is_live, pids))
        finally:
            if runner.poll() is None:
                runner.kill()
            if marker.exists():
                for pid in json.loads(marker.read_text()):
                    if linux_process_is_live(pid):
                        with contextlib.suppress(ProcessLookupError):
                            os.kill(pid, signal.SIGKILL)

    attempt = json.loads((output / "stopped/ibverbs-64B-r001/attempt.json").read_text())
    manifest = json.loads((output / "manifest.json").read_text())
    assert attempt["status"] == "interrupted"
    assert manifest["status"] == "interrupted" and manifest["exit_code"] == 130
    assert manifest["cases"][0]["status"] == "interrupted"
    assert "Suite status interrupted" in (output / "report.md").read_text()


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
    try:
        deadline = time.monotonic() + 1
        while time.monotonic() < deadline:
            if not linux_process_is_live(pid):
                break
            time.sleep(0.02)
        else:
            pytest.fail("worker remained live after its launcher exited")
    finally:
        if linux_process_is_live(pid):
            with contextlib.suppress(ProcessLookupError):
                os.kill(pid, signal.SIGKILL)


@pytest.mark.skipif(sys.platform != "linux", reason="exercises Linux process groups")
def test_ip_supervisor_stops_server_if_the_client_cannot_launch(tmp_path):
    (tmp_path / "server").mkdir()
    (tmp_path / "client").mkdir()
    status = harness.run_ip_commands({"server": [sys.executable, "-c", "import time; time.sleep(30)"],
                                      "client": [str(tmp_path / "missing")]}, tmp_path, "perftest", 4)
    assert "cannot start or supervise client" in status.error
    assert status.codes == {"server": -15, "client": None}
