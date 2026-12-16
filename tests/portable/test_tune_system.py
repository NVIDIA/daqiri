# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import logging
import subprocess

import pytest

from python import tune_system


@pytest.mark.parametrize(
    ("address", "expected"),
    [
        ("0005:03:00.1", "0005:03:00.1"),
        ("00000005:0A:0B.7", "0005:0a:0b.7"),
        ("/sys/bus/pci/devices/0000:17:00.0", "0000:17:00.0"),
        ("17:00.0", None),
        ("0000:17:00.8", None),
    ],
)
def test_normalize_pci_address(address: str, expected: str | None) -> None:
    assert tune_system.normalize_pci_address(address) == expected


def test_parse_lspci_link_line() -> None:
    line = "LnkSta: Speed 32GT/s, Width x8 (downgraded)"
    assert tune_system.parse_lspci_link_line(line) == ("32GT/s", "x8")


@pytest.mark.parametrize(
    ("speed", "width", "generation", "bandwidth"),
    [
        ("16GT/s", "x16", "Gen4", pytest.approx(31.504)),
        ("32GT/s", "x8", "Gen5", pytest.approx(31.504)),
        ("unknown", "x8", "", None),
    ],
)
def test_pcie_link_calculations(
    speed: str,
    width: str,
    generation: str,
    bandwidth: float | None,
) -> None:
    assert tune_system.pcie_generation(speed) == generation
    assert tune_system.pcie_bandwidth_gb_per_sec(speed, width) == bandwidth


def answer_prompts(monkeypatch, *answers):
    replies = iter(answers)
    prompts = []

    def reply(prompt):
        prompts.append(prompt)
        return next(replies)

    monkeypatch.setattr("builtins.input", reply)
    return prompts


@pytest.mark.parametrize(("answer", "expected"), [("", "powersave"), ("yes", "performance")])
def test_set_cpu_governor_confirms_once_for_shared_policy(monkeypatch, tmp_path, answer, expected):
    monkeypatch.setattr(tune_system, "CPU_SYSFS", tmp_path)
    (tmp_path / "online").write_text("0-1\n")
    policy = tmp_path / "policy0"
    policy.mkdir()
    governor = policy / "scaling_governor"
    governor.write_text("powersave\n")
    (policy / "scaling_available_governors").write_text("powersave performance\n")
    for cpu in (0, 1):
        (tmp_path / f"cpu{cpu}").mkdir()
        (tmp_path / f"cpu{cpu}" / "cpufreq").symlink_to(policy)

    prompts = answer_prompts(monkeypatch, answer)
    assert tune_system.tune_system("cpu-freq") == 0
    assert governor.read_text().strip() == expected
    assert len(prompts) == 1


@pytest.mark.parametrize(("answer", "expected"), [("n", "1"), ("y", "256")])
def test_set_hugepages_prompts_for_size_count_and_confirmation(
    monkeypatch, tmp_path, answer, expected
):
    monkeypatch.setattr(tune_system, "HUGEPAGE_SYSFS", tmp_path)
    meminfo = tmp_path / "meminfo"
    meminfo.write_text("MemTotal: 4194304 kB\nHugepagesize: 1048576 kB\n")
    monkeypatch.setattr(tune_system, "MEMINFO", meminfo)
    small = tune_system.hugepage_count_path(2048)
    large = tune_system.hugepage_count_path(1048576)
    for path, count in ((small, 1), (large, 0)):
        path.parent.mkdir()
        path.write_text(f"{count}\n")

    prompts = answer_prompts(monkeypatch, "4096", "2048", "0", "256", answer)
    assert tune_system.tune_system("hugepages") == 0
    assert small.read_text().strip() == expected
    assert large.read_text().strip() == "0"
    assert len(prompts) == 5
    assert tune_system.check_hugepages() is (answer == "y")


def test_set_mtu_configures_only_the_approved_interface(monkeypatch):
    monkeypatch.setattr(tune_system, "get_nic_info", lambda: [
        ("eth0", "0000:01:00.0"),
        ("eth1", "0000:01:00.1"),
    ])
    mtus = {"eth0": 1500, "eth1": 1500}
    monkeypatch.setattr(tune_system, "read_mtu", mtus.__getitem__)

    def command(*args):
        if args[:3] == ("ip", "-j", "-d"):
            return '[{"min_mtu": 68, "max_mtu": 8000}]'
        assert args[:4] == ("ip", "link", "set", "dev")
        assert args[4] == "eth1"
        mtus[args[4]] = int(args[-1])

    monkeypatch.setattr(tune_system, "tuning_command", command)
    prompts = answer_prompts(monkeypatch, "", "n", "9000", "7500", "yes")
    assert tune_system.tune_system("mtu") == 0
    assert mtus == {"eth0": 1500, "eth1": 7500}
    assert "8000" in prompts[0]
    assert len(prompts) == 5


def test_set_pause_checks_configured_values_and_verifies_after_write(monkeypatch, caplog):
    monkeypatch.setattr(tune_system, "get_nic_info", lambda: [("eth0", "0000:01:00.0")])
    writes = []

    def command(*args):
        if args == ("ethtool", "-a", "eth0"):
            return "Autonegotiate: on\nRX: on\nTX: on\nRX negotiated: off\nTX negotiated: off\n"
        writes.append(args)

    monkeypatch.setattr(tune_system, "tuning_command", command)
    answer_prompts(monkeypatch, "n")
    assert tune_system.tune_system("pause") == 0
    assert writes == []

    answer_prompts(monkeypatch, "yes")
    assert tune_system.tune_system("pause") == 1
    assert writes == [("ethtool", "-A", "eth0", "autoneg", "off", "rx", "off", "tx", "off")]
    assert "read back" in caplog.text


