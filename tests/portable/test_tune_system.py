# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import logging
import subprocess
from types import SimpleNamespace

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


@pytest.fixture
def cpu_tuning_files(monkeypatch, tmp_path):
    cpu = tmp_path / "cpu"
    cpu.mkdir()
    monkeypatch.setattr(tune_system, "CPU_SYSFS", cpu)
    for name, value in (("online", "0-7"), ("possible", "0-7"), ("isolated", "4-5"), ("nohz_full", "(null)")):
        (cpu / name).write_text(f"{value}\n")
    cmdline = tmp_path / "cmdline"
    monkeypatch.setattr(tune_system, "KERNEL_CMDLINE", cmdline)
    monkeypatch.setattr(tune_system, "GRUB_DEFAULTS", tmp_path / "grub")
    monkeypatch.setattr(tune_system, "KERNEL_INSTALL_CMDLINE", tmp_path / "kernel-cmdline")
    monkeypatch.setattr(tune_system, "PCI_SYSFS_DEVICES", str(tmp_path / "devices"))
    cmdline.write_text("isolcpus=domain,managed_irq,4-5 irqaffinity=0-7 no_rcucb=4-5\n")
    return cmdline


def test_cpu_boot_check_reports_rcu_and_irq_overlap(cpu_tuning_files, caplog):
    tune_system.check_kernel_cmdline()
    assert "Use rcu_nocbs=<CPU list>" in caplog.text
    assert "Polling CPUs without configured RCU offload: 4-5" in caplog.text
    assert "Default IRQ affinity includes polling CPUs 4-5" in caplog.text
    caplog.clear()
    cpu_tuning_files.write_text("isolcpus=domain,4-5 isolcpus=nohz,4-N:2/4 irqaffinity=0-3,6-7\n")
    tune_system.check_kernel_cmdline()
    assert not caplog.records


def test_cpu_isolation_plan_asks_for_polling_cpus_and_prints_boot_args(
    monkeypatch, cpu_tuning_files, capsys,
):
    before = cpu_tuning_files.read_text()
    prompts = answer_prompts(monkeypatch, "0-7", "4-5")
    assert tune_system.plan_cpu_isolation(None)
    assert len(prompts) == 2
    assert "isolcpus=domain,managed_irq,4-5 nohz_full=4-5 rcu_nocbs=4-5 irqaffinity=0-3,6-7" in capsys.readouterr().out
    assert cpu_tuning_files.read_text() == before


def test_cmdline_compares_grub_defaults_and_dropins_with_running_kernel(
    cpu_tuning_files, tmp_path, caplog,
):
    grub = tmp_path / "grub"
    grub.write_text('GRUB_CMDLINE_LINUX="iommu.passthrough=1"\nGRUB_CMDLINE_LINUX_DEFAULT="quiet"\n')
    dropins = grub.with_suffix(".d")
    dropins.mkdir()
    (dropins / "10-isolation.cfg").write_text(
        'GRUB_CMDLINE_LINUX="${GRUB_CMDLINE_LINUX} isolcpus=domain,managed_irq,4-5"\n'
    )
    (dropins / "20-tuning.cfg").write_text(
        'GRUB_CMDLINE_LINUX_DEFAULT="$GRUB_CMDLINE_LINUX_DEFAULT nohz_full=4-5 rcu_nocbs=4-5 irqaffinity=0-3,6-7"\n'
    )
    (dropins / "ignored.cfg.bak").write_text('GRUB_CMDLINE_LINUX="irqaffinity=4-5"\n')
    pci = tmp_path / "devices" / "0000:02:00.0"
    pci.mkdir(parents=True)
    (pci / "driver").symlink_to(tmp_path / "drivers" / "vfio-pci")
    (pci / "iommu_group").symlink_to(tmp_path / "iommu_groups" / "8")

    with caplog.at_level(logging.INFO):
        tune_system.check_kernel_cmdline()
    assert "Boot settings from running kernel" in caplog.text
    assert f"saved source ({grub} and 2 GRUB drop-ins)" in caplog.text
    assert "differs from the running kernel for nohz_full, rcu_nocbs, irqaffinity, iommu.passthrough" in caplog.text
    assert "0000:02:00.0: vfio-pci bound with IOMMU group 8" in caplog.text


