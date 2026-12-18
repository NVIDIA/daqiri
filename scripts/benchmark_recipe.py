# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Load benchmark recipes and render the evidence recorded by the cabled harness."""

from __future__ import annotations

import argparse
import hashlib
import html
import ipaddress
import json
import math
import re
import socket
import statistics
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass, replace
from datetime import datetime, timezone
from pathlib import Path

import yaml

if __package__:
    from .daqiri_config.core import Yaml12SafeLoader
    from .daqiri_config.profiles import RAW_MAX_FRAME_SIZE, UDP_IPV4_HEADER_SIZE
else:
    from daqiri_config.core import Yaml12SafeLoader
    from daqiri_config.profiles import RAW_MAX_FRAME_SIZE, UDP_IPV4_HEADER_SIZE


RUNTIME_OPTIONS = {"output_dir", "perftest", "build_dir", "dry_run", "setup"}
SETUP_OPTIONS = {"tx_port", "rx_port", "tx_netns", "rx_netns", "tx_address", "rx_address",
                 "master_core", "app_cores", "tx_cores", "rx_cores", "tx_app_cores", "rx_app_cores"}
CASE_ID = re.compile(r"[a-z0-9]+(?:-[a-z0-9]+)*")
RESERVED_ID = re.compile(r"(?:con|prn|aux|nul|com[0-9]|lpt[0-9])")
ATTEMPT_ID = re.compile(r"[A-Za-z0-9]+(?:-[A-Za-z0-9]+)*")
BIDIRECTIONAL_FLOWS = ("client->server", "server->client")
UDP_PAYLOAD_HEADING = "UDP payload (bytes)"
RAW_WIRE_PACING_BASIS = "ethernet_wire"
ETHERNET_FCS_BYTES = 4
ETHERNET_PREAMBLE_AND_GAP_BYTES = 8 + 12


class RecipeLoader(Yaml12SafeLoader):
    """Keep duplicate keys from silently replacing recipe or setup settings."""

    def construct_mapping(self, node, deep=False):
        result = {}
        for key_node, value_node in node.value:
            key = self.construct_object(key_node, deep=deep)
            if not isinstance(key, str) or key in result:
                problem = f"duplicate key {key!r}" if isinstance(key, str) else "expected a string key"
                raise yaml.constructor.ConstructorError(None, None, problem, key_node.start_mark)
            result[key] = self.construct_object(value_node, deep=deep)
        return result


@dataclass(frozen=True)
class RecipeCase:
    id: str
    title: str
    options: dict


@dataclass(frozen=True)
class Recipe:
    path: Path
    source: bytes
    title: str
    platform: str
    defaults: dict
    cases: list[RecipeCase]
    link_profiles: dict[int, dict[str, dict] | None]
    require_distinct_pcie_attachments: bool


@dataclass(frozen=True)
class SiteSetup:
    path: Path
    source: bytes
    defaults: dict
    raw: dict
    ip: dict
    cases: dict[str, dict]

    def apply(self, case_id: str, options: dict) -> dict:
        transport = self.ip if "transport" in options else self.raw
        bindings = self.defaults | transport
        if options.get("hardware_rtt") is True:
            # Shared bandwidth affinity describes a single worker and indirect pollers.
            bindings = {key: value for key, value in bindings.items()
                        if key not in ("app_cores", "tx_cores", "rx_cores")}
        return options | bindings | self.cases.get(case_id, {})


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--recipe", type=Path, metavar="FILE", help="load a benchmark recipe")
    mode.add_argument("--render-report", type=Path, metavar="RUN_DIR", help="render saved results to stdout")
    parser.add_argument("--recipe-help", action="help", help="show this recipe help message and exit")
    parser.add_argument("--setup", type=Path, metavar="FILE", help="local port and CPU bindings for the recipe")
    parser.add_argument("--output-dir", type=Path, metavar="DIR", help="fresh suite results directory")
    parser.add_argument("--perftest", type=Path, metavar="PATH", help="path to the daqiri_perftest launcher")
    parser.add_argument("--build-dir", type=Path, help="build directory containing the launcher or its tools")
    parser.add_argument("--dry-run", action="store_true", help="validate selected case configurations without writing results")
    parser.add_argument("--source-revision", metavar="LABEL", help="record the tested source or build revision")
    parser.add_argument("--case-family", choices=("raw", "ip"), help="run only raw or IP transport cases")
    parser.add_argument("--link-speed-gbps", type=int, metavar="GBPS",
                        help="select the recipe's link profile, if defined, and require this speed on both ports")
    parser.add_argument("--require-no-pause", action="store_true", help="require TX and RX Ethernet pause off on both ports")
    args = parser.parse_args(argv)
    if args.render_report:
        if (any(getattr(args, name) for name in RUNTIME_OPTIONS | {"case_family", "require_no_pause"})
                or args.source_revision is not None or args.link_speed_gbps is not None):
            parser.error("--render-report RUN_DIR takes no additional options")
    elif not args.output_dir:
        parser.error("--recipe requires --output-dir")
    if args.source_revision is not None and not args.source_revision.strip():
        parser.error("--source-revision must be nonempty")
    if args.link_speed_gbps is not None and args.link_speed_gbps <= 0:
        parser.error("--link-speed-gbps must be positive")
    return args


def require_fields(mapping, required: set[str], optional: set[str], label: str) -> None:
    if not isinstance(mapping, dict):
        raise ValueError(f"{label} must be a mapping")
    if missing := required - mapping.keys():
        raise ValueError(f"{label} is missing {', '.join(sorted(missing))}")
    if unknown := mapping.keys() - required - optional:
        raise ValueError(f"{label} has unknown fields: {', '.join(sorted(unknown))}")