def test_set_mrrs_confirms_once_and_preserves_the_register_mask(monkeypatch):
    address = "0005:03:00.0"
    monkeypatch.setattr(tune_system, "get_nic_info", lambda: [("eth0", address), ("eth1", address)])
    register = "2833"

    def command(tool, selector, bdf, field):
        nonlocal register
        assert (tool, selector, bdf) == ("setpci", "-s", address)
        if field == "CAP_EXP+8.w":
            return register
        assert field == "CAP_EXP+8.w=5000:7000"
        register = "5833"

    monkeypatch.setattr(tune_system, "tuning_command", command)
    prompts = answer_prompts(monkeypatch, "yes")
    assert tune_system.tune_system("mrrs") == 0
    assert register == "5833"
    assert len(prompts) == 1


def test_gpu_clock_locks_are_confirmed_per_gpu_and_report_boot_commands(monkeypatch, caplog):
    writes = []

    def command(*args):
        option = args[1]
        if option.startswith("--query-gpu"):
            return 'GPU-a1, "Example GPU, A", Disabled, 2100, 8001\nGPU-b2, Second GPU, Enabled, 1400, 1500\n'
        gpu, option = args[2:4]
        if option == "-lmci":
            return "Memory Clock Switching Type: Runtime\n"
        assert gpu == "GPU-a1"
        if option.startswith("--query-gpu"):
            return "Enabled\n" if option.endswith("persistence_mode") else "1950, 8000\n"
        writes.append(option)
        return {
            "--persistence-mode=1": "Enabled persistence mode\n",
            "--lock-gpu-clocks=2100,2100": 'GPU clocks set to "(gpuClkMin 2100, gpuClkMax 2100)"\n',
            "--lock-memory-clocks=8001,8001": 'Memory clocks set to "(memClkMin 8001, memClkMax 8001)"\n',
        }[option]

    monkeypatch.setattr(tune_system, "tuning_command", command)
    prompts = answer_prompts(monkeypatch, "y", "")
    with caplog.at_level(logging.INFO):
        assert tune_system.tune_system("gpu-clocks") == 0
    assert len(prompts) == 2
    assert writes == ["--persistence-mode=1", "--lock-gpu-clocks=2100,2100", "--lock-memory-clocks=8001,8001"]
    assert "must be reapplied after reboot" in caplog.text
    assert "systemd oneshot service" in caplog.text
    assert "nvidia-smi -i GPU-a1 --lock-memory-clocks=8001,8001" in caplog.text
    assert "sampled SM clock 1950" in caplog.text


@pytest.mark.parametrize("mem_max", ["[N/A]", "1593"])
def test_gpu_clock_lock_continues_without_runtime_memory_or_persistence(
    monkeypatch, caplog, mem_max,
):
    def command(*args):
        if args[1].startswith("--query-gpu"):
            return f"GPU-a1, GPU, Disabled, 1400, {mem_max}\n"
        option = args[3]
        if option == "-lmci":
            assert mem_max != "[N/A]"
            return "Memory Clock Switching Type: Deferred (requires driver reload)\n"
        if option == "--persistence-mode=1":
            raise subprocess.CalledProcessError(
                3, args, output="Persistence mode is not supported for GPU 0000:01:00.0."
            )
        if option == "--query-gpu=clocks.sm,clocks.mem":
            return "1400, [N/A]\n"
        assert option == "--lock-gpu-clocks=1400,1400"
        return 'GPU clocks set to "(gpuClkMin 1400, gpuClkMax 1400)"\n'

    monkeypatch.setattr(tune_system, "tuning_command", command)
    answer_prompts(monkeypatch, "yes")
    with caplog.at_level(logging.INFO):
        assert tune_system.tune_system("gpu-clocks") == 0
    assert "persistence mode is unsupported" in caplog.text
    assert "Boot service command: nvidia-smi -i GPU-a1 --lock-gpu-clocks=1400,1400" in caplog.text
    assert "Boot service command: nvidia-smi -i GPU-a1 --persistence-mode=1" not in caplog.text


def test_gpu_clock_lock_reports_an_unconfirmed_target(monkeypatch, caplog):
    def command(*args):
        if args[1].startswith("--query-gpu"):
            return "GPU-a1, GPU, [N/A], 2100, [N/A]\n"
        assert args[3] == "--lock-gpu-clocks=2100,2100"
        return 'GPU clocks set to "(gpuClkMin 1800, gpuClkMax 1800)"\n'

    monkeypatch.setattr(tune_system, "tuning_command", command)
    answer_prompts(monkeypatch, "y")
    assert tune_system.tune_system("gpu-clocks") == 1
    assert "did not confirm a 2100 MHz lock" in caplog.text


def test_set_refuses_noninteractive_confirmation(monkeypatch):
    monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", "all"])
    monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: False)
    monkeypatch.setattr(tune_system, "tune_system", lambda _: pytest.fail("set called without a TTY"))
    with pytest.raises(SystemExit, match="interactive terminal"):
        tune_system.main()


def test_set_stops_at_eof_during_confirmation(monkeypatch):
    monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", "mrrs"])
    monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: True)
    monkeypatch.setattr(tune_system, "get_nic_info", lambda: [("eth0", "0000:01:00.0")])

    def command(*args):
        assert args[-1] == "CAP_EXP+8.w"  # A write would include '='.
        return "2833"

    def eof(_):
        raise EOFError

    monkeypatch.setattr(tune_system, "tuning_command", command)
    monkeypatch.setattr("builtins.input", eof)
    assert tune_system.main() == 130
