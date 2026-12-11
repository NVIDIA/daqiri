# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Run the GPU sensor control example over Linux loopback UDP."""

import os
from pathlib import Path
import subprocess

import pytest

pytestmark = pytest.mark.platform
ROOT = Path(__file__).resolve().parents[2]


def test_sensor_control_example():
    executable = Path(os.environ.get(
        "DAQIRI_SENSOR_CONTROL_EXAMPLE",
        ROOT / "build/examples/daqiri_example_sensor_control",
    )).resolve()
    if not executable.is_file():
        reason = f"build the example or set DAQIRI_SENSOR_CONTROL_EXAMPLE: {executable}"
        if os.environ.get("DAQIRI_PLATFORM_REQUIRE_SENSOR_CONTROL") == "1":
            pytest.fail(reason)
        pytest.skip(reason)
    config = ROOT / "examples/daqiri_example_sensor_control.yaml"
    result = subprocess.run([str(executable), str(config)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=60, check=False)
    assert result.returncode == 0, result.stdout
    assert "control packets: 2" in result.stdout, result.stdout
    assert "PASS" in result.stdout, result.stdout