def require_text(value, label: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise ValueError(f"{label} must be a nonempty string")
    return value.strip()


def require_case_id(value) -> str:
    if not isinstance(value, str) or not CASE_ID.fullmatch(value) or RESERVED_ID.fullmatch(value):
        raise ValueError(f"invalid recipe case id {value!r}; use a safe lowercase slug")
    return value


def require_options(options, label: str) -> dict:
    if not isinstance(options, dict):
        raise ValueError(f"{label} must be an options mapping")
    for key, value in options.items():
        if key in ("adaptive_no_drop", "bidirectional", "hardware_rtt") and type(value) is bool:
            continue
        values = value if isinstance(value, list) else [value]
        if not values or any(
            type(item) not in (str, int, float)
            or isinstance(item, str) and (not item.strip() or "\0" in item)
            or isinstance(item, float) and not math.isfinite(item)
            for item in values
        ):
            raise ValueError(f"{label}.{key} must be a scalar or nonempty list of scalars (strings or numbers)")
    return options


def load_yaml(path: Path, label: str) -> tuple[bytes, object]:
    source = path.read_bytes()
    try:
        return source, yaml.load(source, Loader=RecipeLoader)
    except yaml.YAMLError as exc:
        raise ValueError(f"cannot load benchmark {label} {path}: {exc}") from exc


def load_link_profiles(profiles, case_ids: set[str]) -> dict[int, dict[str, dict] | None]:
    if not isinstance(profiles, dict) or not profiles:
        raise ValueError("recipe link_profiles must be a nonempty mapping")
    resolved = {}
    for speed, profile in profiles.items():
        if not re.fullmatch(r"[1-9][0-9]*", speed):
            raise ValueError(f"invalid recipe link profile speed {speed!r}. Use a quoted positive integer in Gbps")
        label = f"recipe link profile {speed} Gbps"
        require_fields(profile, set(), {"cases"}, label)
        cases = None
        if "cases" in profile:
            selected = profile["cases"]
            require_fields(selected, set(), case_ids, f"{label} cases")
            if not selected:
                raise ValueError(f"{label} cases must select at least one recipe case")
            cases = {case_id: require_options(options, f"{label} case {case_id} options")
                     for case_id, options in selected.items()}
        resolved[int(speed)] = cases
    return resolved


def load(path: Path) -> Recipe:
    path = path.resolve()
    source, document = load_yaml(path, "recipe")
    require_fields(document, {"schema", "title", "platform", "cases"},
                   {"defaults", "link_profiles", "require_distinct_pcie_attachments"}, "recipe")
    if type(document["schema"]) is not int or document["schema"] != 1:
        raise ValueError("benchmark recipe requires schema: 1")
    title = require_text(document["title"], "recipe title")
    platform = require_text(document["platform"], "recipe platform")
    defaults = require_options(document.get("defaults", {}), "recipe defaults")
    require_distinct = document.get("require_distinct_pcie_attachments", False)
    if type(require_distinct) is not bool:
        raise ValueError("recipe require_distinct_pcie_attachments must be a boolean")
    if not isinstance(document["cases"], list) or not document["cases"]:
        raise ValueError("recipe cases must be a nonempty sequence")
    cases = []
    used_ids = set()
    for entry in document["cases"]:
        require_fields(entry, {"id", "title", "options"}, set(), "recipe case")
        case_id = require_case_id(entry["id"])
        if case_id in used_ids:
            raise ValueError(f"duplicate recipe case id {case_id!r}")
        used_ids.add(case_id)
        cases.append(RecipeCase(case_id, require_text(entry["title"], f"case {case_id} title"),
                                require_options(entry["options"], f"case {case_id} options")))
    link_profiles = load_link_profiles(document["link_profiles"], used_ids) if "link_profiles" in document else {}
    return Recipe(path, source, title, platform, defaults, cases, link_profiles, require_distinct)


def select_link_profile(recipe: Recipe, speed_gbps: int | None) -> Recipe:
    if not recipe.link_profiles:
        return recipe
    if speed_gbps not in recipe.link_profiles:
        available = ", ".join(map(str, sorted(recipe.link_profiles)))
        problem = ("recipe requires --link-speed-gbps" if speed_gbps is None
                   else f"recipe has no link profile for {speed_gbps} Gbps")
        raise ValueError(f"{problem}. Available speeds in Gbps: {available}")
    selected = recipe.link_profiles[speed_gbps]
    if selected is None:
        return recipe
    cases = [replace(case, options=case.options | selected[case.id])
             for case in recipe.cases if case.id in selected]
    return replace(recipe, cases=cases)


def require_setup_options(options, label: str) -> dict:
    require_fields(options, set(), SETUP_OPTIONS, label)
    for key, value in options.items():
        if isinstance(value, str) and value.strip() and "\0" not in value:
            continue
        cpu_option = key == "master_core" or key.endswith("_cores")
        if cpu_option and type(value) is int:
            continue
        expected = "a CPU number or nonempty string" if cpu_option else "a nonempty string"
        raise ValueError(f"{label}.{key} must be {expected}")
    return options


def load_setup(path: Path, recipe: Recipe) -> SiteSetup:
    path = path.resolve()
    source, document = load_yaml(path, "setup")
    require_fields(document, set(), {"defaults", "raw", "ip", "cases"}, "setup")
    defaults, raw, ip = (require_setup_options(document.get(group, {}), f"setup {group}")
                         for group in ("defaults", "raw", "ip"))
    cases = document.get("cases", {})
    require_fields(cases, set(), {case.id for case in recipe.cases}, "setup cases")
    case_options = {case_id: require_setup_options(options, f"setup case {case_id}")
                    for case_id, options in cases.items()}
    return SiteSetup(path, source, defaults, raw, ip, case_options)


def option_argv(parser: argparse.ArgumentParser, options: dict) -> list[str]:
    actions = {action.dest: action for action in parser._actions
               if action.dest not in RUNTIME_OPTIONS and (action.nargs != 0
                                                          or isinstance(action, argparse._StoreTrueAction))}
    argv = []
    for key, value in options.items():
        action = actions.get(key)
        if not action:
            parser.error(f"unknown or runtime-only recipe option {key!r}")
        flag, = action.option_strings
        if isinstance(action, argparse._StoreTrueAction):
            if type(value) is not bool:
                parser.error(f"recipe option {key!r} requires a boolean")
            if value:
                argv.append(flag)
            continue
        if isinstance(value, list) and not isinstance(action, argparse._AppendAction):
            parser.error(f"recipe option {key!r} requires a single value")
        for item in value if isinstance(value, list) else [value]:
            argv.append(f"{flag}={item}")
    return argv


def git_output(repo: Path, *args: str) -> str | None:
    try:
        result = subprocess.run(
            ["git", "-C", str(repo), *args], capture_output=True, text=True, encoding="utf-8",
            errors="replace", check=False, timeout=5,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return result.stdout.strip() if result.returncode == 0 else None


def bundle_manifest(recipe: Recipe, bindings: dict, plans: dict, launcher: list[str], repo: Path,
                    source_revision: str | None, system_model: str, setup: SiteSetup | None = None) -> dict:
    head = git_output(repo, "rev-parse", "--verify", "HEAD")
    changes = git_output(repo, "status", "--porcelain") if head else None
    build_dir = bindings[recipe.cases[0].id].build_dir
    manifest = {
        "schema": 1,
        "title": recipe.title,
        "platform": recipe.platform,
        "recipe": {"source_path": str(recipe.path), "snapshot": "recipe.yaml",
                   "sha256": hashlib.sha256(recipe.source).hexdigest()},
        "provenance": {
            "started_at_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "source_revision": source_revision,
            "git_head": head,
            "git_worktree_dirty": bool(changes) if changes is not None else None,
            "hostname": socket.gethostname(),
            "system_model": system_model or None,
            "launcher_argv": launcher,
            "build_dir": str(build_dir.resolve()) if build_dir else None,
        },
        "status": "running",
        "cases": [{
            "id": case.id,
            "title": case.title,
            "plan": f"{case.id}/plan.json",
            "options": recipe.defaults | case.options,
            "effective_options": {
                key: str(value) if isinstance(value, ipaddress.IPv4Address) else value
                for key, value in vars(bindings[case.id]).items() if key not in RUNTIME_OPTIONS
            },
            "planned_attempts": len(plans[case.id]["attempts"]),
            "status": "pending",
        } for case in recipe.cases],
    }
    if setup:
        manifest["setup"] = {"source_path": str(setup.path), "snapshot": "setup.yaml",
                             "sha256": hashlib.sha256(setup.source).hexdigest()}
    return manifest


def write_bundle_json(path: Path, content: str) -> None:
    # Keep the previous state readable if the harness is interrupted during a write.
    temporary = path.with_suffix(".tmp")
    temporary.write_text(content, encoding="utf-8", newline="\n")
    temporary.replace(path)


def bundle_path(root: Path, *parts: str) -> Path:
    path = root.joinpath(*parts).resolve()
    if not path.is_relative_to(root):
        raise ValueError(f"saved benchmark path leaves the results directory: {'/'.join(parts)}")
    return path


def read_bundle_json(root: Path, *parts: str, optional: bool = False) -> dict:
    path = bundle_path(root, *parts)
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(value, dict):
            return value
    except (OSError, ValueError):
        if not optional:
            raise
    if optional:
        return {}
    raise ValueError(f"{path} must contain a JSON object")


def md(value) -> str:
    line = html.escape(" ".join(str(value).split()), quote=False)
    return re.sub(r"([\\`*_{}\[\]|])", r"\\\1", line)


def table(headings: tuple, rows: list[tuple]) -> list[str]:
    return ["| " + " | ".join(headings) + " |", "| " + " | ".join("---" for _ in headings) + " |",
            *("| " + " | ".join(str(cell) for cell in row) + " |" for row in rows), ""]


def read_attempt(root: Path, case_id: str, attempt: dict) -> dict:
    name = attempt["attempt"]
    if not isinstance(name, str) or not ATTEMPT_ID.fullmatch(name):
        raise ValueError(f"invalid attempt id {name!r} in {case_id}/plan.json")
    row = read_bundle_json(root, case_id, name, "attempt.json", optional=True)
    if not row:
        status = "evidence unavailable" if (root / case_id / name).exists() else "not run"
    else:
        # attempt.json keeps every planned field alongside measured data. Match the full
        # copied record, including the argv paths that distinguish otherwise identical cells.
        # A legacy plan omits the rate basis. The measured row cannot add one.
        plan_keys = attempt.keys() | {"pacing_rate_basis"}
        recorded_plan = {key: row[key] for key in plan_keys if key in row}
        if json.dumps(recorded_plan, sort_keys=True) != json.dumps(attempt, sort_keys=True):
            status = "evidence mismatch"
        elif not isinstance(row.get("status"), str) or not row["status"]:
            status = "evidence unavailable"
        else:
            return row
    return attempt | {"status": status}


def attempt_groups(root: Path, case_id: str, plan: dict, *, verify_adaptive=None) -> dict:
    groups = {}
    names = set()
    for attempt in plan["attempts"]:
        if plan.get("adaptive_no_drop"):
            name = attempt["attempt"]
            if not isinstance(name, str) or name in names:
                raise ValueError(f"invalid or duplicate attempt id {name!r} in {case_id}/plan.json")
            names.add(name)
        test = attempt["engine"] if attempt["transport"] == "raw" else attempt["transport"]
        size = attempt.get("packet_size", attempt.get("message_size"))
        key = test, size, attempt.get("requested_pacing_gbps"), attempt.get("requested_aggregate_pacing_gbps")
        row = read_attempt(root, case_id, attempt)
        if plan.get("adaptive_no_drop") and (row["status"] == "completed" or row.get("zero_rx_queue")):
            problem = (verify_adaptive(root / case_id / attempt["attempt"], attempt, plan["ports"], row)
                       if verify_adaptive else "evidence unavailable")
            if problem:
                row = attempt | {"status": problem}
        groups.setdefault(key, []).append(row)
    return groups


def metric_summary(completed: list[dict], key: str) -> str:
    values = [row[key] for row in completed if row.get(key) is not None]
    if not values:
        return "—"
    median = f"{statistics.median(values):.3f}"
    return f"{median} ({len(values)}/{len(completed)})" if len(values) != len(completed) else median


def packet_totals(completed: list[dict]) -> str:
    keys = ("tx_packets", "rx_packets", "rx_drain_packets")
    if not completed or any(row.get(key) is None for row in completed for key in keys):
        return "—"
    tx, rx, drain = (sum(row[key] for row in completed) for key in keys)
    return f"{tx:,} / {rx:,} + {drain:,}"


def status_counts(rows: list[dict]) -> str:
    counts = Counter(row["status"].replace("_", " ") for row in rows if row["status"] != "completed")
    return ", ".join(f"{count} {md(status)}" for status, count in sorted(counts.items())) or "—"


def wire_verified(row: dict) -> bool:
    if "wire_evidence" in row:
        return row["wire_evidence"] == "directional_phy_samples"
    # Unpaced raw reports use native path attribution from the directional packet deltas.
    return row.get("path") == "physical path verified by directional PHY counters"


def counts_close(row: dict) -> bool:
    if "directions" in row:
        return all(flow in row["directions"] and counts_close(row["directions"][flow])
                   for flow in BIDIRECTIONAL_FLOWS)
    return (row["tx_packets"] > 0
            and row["tx_packets"] == row["rx_packets"] + row["rx_drain_packets"]
            and row["tx_errors"] == row["rx_errors"] == 0)


def execution_code_keys(row: dict) -> tuple[str, ...]:
    stages = ("perftest_exit_code", "validation_exit_code")
    if row.get("transport") == "udp":
        return tuple(f"{role}_{stage}" for role in ("client", "server") for stage in stages)
    return stages


def wire_delivery_qualified(row: dict) -> bool:
    return (row["status"] == "completed"
            and all(row.get(key) == 0 for key in execution_code_keys(row))
            and wire_measurement_qualified(row))


def wire_measurement_qualified(row: dict) -> bool:
    if row.get("loss_status") != "loss_free" or not wire_verified(row):
        return False
    counts = ("tx_packets", "rx_packets", "rx_drain_packets", "tx_errors", "rx_errors",
              "tx_phy_packets_delta", "rx_phy_packets_delta")
    rates = ("tx_phy_median_gbps", "rx_phy_median_gbps")
    if (any(type(row.get(key)) is not int or row[key] < 0 for key in counts)
            or any(type(row.get(key)) not in (int, float) or not math.isfinite(row[key]) or row[key] <= 0
                   for key in rates)):
        return False
    return (counts_close(row)
            and row["tx_phy_packets_delta"] >= row["tx_packets"]
            and row["rx_phy_packets_delta"] >= row["rx_packets"] + row["rx_drain_packets"])


def active_tx_queues(configuration: dict) -> int:
    return configuration["queues"] * (2 if configuration.get("bidirectional") else 1)


def tx_pacing_gbps(attempt: dict, measurement: dict) -> float | None:
    udp = attempt.get("transport") == "udp"
    key = "tx_min_queue_payload_gbps" if udp else "tx_phy_median_gbps"
    rate = measurement.get(key)
    if type(rate) not in (int, float) or not 0 <= rate <= sys.float_info.max:
        return None
    if udp or "pacing_rate_basis" not in attempt:
        # Older raw bundles use the PHY-counter rate for qualification.
        return rate
    size = attempt.get("packet_size")
    if (attempt["pacing_rate_basis"] != RAW_WIRE_PACING_BASIS
            or type(size) is not int or not 64 <= size <= RAW_MAX_FRAME_SIZE):
        return None
    # The PHY byte counter includes FCS. The NIC cap also counts preamble/SFD and IFG.
    phy_bytes = size + ETHERNET_FCS_BYTES
    wire_rate = rate * ((phy_bytes + ETHERNET_PREAMBLE_AND_GAP_BYTES) / phy_bytes)
    return wire_rate if math.isfinite(wire_rate) else None


def pacing_target_gbps(attempt: dict, target_fraction: float) -> float | None:
    key = "requested_pacing_gbps" if attempt.get("transport") == "udp" else "requested_aggregate_pacing_gbps"
    requested = attempt.get(key)
    if type(requested) is not int or not 0 <= requested <= sys.float_info.max:
        return None
    target = requested * target_fraction
    return target if 0 <= target <= sys.float_info.max else None


def reaches_pacing_target(attempt: dict, measurement: dict, target: float) -> bool:
    measured = tx_pacing_gbps(attempt, measurement)
    return measured is not None and measured >= target


def pacing_qualified(row: dict, target_fraction: float) -> bool:
    if row.get("rate_status") != "reached" or not wire_delivery_qualified(row):
        return False
    target = pacing_target_gbps(row, target_fraction)
    if not target or not reaches_pacing_target(row, row, target):
        return False
    if not row.get("bidirectional"):
        return True
    for flow in BIDIRECTIONAL_FLOWS:
        side = row.get("directions", {}).get(flow, {})
        if (not wire_measurement_qualified(side) or not reaches_pacing_target(row, side, target / 2)
                or side["tx_phy_packets_delta"] != side["rx_phy_packets_delta"]):
            return False
    return True


def adaptive_evidence_problem(row: dict) -> str | None:
    if row["status"] != "completed":
        return row["status"]
    if any(type(row.get(key)) is not int or row[key] != 0 for key in execution_code_keys(row)):
        return "evidence_mismatch"
    if "requested_measurement_seconds" in row:
        intervals = ("measurement_seconds",)
        if row.get("transport") == "udp":
            intervals += ("tx_measurement_seconds", "rx_measurement_seconds")
        if any(type(row.get(key)) not in (int, float) or row[key] != row["requested_measurement_seconds"]
               for key in intervals):
            return "duration_mismatch"
    reasons = row.get("loss_reasons")
    loss = row.get("loss_status")
    if (not isinstance(reasons, str) or loss not in ("loss_free", "not_loss_free")
            or (loss == "loss_free") != (not reasons)):
        return "evidence_mismatch"
    if row.get("wire_evidence") != "directional_phy_samples":
        return "missing_wire_evidence"
    counts = ("tx_packets", "rx_packets", "rx_drain_packets", "tx_errors", "rx_errors")
    samples_and_deltas = tuple(f"{direction}_phy_{metric}" for direction in ("tx", "rx")
                               for metric in ("samples", "packets_delta"))
    rates = (row.get("tx_phy_median_gbps"), row.get("rx_phy_median_gbps"))
    if (any(type(row.get(key)) is not int or row[key] < 0 for key in counts)
            or any(type(row.get(key)) is not int or row[key] <= 0 for key in samples_and_deltas)
            or not all(type(value) in (int, float) and 0 < value <= sys.float_info.max for value in rates)
            or row["tx_phy_packets_delta"] < row["tx_packets"]
            or row["rx_phy_packets_delta"] < row["rx_packets"] + row["rx_drain_packets"]):
        return "missing_wire_evidence"
    if row.get("transport") == "udp":
        payload_rates = (row.get("tx_gbps"), row.get("rx_gbps"), row.get("tx_min_queue_payload_gbps"))
        if not all(type(value) in (int, float) and 0 <= value <= sys.float_info.max for value in payload_rates):
            return "evidence_mismatch"
        tx, rx, minimum = payload_rates
        average = tx / row["queues"]
        if minimum > average and not math.isclose(minimum, average):
            return "evidence_mismatch"
    return None


def zero_rx_failure(row: dict) -> bool:
    return (row.get("bidirectional") is True and "requested_measurement_seconds" in row
            and row.get("status") == "run_failed" and type(row.get("validation_exit_code")) is int
            and row["validation_exit_code"] == 0 and type(row.get("perftest_exit_code")) is int
            and row["perftest_exit_code"] == 1 and bool(row.get("zero_rx_queue")))


def bidirectional_wire_observed(row: dict) -> bool:
    # Congestion can discard TX before the wire. Paired PHY deltas still identify
    # this as a rejected rate, but can never qualify it as loss-free.
    for flow in BIDIRECTIONAL_FLOWS:
        side = row.get("directions", {}).get(flow, {})
        tx, rx = (side.get(f"{direction}_phy_packets_delta") for direction in ("tx", "rx"))
        if (type(tx) is not int or type(rx) is not int or tx != rx or not rx
                or rx < side.get("rx_packets", 0) + side.get("rx_drain_packets", 0)):
            return False
        if any(not (type(side.get(key)) in (int, float) and 0 < side[key] <= sys.float_info.max)
               for key in ("tx_phy_median_gbps", "rx_phy_median_gbps")):
            return False
    return True


def adaptive_outcome(row: dict, target_fraction: float) -> str:
    if zero_rx_failure(row):
        return "packet_loss"
    if problem := adaptive_evidence_problem(row):
        if (problem == "missing_wire_evidence" and row.get("bidirectional")
                and "packet_loss" in row["loss_reasons"].split("|") and bidirectional_wire_observed(row)):
            return "packet_loss"
        return problem
    if row["requested_pacing_gbps"]:
        target = pacing_target_gbps(row, target_fraction)
        if not target:
            return "delivery_inconclusive"
        if row.get("bidirectional"):
            rates = [tx_pacing_gbps(row, row.get("directions", {}).get(flow, {}))
                     for flow in BIDIRECTIONAL_FLOWS]
            target /= 2
        else:
            rates = [tx_pacing_gbps(row, row)]
        if None in rates:
            return "delivery_inconclusive"
        reached = all(rate >= target for rate in rates)
        expected = "reached" if reached else "under_target"
        if row.get("rate_status") != expected:
            return "delivery_inconclusive"
        if not reached:
            return "under_target"
    elif row.get("rate_status") != "unpaced":
        return "delivery_inconclusive"
    if wire_delivery_qualified(row) and (not row.get("bidirectional") or not row["requested_pacing_gbps"]
                                         or pacing_qualified(row, target_fraction)):
        return "loss_free"
    if "packet_loss" in row["loss_reasons"].split("|"):
        return "packet_loss"
    return "delivery_inconclusive"


def has_all_repetitions(rows: list[dict], repeats: int) -> bool:
    ids = [row.get("repetition") for row in rows]
    return (len(ids) == repeats and all(type(value) is int for value in ids)
            and set(ids) == set(range(1, repeats + 1)))


def adaptive_baseline(rows: list[dict], repeats: int, target_fraction: float) -> tuple[str, list[dict]]:
    if not has_all_repetitions(rows, repeats):
        return "inconclusive", []
    outcomes = [adaptive_outcome(row, target_fraction) for row in rows]
    usable = [row for row in rows if adaptive_evidence_problem(row) is None]
    if all(outcome == "loss_free" for outcome in outcomes):
        return "loss_free", usable
    if any(row.get("bidirectional") for row in rows) and set(outcomes) - {"loss_free", "packet_loss"}:
        return "inconclusive", usable
    return ("packet_loss" if "packet_loss" in outcomes else "inconclusive"), usable


def measurement_median(rows: list[dict], key: str) -> float | None:
    return statistics.median(row[key] for row in rows) if rows else None


def median_tx_pacing_gbps(rows: list[dict], flow: str | None = None) -> float | None:
    rates = [tx_pacing_gbps(row, row.get("directions", {}).get(flow, {}) if flow else row) for row in rows]
    return statistics.median(rates) if rates and None not in rates else None


def summarize_adaptive_no_drop(plan: dict, groups: dict, *, interrupted: bool) -> dict:
    repeats = plan["adaptive_no_drop"]["repeats"]
    queues = plan["queues"]
    target_fraction = plan["pacing_target_fraction"]
    udp = plan["transport"] == "ip"
    sizes = {}
    for (_, size, rate, _), rows in groups.items():
        sizes.setdefault(size, {})[rate] = rows
    results = []
    for size, rates in sizes.items():
        baseline, usable = adaptive_baseline(rates.get(0, []), repeats, target_fraction)
        best = max((rate for rate, rows in rates.items() if rate and has_all_repetitions(rows, repeats)
                    and all(adaptive_outcome(row, target_fraction) == "loss_free" for row in rows)), default=None)
        confirmed = rates[best] if best is not None else []
        results.append({
            "message_size" if udp else "packet_size": size,
            "unpaced_outcome": baseline,
            "unpaced_tx_phy_median_gbps": measurement_median(usable, "tx_phy_median_gbps"),
            "unpaced_rx_phy_median_gbps": measurement_median(usable, "rx_phy_median_gbps"),
            "highest_verified_pacing_gbps": best,
            "highest_verified_aggregate_pacing_gbps": best * active_tx_queues(plan) if best is not None else None,
            "highest_verified_rx_phy_median_gbps": measurement_median(confirmed, "rx_phy_median_gbps"),
            **({"unpaced_tx_payload_median_gbps": measurement_median(usable, "tx_gbps"),
                "unpaced_rx_payload_median_gbps": measurement_median(usable, "rx_gbps"),
                "highest_verified_rx_payload_median_gbps": measurement_median(confirmed, "rx_gbps")}
               if udp else {}),
        })
    return {"schema": 1, "mode": "adaptive_no_drop", "queues": queues, "pacing_target_fraction": target_fraction,
            "repeats": repeats, "interrupted": interrupted, "message_sizes" if udp else "frame_sizes": results}


def adaptive_no_drop_succeeded(summary: dict) -> bool:
    results = summary["message_sizes"] if "message_sizes" in summary else summary["frame_sizes"]
    return bool(results) and all(result["unpaced_outcome"] == "loss_free"
                                 or result["highest_verified_pacing_gbps"] is not None for result in results)


def payload_bytes(size: int, *, raw: bool) -> int:
    return size - UDP_IPV4_HEADER_SIZE if raw else size


def render_bandwidth(groups: dict, *, raw: bool, target_fraction: float | None,
                     adaptive_repeats: int | None = None, bidirectional: bool = False) -> list[str]:
    paced = target_fraction is not None
    udp_adaptive = adaptive_repeats is not None and not raw
    headings = ("Engine / transport", UDP_PAYLOAD_HEADING if raw else "Message (bytes)")
    if paced:
        headings += ("Requested Gbps / queue", "Requested total Gbps")
    prefix = "Combined " if bidirectional else ""
    headings += ("Completed / planned", f"{prefix}App RX Gbps")
    if udp_adaptive:
        headings += ("Slowest TX queue payload Gbps",)
    headings += (f"{prefix}TX PHY Gbps", f"{prefix}RX PHY Gbps")
    if bidirectional:
        headings += ("Client → server RX PHY Gbps", "Server → client RX PHY Gbps")
    headings += ("App TX / RX + drain", "Wire verified")
    if paced:
        headings += ("Loss-free", "Qualified / required" if adaptive_repeats else "Qualified")
    elif raw:
        headings += ("Matching packet counts",)
    headings += ("Other outcomes",)
    rows = []
    for (mode, size_bytes, rate, aggregate), attempts in groups.items():
        completed = [row for row in attempts if row["status"] == "completed"]
        row = (md(mode), payload_bytes(size_bytes, raw=raw))
        if paced:
            row += (rate if rate else "Unpaced", aggregate if rate else "—")
        row += (f"{len(completed)} / {len(attempts)}", metric_summary(completed, "rx_gbps"))
        if udp_adaptive:
            row += (metric_summary(completed, "tx_min_queue_payload_gbps"),)
        row += (metric_summary(completed, "tx_phy_median_gbps"), metric_summary(completed, "rx_phy_median_gbps"))
        if bidirectional:
            row += tuple(metric_summary([item.get("directions", {}).get(flow, {}) for item in completed],
                                        "rx_phy_median_gbps") for flow in BIDIRECTIONAL_FLOWS)
        row += (packet_totals(completed), f"{sum(map(wire_verified, completed))} / {len(attempts)}")
        if adaptive_repeats:
            outcomes = Counter(adaptive_outcome(item, target_fraction) for item in attempts)
            qualified = outcomes.pop("loss_free", 0)
            loss_free = sum(adaptive_evidence_problem(item) is None and wire_delivery_qualified(item)
                            for item in completed)
            row += (f"{loss_free} / {len(attempts)}", f"{qualified} / {adaptive_repeats}" if rate else "—")
            other = ", ".join(f"{count} {md(status.replace('_', ' '))}" for status, count in sorted(outcomes.items()))
            rows.append(row + (other or "—",))
            continue
        if paced:
            loss_free = [item for item in completed if item.get("loss_status") == "loss_free"]
            qualified = sum(pacing_qualified(item, target_fraction) for item in loss_free)
            row += (f"{len(loss_free)} / {len(attempts)}", f"{qualified} / {len(attempts)}" if rate else "—")
        elif raw:
            row += (f"{sum(map(counts_close, completed))} / {len(attempts)}",)
        rows.append(row + (status_counts(attempts),))
    lines = table(headings, rows)
    lines += ["Rates are medians across completed repeats with measurements. A parenthetical fraction gives "
              "the measured share of completed repeats when PHY samples are missing. Application counts sum "
              "submitted, received during measurement, and received during drain across completed repeats. "
              "Wire verified counts repeats with native directional PHY evidence out of all planned repeats.", ""]
    if raw:
        lines += ["Raw application rates count Ethernet frame bytes excluding FCS.", ""]
    if bidirectional:
        lines += ["Combined rates sum both traffic directions once per repeat. Wire verification and matching "
                  "application packet counts require evidence in both directions.", ""]
    if paced:
        wire_pacing = any(row.get("pacing_rate_basis") == RAW_WIRE_PACING_BASIS
                          for attempts in groups.values() for row in attempts)
        threshold = (f"reaches {target_fraction:.0%} of the requested payload rate on every TX queue"
                     if udp_adaptive else f"reaches {target_fraction:.0%} of the requested rate in both directions"
                     if bidirectional else f"reaches {target_fraction:.0%} of the requested rate"
                     if wire_pacing else "reaches the native pacing threshold")
        lines += [f"A qualified repeat is loss-free, has directional PHY evidence, and {threshold}. "
                  "The unpaced control is reported independently of qualification.", ""]
        if wire_pacing:
            lines += ["Raw pacing qualification adds Ethernet preamble and interframe gap to the measured TX PHY "
                      "rate. The PHY columns show the counter rates.", ""]
        if adaptive_repeats:
            lines += [f"A paced target is verified after {adaptive_repeats} qualifying repeats. "
                      "The search can test a target once before choosing whether to repeat it.", ""]
    elif raw:
        lines += ["A repeat has matching packet counts when its TX count is positive, its RX count plus "
                  "drain equals TX, and it records zero application errors. The denominator is all planned repeats.", ""]
    return lines


def render_latency(groups: dict, *, raw: bool) -> list[str]:
    coverage, lanes = [], []
    for (mode, size_bytes, _, _), attempts in groups.items():
        completed = [row for row in attempts if row["status"] == "completed"]
        payload = payload_bytes(size_bytes, raw=raw)
        coverage.append((md(mode), payload, f"{len(completed)} / {len(attempts)}", status_counts(attempts)))
        for row in completed:
            for lane in row.get("latency", ()):
                for clock in ("software", "hardware"):
                    method = lane.get(f"{clock}_method")
                    if not lane.get(f"{clock}_samples") or method == "application_rtt":
                        continue
                    label = "Hardware echo latency" if method == "reply_rx_hw_minus_request_tx_cqe" else md(method)
                    lanes.append((md(mode), payload, row["repetition"], md(lane["direction"]), lane["queue"],
                                  label, lane[f"{clock}_samples"], lane["timeouts"],
                                  *(lane[f"{clock}_{percentile}_ns"] for percentile in ("min", "median", "p95", "p99"))))
    size = UDP_PAYLOAD_HEADING if raw else "Message (bytes)"
    lines = table(("Engine / transport", size, "Completed / planned", "Other outcomes"), coverage)
    if lanes:
        lines += table(("Engine / transport", size, "Repeat", "Direction", "Queue", "Latency metric", "Samples", "Timeouts",
                        "Minimum (ns)", "Median (ns)", "p95 (ns)", "p99 (ns)"), lanes)
    else:
        lines += ["This case has no one-way or hardware echo latency measurements.", ""]
    return lines + ["The native latency results record the wire path as unverified by directional PHY evidence.", ""]


def render_no_drop(root: Path, case_id: str, plan: dict, groups: dict) -> list[str]:
    no_drop = read_bundle_json(root, case_id, "no-drop-summary.json", optional=True)
    if not no_drop:
        return ["The native no-drop verdict is unavailable.", ""]
    target_fraction = plan["pacing_target_fraction"]
    queues = plan["queues"]
    tx_queues = active_tx_queues(plan)
    supported = dict.fromkeys(size for _, size, _, _ in groups)
    for (_, size, rate, _), attempts in groups.items():
        if rate and all(pacing_qualified(row, target_fraction) for row in attempts):
            supported[size] = max(rate, supported[size] or 0)

    native_sizes = no_drop.get("frame_sizes")
    if (type(no_drop.get("schema")) is not int or no_drop["schema"] != 1 or no_drop.get("queues") != queues
            or no_drop.get("pacing_target_fraction") != target_fraction or type(no_drop.get("interrupted")) is not bool
            or not isinstance(native_sizes, list) or len(native_sizes) != len(supported)
            or any(not isinstance(row, dict) or type(row.get("packet_size")) is not int for row in native_sizes)
            or {row["packet_size"] for row in native_sizes} != supported.keys()):
        return ["The native no-drop summary does not match the saved run plan.", ""]

    heading = "Native no-drop verdict" + (" (interrupted)" if no_drop["interrupted"] else "")
    native_by_size = {row["packet_size"]: row for row in native_sizes}
    rate_fields = ("highest_no_drop_pacing_gbps", "highest_no_drop_aggregate_pacing_gbps")
    rows = []
    for size, rate in supported.items():
        native = native_by_size[size]
        payload = payload_bytes(size, raw=True)
        aggregate = rate * tx_queues if rate is not None else None
        if any(key not in native or type(native[key]) is not type(expected) or native[key] != expected
               for key, expected in zip(rate_fields, (rate, aggregate))):
            rows.append((payload, "Evidence mismatch", "—"))
        else:
            rows.append((payload, rate if rate is not None else "No qualified rate", aggregate if rate is not None else "—"))
    return [f"**{heading}.** All planned repeats at a rate must qualify.", "",
            *table((UDP_PAYLOAD_HEADING, "Highest qualifying Gbps / queue", "Highest qualifying total Gbps"), rows)]


def render_adaptive_no_drop(root: Path, case_id: str, plan: dict, groups: dict) -> list[str]:
    native = read_bundle_json(root, case_id, "no-drop-summary.json", optional=True)
    if not native:
        return ["The adaptive no-drop verdict is unavailable.", ""]
    interrupted = native.get("interrupted")
    expected = summarize_adaptive_no_drop(plan, groups, interrupted=interrupted)
    if type(interrupted) is not bool or json.dumps(native, sort_keys=True) != json.dumps(expected, sort_keys=True):
        return ["The adaptive no-drop summary does not match the saved attempt evidence.", ""]
    heading = "Adaptive no-drop verdict" + (" (interrupted)" if interrupted else "")
    udp = plan["transport"] == "ip"
    size = "Message (bytes)" if udp else UDP_PAYLOAD_HEADING
    headings = (size, "Unpaced verdict")
    if udp:
        headings += ("Unpaced app RX Gbps",)
    headings += ("Unpaced RX PHY Gbps", "Highest verified Gbps / queue", "Highest verified total Gbps")
    if udp:
        headings += ("Verified app RX Gbps",)
    headings += ("Verified RX PHY Gbps",)

    def rate_text(value) -> str:
        return f"{value:.3f}" if value is not None else "—"

    rows = []
    for result in native["message_sizes" if udp else "frame_sizes"]:
        rate = result["highest_verified_pacing_gbps"]
        payload = payload_bytes(result["message_size" if udp else "packet_size"], raw=not udp)
        row = (payload, result["unpaced_outcome"].replace("_", " "))
        if udp:
            row += (rate_text(result["unpaced_rx_payload_median_gbps"]),)
        row += (rate_text(result["unpaced_rx_phy_median_gbps"]), rate if rate is not None else "—",
                result["highest_verified_aggregate_pacing_gbps"] if rate is not None else "—")
        if udp:
            row += (rate_text(result["highest_verified_rx_payload_median_gbps"]),)
        rows.append(row + (rate_text(result["highest_verified_rx_phy_median_gbps"]),))
    lines = [f"**{heading}.** Highest verified refers to the tested targets with the required qualifying repeats.", ""]
    lines += table(headings, rows)
    return lines


def render_case(root: Path, case: dict, case_id: str, *, verify_adaptive=None) -> list[str]:
    lines = [f"## {md(case['title'])}", ""]
    plan = read_bundle_json(root, case_id, "plan.json", optional=True)
    adaptive = plan.get("adaptive_no_drop")
    planned = len(plan["attempts"]) if adaptive else case["planned_attempts"]
    lines += [f"Case `{case_id}` · {md(case['status'])} · {planned} planned attempts", ""]
    if not plan:
        return lines + ["The native plan is unavailable.", ""]
    lines += [f"Run plan `{case_id}/plan.json` in the results bundle.", ""]
    preflight = plan.get("link_preflight", {})
    if preflight.get("error"):
        lines += ["Link preflight failed. See the case plan for details.", ""]
    bidirectional = plan.get("bidirectional", False)
    hardware_rtt = plan.get("hardware_rtt", False)
    port_labels = ("Client", "Server") if bidirectional or hardware_rtt else ("TX", "RX")
    for direction, label in zip(("tx", "rx"), port_labels):
        mtu = plan["ports"][direction].get("mtu")
        speed = preflight.get("ports", {}).get(direction, {}).get("speed_mbps")
        port_label = f"- {label} port MTU {mtu if type(mtu) is int else 'unavailable'}"
        if type(speed) is int and speed > 0:
            port_label += f", negotiated link {speed / 1000:g} Gbps"
        lines.append(port_label)
    options = case["effective_options"]
    queue_pairs = plan["queues"]
    queue_label = "queue pair" if queue_pairs == 1 else "queue pairs"
    placement = " per port" if bidirectional else ""
    settings = [f"{queue_pairs} {queue_label}{placement}", f"{options['repeats']} repeats per cell"]
    if bidirectional:
        settings.append("bidirectional")
    if hardware_rtt:
        settings.append("hardware echo")
    if adaptive:
        speed = adaptive["tx_link_speed_mbps"]
        settings.append(f"adaptive no-drop, TX link {speed / 1000:g} Gbps" if speed is not None
                        else "adaptive no-drop, search bound by measured unpaced TX")
    for key in ("seconds", "warmup_seconds", "samples", "warmup_samples", "batch_size",
                "tx_poll", "rx_poll", "tx_depth", "rx_depth", "realtime_priority"):
        if options.get(key) is not None:
            settings.append(f"{key.replace('_', ' ')} {options[key]}")
    if workload := options.get("gpu_workload"):
        settings.append("GPU workload " + ", ".join(f"{key.replace('_', ' ')} {value}"
                                                     for key, value in workload.items()))
    lines.append(f"- {md(', '.join(settings))}")
    for direction in ("tx", "rx"):
        regions = dict.fromkeys(", ".join(attempt["memory_regions"][direction]) for attempt in plan["attempts"])
        if any(regions):
            lines.append(f"- {direction.upper()} memory regions {md(' / '.join(regions))}")
    groups = attempt_groups(root, case_id, plan, verify_adaptive=verify_adaptive)
    versions = dict.fromkeys(row["daqiri_version"] for group in groups.values() for row in group
                             if row["status"] == "completed" and row.get("daqiri_version"))
    if versions:
        lines.append(f"- DAQIRI version {md(', '.join(versions))}")
    lines.append("")
    raw = plan["transport"] == "raw"
    if plan["test"] == "latency":
        lines += render_latency(groups, raw=raw)
    else:
        target_fraction = plan.get("pacing_target_fraction")
        lines += render_bandwidth(groups, raw=raw, target_fraction=target_fraction,
                                  adaptive_repeats=adaptive["repeats"] if adaptive else None,
                                  bidirectional=bidirectional)
        if adaptive:
            lines += render_adaptive_no_drop(root, case_id, plan, groups)
        elif target_fraction is not None:
            lines += render_no_drop(root, case_id, plan, groups)
    return lines


def render(output: Path, *, verify_adaptive=None) -> str:
    root = output.resolve()
    manifest = read_bundle_json(root, "manifest.json")
    if manifest.get("schema") != 1 or not manifest.get("cases"):
        raise ValueError(f"unsupported benchmark suite manifest in {root}")
    provenance = manifest["provenance"]
    lines = [f"# {md(manifest['title'])}", "",
             f"- Platform {md(manifest['platform'])}",
             f"- System model {md(provenance['system_model'] or 'unavailable')}",
             f"- Started {md(provenance['started_at_utc'])}",
             f"- Suite status {md(manifest['status'])}",
             f"- Recipe snapshot `recipe.yaml` in the results bundle, SHA-256 `{manifest['recipe']['sha256']}`"]
    if label := provenance.get("source_revision"):
        lines.append(f"- Source revision {md(label)}")
    if family := manifest.get("case_family"):
        lines.append(f"- Selected case family {md(family)}")
    if preflight := manifest.get("link_preflight"):
        if speed := preflight.get("required_speed_gbps"):
            lines.append(f"- Required link speed {md(speed)} Gbps on both ports")
        if preflight.get("require_no_pause"):
            lines.append("- Required TX and RX Ethernet pause off on both ports")
        if preflight.get("require_distinct_pcie_attachments"):
            lines.append("- Required distinct PCIe attachments for bandwidth cases")
    if head := provenance.get("git_head"):
        changed = provenance["git_worktree_dirty"]
        state = "working tree had changes" if changed else "working tree clean" if changed is False else "status unavailable"
        lines.append(f"- Harness Git HEAD `{head}` ({state})")
    lines.append("")
    case_ids = set()
    for case in manifest["cases"]:
        case_id = require_case_id(case["id"])
        if case_id in case_ids:
            raise ValueError(f"duplicate case id {case_id!r} in benchmark suite manifest")
        case_ids.add(case_id)
        lines += render_case(root, case, case_id, verify_adaptive=verify_adaptive)
    return "\n".join(lines)