def test_cpu_isolation_plan_preserves_saved_masks_and_ignores_unrelated_args(
    monkeypatch, cpu_tuning_files, tmp_path, capsys,
):
    monkeypatch.setattr(tune_system.os, "uname", lambda: SimpleNamespace(release="5.18.0"))
    entry = tmp_path / "linux.conf"
    entry.write_text(
        "title Linux\nlinux /vmlinuz\n"
        "options root=UUID=example iommu=pt isolcpus=domain,6 isolcpus=managed_irq,7 "
        "nohz_full=6 rcu_nocbs=7 irqaffinity=0-2\n"
    )
    original = entry.read_text()

    assert tune_system.plan_cpu_isolation("4-5", entry)
    output = capsys.readouterr().out
    assert ("isolcpus=domain,4-6 isolcpus=managed_irq,4-5,7 nohz_full=4-6 "
            "rcu_nocbs=4-5,7 irqaffinity=0-2") in output
    assert "iommu=pt" not in output
    assert entry.read_text() == original


def test_cpu_isolation_plan_refuses_distinct_masks_on_linux_515(
    monkeypatch, cpu_tuning_files, tmp_path, capsys,
):
    monkeypatch.setattr(tune_system.os, "uname", lambda: SimpleNamespace(release="5.15.0-ubuntu"))
    saved = tmp_path / "kernel-cmdline"
    saved.write_text("isolcpus=domain,6 nohz_full=6 irqaffinity=0-3,7\n")

    with pytest.raises(ValueError, match="Cannot preserve distinct.*Linux 5.15"):
        tune_system.plan_cpu_isolation("4-5")
    assert "isolcpus=" not in capsys.readouterr().out

    assert tune_system.plan_cpu_isolation("4-6")
    assert "isolcpus=domain,managed_irq,4-6 nohz_full=4-6" in capsys.readouterr().out


def test_cpu_isolation_plan_needs_resolved_boot_source(cpu_tuning_files, tmp_path, capsys):
    grub = tmp_path / "grub"
    grub.write_text('GRUB_CMDLINE_LINUX="isolcpus=domain,6 nohz_full=6 irqaffinity=0-3"\n')
    dropins = grub.with_suffix(".d")
    dropins.mkdir()
    (dropins / "unresolved.cfg").write_text(
        'GRUB_CMDLINE_LINUX="$GRUB_CMDLINE_LINUX $TUNING"\n'
    )

    with pytest.raises(ValueError, match="Select a resolved boot entry with --boot-config"):
        tune_system.plan_cpu_isolation("4-5")
    assert "isolcpus=" not in capsys.readouterr().out

    entry = tmp_path / "literal.conf"
    entry.write_text("options isolcpus=domain,6 nohz_full=6 irqaffinity=0-3\n")
    assert tune_system.plan_cpu_isolation("4-6", entry)
    assert "irqaffinity=0-3" in capsys.readouterr().out


def test_cpu_isolation_plan_reports_when_saved_settings_only_need_activation(
    cpu_tuning_files, tmp_path, capsys,
):
    grub = tmp_path / "grub"
    grub.write_text(
        'GRUB_CMDLINE_LINUX="isolcpus=domain,managed_irq,4-5 nohz_full=4-5 irqaffinity=0-3,6-7"\n'
    )
    assert tune_system.plan_cpu_isolation("4-5")
    output = capsys.readouterr().out
    assert "already covers CPUs 4-5 with isolation, RCU offload, and IRQ separation" in output
    assert "The running kernel differs" in output
    assert "Replace the corresponding arguments" not in output


