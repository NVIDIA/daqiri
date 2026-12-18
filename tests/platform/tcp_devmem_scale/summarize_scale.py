# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

import csv
import json
from pathlib import Path
import re
import sys

root = Path(sys.argv[1])
fields = ["run", "memory", "ports", "queues_per_port", "flows", "link_gbps", "bytes",
          "wall_seconds", "wall_gbps", "steady_gbps", "steady_samples", "slowest_flow_gbps",
          "fastest_flow_gbps", "rx_wqe_errors", "rx_out_of_buffer"]
writer = csv.DictWriter(sys.stdout, fieldnames=fields)
writer.writeheader()
for path in sorted(root.glob("*/summary.json")):
    report = json.loads(path.read_text())
    config = report["config"]
    speeds = []
    for link in sorted(path.parent.glob("port*/phy-active.txt")):
        after = link.with_name("phy-after.txt")
        report_text = (after if after.is_file() else link).read_text()
        match = re.search(r"^Speed\s*:[^\n]*?(\d+)G\b", report_text, re.MULTILINE)
        speeds.append(match.group(1) if match else "?")
    rates = [row["gbps"] for row in report["flows"]]
    stats = report["hardware"]
    writer.writerow(dict(run=path.parent.name, memory=config["memory"], ports=config["ports"],
                         queues_per_port=config["queues"], flows=len(rates),
                         link_gbps="+".join(speeds), bytes=report["total_bytes"],
                         wall_seconds=report["wall_seconds"], wall_gbps=report["wall_gbps"],
                         steady_gbps=report["steady_gbps"], steady_samples=report["steady_samples"],
                         slowest_flow_gbps=min(rates), fastest_flow_gbps=max(rates),
                         rx_wqe_errors=sum(s.get("rx_wqe_err", 0) for s in stats),
                         rx_out_of_buffer=sum(s.get("rx_out_of_buffer", 0) for s in stats)))