@pytest.mark.parametrize(("answer", "expected"), [("", "2-5"), ("yes", "2-3")])
def test_nic_irq_affinity_previews_and_verifies_an_approved_move(
    monkeypatch, tmp_path, cpu_tuning_files, caplog, capsys, answer, expected,
):
    devices = tmp_path / "devices"
    monkeypatch.setattr(tune_system, "PCI_SYSFS_DEVICES", str(devices))
    nic = devices / "0000:01:00.0"
    vector = nic / "msi_irqs" / "60"
    vector.parent.mkdir(parents=True)
    vector.touch()
    (nic / "vendor").write_text("0x15b3")
    (nic / "class").write_text("0x020000")
    proc_irq = tmp_path / "irq"
    monkeypatch.setattr(tune_system, "IRQ_PROCFS", proc_irq)
    path = proc_irq / "60" / "smp_affinity_list"
    path.parent.mkdir(parents=True)
    path.write_text("2-5\n")
    path.with_name("effective_affinity_list").symlink_to(path)
    vector.with_name("61").touch()
    managed = proc_irq / "61" / "smp_affinity_list"
    managed.parent.mkdir()
    managed.write_text("4\n")
    managed.with_name("effective_affinity_list").symlink_to(managed)
    managed.chmod(0o444)

    assert tune_system.check_irq_affinity()
    assert "IRQ 60: effective affinity includes polling CPUs 4-5" in caplog.text
    prompts = answer_prompts(monkeypatch, answer)
    assert tune_system.set_irq_affinity([nic.name], "4-5")
    assert len(prompts) == 1
    assert path.read_text().strip() == expected
    assert managed.read_text().strip() == "4"
    assert "IRQ 61: affinity is read-only" in caplog.text
    preview = capsys.readouterr().out
    assert "IRQ 60" in preview
    assert "IRQ 61" not in preview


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


@pytest.mark.parametrize(("answer", "expected"), [("n", "1"), ("y", "256"), (None, "256")])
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

    if answer is None:
        monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
        monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: False)
        monkeypatch.setattr(tune_system.sys, "argv", [
            "tune_system.py", "--set", "hugepages", "--yes",
            "--hugepage-size-kib", "2048", "--hugepage-count", "256",
        ])
        prompts = answer_prompts(monkeypatch)
        assert tune_system.main() == 0
        assert tune_system.main() == 0
        assert prompts == []
    else:
        prompts = answer_prompts(monkeypatch, "4096", "2048", "0", "256", answer)
        assert tune_system.tune_system("hugepages") == 0
        assert len(prompts) == 5
    assert small.read_text().strip() == expected
    assert large.read_text().strip() == "0"
    assert tune_system.check_hugepages() is (expected == "256")


@pytest.mark.parametrize("unattended", [False, True])
def test_set_mtu_configures_only_the_approved_interface(monkeypatch, unattended):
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
        mtus[args[4]] = int(args[-1])

    monkeypatch.setattr(tune_system, "tuning_command", command)
    if unattended:
        monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
        monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: False)
        monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", "mtu", "--yes", "--mtu", "7500"])
        prompts = answer_prompts(monkeypatch)
        assert tune_system.main() == 0
        assert prompts == []
        assert mtus == {"eth0": 7500, "eth1": 7500}
    else:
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


MLXCONFIG_VERBOSE = """
Device type: ConnectX7
Configurations:                    Default     Current      Next Boot
* REAL_TIME_CLOCK_ENABLE           False(0)    False(0)     True(1)
  ACCURATE_TX_SCHEDULER             False(0)    False(0)     False(0)
  PROG_PARSE_GRAPH                  False(0)    False(0)     False(0)
* FLEX_PARSER_PROFILE_ENABLE        0           4            4
  CQE_COMPRESSION                   BALANCED(0) BALANCED(0)  BALANCED(0)
"""


def test_mlxconfig_selects_physical_functions_without_requiring_a_driver(monkeypatch, tmp_path):
    monkeypatch.setattr(tune_system, "PCI_SYSFS_DEVICES", str(tmp_path))
    for bdf, vendor, device_class in (
        ("0000:01:00.0", "0x15b3", "0x020000"),
        ("0000:01:00.1", "0x15b3", "0x020000"),
        ("0000:02:00.0", "0x8086", "0x020000"),
        ("0000:03:00.0", "0x15b3", "0x080000"),
    ):
        path = tmp_path / bdf
        path.mkdir()
        (path / "vendor").write_text(vendor)
        (path / "class").write_text(device_class)
    (tmp_path / "0000:01:00.1" / "physfn").symlink_to(tmp_path / "0000:01:00.0")
    assert tune_system.nvidia_nic_devices() == ["0000:01:00.0"]


def test_check_mlxconfig_distinguishes_current_from_pending(monkeypatch, caplog):
    address = "0005:03:00.0"
    monkeypatch.setattr(tune_system, "nvidia_nic_devices", lambda: [address, "0005:03:00.1"])
    monkeypatch.setattr(tune_system.shutil, "which", lambda _: "/usr/bin/mlxconfig")
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--check", "mlxconfig", "--pci", address])
    answer_prompts(monkeypatch)

    def command(*args):
        assert args == ("mlxconfig", "--enable_verbosity", "-d", address, "query")
        return MLXCONFIG_VERBOSE

    monkeypatch.setattr(tune_system, "tuning_command", command)
    with caplog.at_level(logging.INFO):
        assert tune_system.main() == 0
    assert "REAL_TIME_CLOCK_ENABLE: current False(0), next boot True(1) (change pending)" in caplog.text
    assert "CQE_COMPRESSION: current BALANCED(0), next boot BALANCED(0)" in caplog.text


@pytest.mark.parametrize("all_devices", [False, True])
def test_set_mlxconfig_stages_only_approved_changes_and_reads_back(
    monkeypatch, caplog, capsys, all_devices,
):
    primary = "0000:01:00.0"
    secondary = "0000:02:00.0"
    queries = []
    writes = []
    next_boot_only = "Configurations: Next Boot\nREAL_TIME_CLOCK_ENABLE False(0)\n"
    outputs = {primary: MLXCONFIG_VERBOSE, secondary: next_boot_only}
    expected = {
        primary: ("ACCURATE_TX_SCHEDULER=1", "PROG_PARSE_GRAPH=1"),
        secondary: ("REAL_TIME_CLOCK_ENABLE=1",),
    }

    def command(*args):
        address = args[args.index("-d") + 1]
        if args[-1] == "query":
            queries.append(address)
            return outputs[address]
        assert args == ("mlxconfig", "-d", address, "--yes", "set", *expected[address])
        writes.append(address)
        outputs[address] = outputs[address].replace(
            "False(0)    False(0)     False(0)", "False(0)    False(0)     True(1)"
        ).replace("REAL_TIME_CLOCK_ENABLE False(0)\n", "REAL_TIME_CLOCK_ENABLE True(1)\n")

    monkeypatch.setattr(tune_system, "tuning_command", command)
    monkeypatch.setattr(tune_system, "nvidia_nic_devices", lambda: [primary, secondary])
    monkeypatch.setattr(tune_system.shutil, "which", lambda _: "/usr/bin/mlxconfig")
    monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
    monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: True)
    args = ["tune_system.py", "--set", "mlxconfig"]
    selected = [primary, secondary] if all_devices else [primary]
    if not all_devices:
        args.extend(("--pci", primary))
    monkeypatch.setattr(tune_system.sys, "argv", args)
    prompts = answer_prompts(monkeypatch, "yes", "y", "")
    with caplog.at_level(logging.INFO):
        assert tune_system.main() == 0
    assert len(prompts) == 3
    assert writes == selected
    assert queries == selected + [address for address in selected for _ in range(2)]
    preview = capsys.readouterr().out
    assert f"{primary}: ACCURATE_TX_SCHEDULER from False(0) to 1" in preview
    assert (f"{secondary}: REAL_TIME_CLOCK_ENABLE from False(0) to 1" in preview) is all_devices
    for address in selected:
        assert f"{address}: verified persistent next-boot settings" in caplog.text


def test_set_mlxconfig_verifies_next_boot_on_firmware_without_current_values(monkeypatch, caplog):
    state = tune_system.parse_mlxconfig(
        "Configurations: Next Boot\nREAL_TIME_CLOCK_ENABLE True(1)\nCQE_COMPRESSION BALANCED(0)\n"
    )
    assert "Current" not in state["REAL_TIME_CLOCK_ENABLE"]
    monkeypatch.setattr(tune_system, "read_mlxconfig", lambda _: state)
    address = "0000:01:00.0"

    def command(*args):
        assert args == ("mlxconfig", "-d", address, "--yes", "set", "CQE_COMPRESSION=1")

    monkeypatch.setattr(tune_system, "tuning_command", command)
    prompts = answer_prompts(monkeypatch, "yes")
    assert not tune_system.stage_mlxconfig({address: state})
    assert "CQE_COMPRESSION: requested 1 for next boot, read back BALANCED" in caplog.text
    assert len(prompts) == 1


def test_set_refuses_noninteractive_confirmation(monkeypatch):
    monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", "all"])
    monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: False)
    monkeypatch.setattr(tune_system, "tune_system", lambda _: pytest.fail("set called without a TTY"))
    with pytest.raises(SystemExit, match="interactive terminal"):
        tune_system.main()


@pytest.mark.parametrize("discovery", ["nic", "empty", "missing", "error"])
def test_unattended_mrrs_distinguishes_empty_and_failed_discovery(monkeypatch, discovery):
    monkeypatch.setattr(tune_system.os, "geteuid", lambda: 0)
    monkeypatch.setattr(tune_system.sys.stdin, "isatty", lambda: False)
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", "mrrs", "--yes"])
    monkeypatch.setattr(tune_system, "get_nic_info", tune_system.get_nic_info.__wrapped__)
    answer_prompts(monkeypatch)

    def discover(args, **kwargs):
        assert args == ["ibdev2netdev", "-v"]
        if discovery == "missing":
            raise FileNotFoundError("ibdev2netdev")
        if discovery == "error":
            raise subprocess.CalledProcessError(1, args, stderr="discovery failed")
        output = "0000:01:00.0 mlx5_0 port 1 ==> eth0 (Up)\n" if discovery == "nic" else ""
        return subprocess.CompletedProcess(args, 0, stdout=output)

    register = "2833"

    def command(*args):
        nonlocal register
        assert args[:3] == ("setpci", "-s", "0000:01:00.0")
        if args[-1] == "CAP_EXP+8.w":
            return register
        assert args[-1] == "CAP_EXP+8.w=5000:7000"
        register = "5833"

    monkeypatch.setattr(tune_system.subprocess, "run", discover)
    monkeypatch.setattr(tune_system, "tuning_command", command)
    assert tune_system.main() == (1 if discovery in ("error", "missing") else 0)
    assert register == ("5833" if discovery == "nic" else "2833")


@pytest.mark.parametrize(
    ("setting", "error"),
    [
        ("hugepages", "--hugepage-size-kib and --hugepage-count"),
        ("mtu", "requires --mtu"),
        ("irq-affinity", "requires --cpus"),
    ],
)
def test_unattended_set_requires_configuration(monkeypatch, capsys, setting, error):
    monkeypatch.setattr(tune_system.sys, "argv", ["tune_system.py", "--set", setting, "--yes"])

    with pytest.raises(SystemExit) as exc:
        tune_system.main()
    assert exc.value.code == 2
    assert error in capsys.readouterr().err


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
