#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (c) 2024 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import argparse
import csv
import functools
import html
import json
import logging
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import textwrap
from collections import Counter, defaultdict
from ctypes import CDLL, byref, c_int, create_string_buffer
from dataclasses import dataclass, field
from pathlib import Path


PCI_SYSFS_DEVICES = "/sys/bus/pci/devices"
PCI_BDF_RE = re.compile(
    r"^([0-9a-fA-F]{4,8}):([0-9a-fA-F]{2}):([0-9a-fA-F]{2})\.([0-7])$"
)
PCI_ROOT_RE = re.compile(r"^pci[0-9a-fA-F]{4}:[0-9a-fA-F]{2}$")
OPTIMAL_TOPOLOGY_CONNECTIONS = {"PIX", "PXB"}
PCIE_EFFECTIVE_GB_PER_SEC_PER_LANE = {
    2.5: 0.250,
    5.0: 0.500,
    8.0: 0.985,
    16.0: 1.969,
    32.0: 3.938,
    64.0: 7.563,
}
BAR1_BLACKWELL_MIN_MIB = 32768  # 32 GiB
PCIE_DEVICE_CONTROL_REGISTER = "CAP_EXP+8.w"
PCIE_MRRS_MASK = 0x7000
PCIE_MRRS_4096 = 0x5000
CPU_SYSFS = Path("/sys/devices/system/cpu")
KERNEL_CMDLINE = Path("/proc/cmdline")
GRUB_DEFAULTS = Path("/etc/default/grub")
KERNEL_INSTALL_CMDLINE = Path("/etc/kernel/cmdline")
IRQ_PROCFS = Path("/proc/irq")
HUGEPAGE_SYSFS = Path("/sys/kernel/mm/hugepages")
MEMINFO = Path("/proc/meminfo")
MIN_HUGEPAGE_KIB = 500 * 1024
STANDARD_MTU_LIMIT = 1518
SYSTEM_TUNING_GUIDE = "https://nvidia.github.io/daqiri/tutorials/system_configuration/"
MLXCONFIG_CLOCK = "REAL_TIME_CLOCK_ENABLE"
MLXCONFIG_SCHEDULER = "ACCURATE_TX_SCHEDULER"
MLXCONFIG_FLEX = "PROG_PARSE_GRAPH"
MLXCONFIG_PROFILE = "FLEX_PARSER_PROFILE_ENABLE"
MLXCONFIG_CQE = "CQE_COMPRESSION"
MLXCONFIG_SETTINGS = (
    MLXCONFIG_CLOCK, MLXCONFIG_SCHEDULER, MLXCONFIG_FLEX, MLXCONFIG_PROFILE, MLXCONFIG_CQE,
)


@dataclass
class PciDevice:
    bdf: str
    class_code: int
    vendor_id: str
    class_name: str
    description: str
    kind: str
    numa_node: int
    root: str
    parent_bdf: str
    link_speed: str = ""
    link_width: str = ""
    max_link_speed: str = ""
    max_link_width: str = ""
    path_chain: list = field(default_factory=list)
    label: str = ""
    net_names: list = field(default_factory=list)
    rdma_names: list = field(default_factory=list)
    block_names: list = field(default_factory=list)
    notes: list = field(default_factory=list)


@dataclass
class SchematicNode:
    key: str
    lines: list
    kind: str
    depth: int
    link_label: str = ""
    children: list = field(default_factory=list)
    render_lines: list = field(default_factory=list)
    x: int = 0
    y: int = 0
    width: int = 0
    height: int = 0


def setup_logging():
    """
    Configures the logging settings.
    """
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s - %(levelname)s - %(message)s",
        datefmt="%Y-%m-%d %H:%M:%S",
    )


def parse_args():
    """
    Parses command-line arguments.
    """
    parser = argparse.ArgumentParser(
        description="Check and interactively tune system settings for DAQIRI performance",
        epilog=(
            "Examples:\n"
            f"  python {sys.argv[0]} --check cpu-freq    # Check CPU frequency governor\n"
            f"  python {sys.argv[0]} --check mrrs        # Check MRRS settings for NVIDIA NICs\n"
            f"  python {sys.argv[0]} --check mps         # Check max payload size settings\n"
            f"  python {sys.argv[0]} --check schematic   # Write PCIe topology image\n"
            f"  python {sys.argv[0]} --check schematic --schematic-output topo.svg\n"
            f"  sudo python {sys.argv[0]} --set all      # Review available runtime fixes\n\n"
        ),
        formatter_class=argparse.RawTextHelpFormatter,
    )

    group = parser.add_mutually_exclusive_group(required=True)

    group.add_argument(
        "--check",
        choices=[
            "all",
            "gpudirect",
            "peermem",
            "cpu-freq",
            "mrrs",
            "mps",
            "hugepages",
            "numa",
            "gpu-clocks",
            "mlxconfig",
            "bar1-size",
            "topo",
            "schematic",
            "cmdline",
            "irq-affinity",
            "mtu",
            "pause",
        ],
        help=(
            "Specify the property to check:\n"
            "  all        - Perform all checks\n"
            "  gpudirect  - Check if NVIDIA GPUs support GPUDirect.\n"
            "  peermem    - Check if the nvidia-peermem module is loaded.\n"
            "  cpu-freq   - Check if the CPU frequency governor is set to 'performance'.\n"
            "  mrrs       - Check if the Maximum Read Request Size (MRRS) of NVIDIA NICs is set to 4096.\n"
            "  mps        - Check if the Maximum Payload Size is set to the NIC's hardware maximum.\n"
            "  hugepages  - Check if hugepages are enabled\n"
            "  numa       - Check for libnuma (optional; enables NUMA-aware pool/ring placement).\n"
            "  gpu-clocks - Check GPU clocks\n"
            "  mlxconfig  - Check active and next-boot NVIDIA NIC firmware settings\n"
            "  bar1-size  - Check the BAR1 size of the GPU\n"
            "  topo       - Check the GPU and NIC topology\n"
            "  schematic  - Write a PCIe topology image with link speed labels\n"
            "  cmdline    - Check the kernel boot parameters\n"
            "  irq-affinity - Check which CPUs handle NVIDIA NIC interrupts\n"
            "  mtu        - Check MTU of each NVIDIA interface\n"
            "  pause      - Check 802.3x pause (flow control), which silently caps line rate.\n"
        ),
    )

    group.add_argument(
        "--set",
        choices=["all", "cpu-freq", "mrrs", "hugepages", "gpu-clocks", "mtu", "pause", "mlxconfig",
                 "irq-affinity"],
        help=(
            "Apply fixes as root. Review changes interactively or approve them with --yes.\n"
            "  all        - Review runtime fixes\n"
            "  cpu-freq   - Set supported CPU policies to the performance governor\n"
            "  mrrs       - Set NVIDIA NIC MRRS to 4096 bytes\n"
            "  hugepages  - Increase the hugepage pool of the selected page size\n"
            "  gpu-clocks - Lock supported NVIDIA GPU clocks to their reported maxima\n"
            "  mtu        - Increase MTU for NVIDIA interfaces with standard-sized frames\n"
            "  pause      - Disable 802.3x pause on selected lossy raw-Ethernet links\n"
            "  mlxconfig  - Review firmware changes for all detected NVIDIA NICs or selected BDFs\n"
            "  irq-affinity - Move writable NVIDIA NIC interrupts off polling CPUs"
        ),
    )
    group.add_argument(
        "--plan", choices=["cpu-isolation"], help="Print kernel boot arguments for the selected polling CPUs.",
    )
    parser.add_argument(
        "--yes", action="store_true", help="Approve all proposed changes for the selected --set operation.",
    )
    parser.add_argument(
        "--hugepage-size-kib", type=int, metavar="KIB",
        help="Hugepage size in KiB for --set hugepages or --set all.",
    )
    parser.add_argument(
        "--hugepage-count", type=int, metavar="COUNT",
        help="Minimum total pages to allocate for the selected hugepage size.",
    )
    parser.add_argument("--mtu", type=int, metavar="BYTES", help="Target MTU for --set mtu or --set all.")
    parser.add_argument(
        "--cpus", metavar="LIST",
        help="Polling CPU list (e.g. 8-11,16) for --plan cpu-isolation or IRQ affinity operations.",
    )
    parser.add_argument(
        "--boot-config", type=Path, metavar="PATH",
        help="Select a saved kernel command-line source for --check cmdline or --plan cpu-isolation.",
    )
    parser.add_argument(
        "--pci", action="append", default=[], metavar="BDF",
        help="Limit mlxconfig or IRQ affinity operations to a NIC physical function (repeatable).",
    )
    parser.add_argument(
        "--schematic-output",
        default="pcie_schematic.png",
        help=(
            "Output path for --check schematic. Supported extensions are .png and .svg "
            "(default: pcie_schematic.png)."
        ),
    )

    # Check if no arguments are provided
    if len(sys.argv) == 1:
        parser.print_help()
        sys.exit(1)

    args = parser.parse_args()
    if args.yes and args.set is None:
        parser.error("--yes requires --set")
    if args.hugepage_size_kib is not None or args.hugepage_count is not None:
        if args.set not in ("hugepages", "all"):
            parser.error("--hugepage-size-kib and --hugepage-count require --set hugepages or --set all")
        if any(value is not None and value <= 0 for value in (args.hugepage_size_kib, args.hugepage_count)):
            parser.error("hugepage size and count must be positive")
    if args.mtu is not None:
        if args.set not in ("mtu", "all"):
            parser.error("--mtu requires --set mtu or --set all")
        if args.mtu <= STANDARD_MTU_LIMIT:
            parser.error(f"--mtu must be greater than {STANDARD_MTU_LIMIT}")
    if args.yes:
        if args.set in ("hugepages", "all") and (args.hugepage_size_kib is None or args.hugepage_count is None):
            parser.error("--yes with --set hugepages or --set all requires --hugepage-size-kib and --hugepage-count")
        if args.set in ("mtu", "all") and args.mtu is None:
            parser.error("--yes with --set mtu or --set all requires --mtu")
        if args.set == "irq-affinity" and args.cpus is None:
            parser.error("--yes with --set irq-affinity requires --cpus")
    if args.pci:
        if not {"mlxconfig", "irq-affinity"}.intersection((args.check, args.set)):
            parser.error("--pci requires an mlxconfig or IRQ affinity operation")
        if any(not PCI_BDF_RE.fullmatch(address) for address in args.pci):
            parser.error("--pci requires a full PCI address such as 0000:01:00.0")
    if args.cpus is not None and not (args.plan or "irq-affinity" in (args.check, args.set)):
        parser.error("--cpus requires --plan cpu-isolation or an IRQ affinity operation")
    if args.boot_config is not None and not (args.plan or args.check in ("cmdline", "all")):
        parser.error("--boot-config requires --check cmdline, --check all, or --plan cpu-isolation")
    return args


@functools.lru_cache(maxsize=1)
def is_any_integrated_gpu():
    """
    Returns True if any visible CUDA device reports CU_DEVICE_ATTRIBUTE_INTEGRATED == 1.
    Integrated GPUs (e.g. NVIDIA GB10 / DGX Spark) share memory with the CPU and
    several discrete-GPU tuning checks (peermem, GPUDirect-RDMA-supported,
    PIX/PXB topology, BAR1 size) do not apply to them.
    """
    try:
        libcuda = CDLL("libcuda.so")
        if libcuda.cuInit(0) != 0:
            return False
        cuDevAttrIntegrated = 18  # CU_DEVICE_ATTRIBUTE_INTEGRATED
        count = c_int()
        libcuda.cuDeviceGetCount(byref(count))
        for i in range(count.value):
            dev = c_int()
            libcuda.cuDeviceGet(byref(dev), i)
            flag = c_int()
            libcuda.cuDeviceGetAttribute(byref(flag), cuDevAttrIntegrated, dev)
            if flag.value == 1:
                return True
    except Exception:
        pass
    return False


def _dmabuf_gpu_path_available():
    """
    Returns True if the kernel exposes the dma-buf path that recent NVIDIA drivers
    use for GPUDirect in place of nvidia-peermem. The patched DPDK shipped with
    this repo (dpdk_patches/dmabuf.patch) takes this path on platforms that
    expose it, which is why peermem is not required there.
    """
    return os.path.exists("/dev/dma_heap/system")


def check_peermem_kernel():
    """
    Check if the nvidia-peermem module for GPUDirect is loaded in the kernel.

    Returns:
        bool: True if nvidia-peermem is loaded, False otherwise
    """
    try:
        # Also check for nvidia_peermem (with underscore)
        result = subprocess.run(
            ["lsmod | grep peermem"], shell=True, capture_output=True, text=True
        )

        if bool(result.stdout.strip()):
            logging.info("nvidia-peermem module is loaded.")
        elif is_any_integrated_gpu():
            logging.info(
                "nvidia-peermem module is not loaded, but the platform has an integrated GPU "
                "(e.g. GB10 / DGX Spark) where peermem does not apply. Use kind: host_pinned "
                "in the daqiri YAML for GPUDirect on this platform."
            )
        elif _dmabuf_gpu_path_available():
            logging.info(
                "nvidia-peermem module is not loaded, but /dev/dma_heap/system is "
                "available. The patched DPDK shipped with this repo "
                "(dpdk_patches/dmabuf.patch) takes the dma-buf GPUDirect path on "
                "platforms that expose it and does not need peermem. If you are "
                "building DAQIRI against stock DPDK, load nvidia-peermem."
            )
        else:
            logging.warning("nvidia-peermem module is not loaded. GPUDirect may not work.")

    except Exception as e:
        print(f"Error checking for nvidia-peermem module: {e}")
        return False


def check_gpudirect_support():
    """
    Checks if NVIDIA GPUs have access to GPUDirect.
    """
    # Load CUDA Runtime API
    libcuda = CDLL("libcuda.so")

    cudaDevAttrGPUDirectRDMASupported = 116
    cuDevAttrIntegrated = 18

    result = libcuda.cuInit(0)
    if result != 0:
        logging.error(f"CUDA initialization failed with error code: {result}")
        return
    count = c_int()
    libcuda.cuDeviceGetCount(byref(count))

    for i in range(count.value):
        device = c_int()
        libcuda.cuDeviceGet(byref(device), i)

        name = create_string_buffer(100)
        libcuda.cuDeviceGetName(name, 100, device)

        supported = c_int()
        libcuda.cuDeviceGetAttribute(byref(supported), cudaDevAttrGPUDirectRDMASupported, device)

        integrated = c_int()
        libcuda.cuDeviceGetAttribute(byref(integrated), cuDevAttrIntegrated, device)

        if bool(supported.value):
            logging.info(f"GPU {i}: {name.value.decode()} has GPUDirect support.")
        elif bool(integrated.value):
            logging.info(
                f"GPU {i}: {name.value.decode()} is integrated (unified memory). "
                "GPUDirect-RDMA-supported reported as 0 is expected on this platform; "
                "use kind: host_pinned in the daqiri YAML."
            )
        else:
            logging.warning(f"GPU {i}: {name.value.decode()} does not have GPUDirect support.")


@functools.lru_cache(maxsize=1)
def get_nic_info():
    """
    Parses the output of `ibdev2netdev -v` to extract and return a list of tuples,
    where each tuple contains the interface name and its PCIe address.

    Cached with lru_cache so --check all (which calls this from check_mrrs,
    check_max_payload_size, check_mtu_size, and check_pause_frames) only invokes
    ibdev2netdev once and only emits the "ibdev2netdev not found" warning once
    per run.

    Returns a list of (interface name, PCI address) pairs, or None if discovery failed.
    """
    try:
        # Run ibdev2netdev -v to get detailed information about Mellanox devices
        result = subprocess.run(["ibdev2netdev", "-v"], capture_output=True, text=True, check=True)

        # Parse the output to extract interface names and PCIe addresses
        vals = []
        for line in result.stdout.splitlines():
            match = re.match(r"([\S\:\.]+) .*==>\s+(\S+)", line)
            if match:
                pcie_address = match.group(1)
                interface_name = match.group(2)
                vals.append((interface_name, pcie_address))

        return vals

    except FileNotFoundError:
        logging.warning(
            "The ibdev2netdev command is not found (ships in mlnx-tools, from the NVIDIA "
            "DOCA-Host APT repository). Skipping NIC-dependent checks (mrrs, mps, mtu, pause)."
        )
        return None
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while executing ibdev2netdev: {(e.stderr or '').strip() or e}")
        return None
    except (OSError, ValueError) as e:
        logging.error(f"Could not read NIC discovery results: {e}")
        return None


def parse_cpu_list(value, maximum=None):
    """Parse Linux CPU lists, including boot-time grouped ranges and N/all."""
    cpus = set()
    if not value:
        return cpus
    if maximum is not None:
        value = value.lower().replace("all", f"0-{maximum}").replace("n", str(maximum))
    for part in value.split(","):
        match = re.fullmatch(r"([0-9]+)(?:-([0-9]+)(?::([0-9]+)/([0-9]+))?)?", part)
        if not match:
            raise ValueError(f"Invalid CPU list {value!r}.")
        first, last, used, step = match.groups()
        start, end = int(first), int(last or first)
        count, stride = int(used or "1"), int(step or "1")
        if end < start or (maximum is not None and end > maximum) or not 0 < count <= stride:
            raise ValueError(f"Invalid CPU range {part!r}.")
        for group in range(start, end + 1, stride):
            cpus.update(range(group, min(end + 1, group + count)))
    return cpus


def format_cpu_list(cpus):
    ranges = []
    for cpu in sorted(cpus):
        if ranges and cpu == ranges[-1][1] + 1:
            ranges[-1][1] = cpu
        else:
            ranges.append([cpu, cpu])
    return ",".join(str(first) if first == last else f"{first}-{last}" for first, last in ranges)


def get_online_cpus():
    return sorted(parse_cpu_list((CPU_SYSFS / "online").read_text().strip()))


def cpu_governor_path(cpu):
    return CPU_SYSFS / f"cpu{cpu}" / "cpufreq" / "scaling_governor"


def check_cpu_governor():
    """
    Checks if the CPU frequency governor is set to 'performance' for all online CPUs.
    Aggregates results by governor value and logs one summary line per distinct
    governor (e.g. 256/256 online CPUs set to 'performance'), plus separate counts
    for CPUs whose scaling_governor file is missing or unreadable.
    """
    try:
        online_cpus = get_online_cpus()
    except (OSError, ValueError) as e:
        logging.error(f"Could not determine online CPUs: {e}")
        sys.exit(1)
    total = len(online_cpus)

    by_governor = defaultdict(list)
    missing = []
    permission_denied = []

    for cpu in online_cpus:
        try:
            by_governor[cpu_governor_path(cpu).read_text().strip()].append(cpu)
        except FileNotFoundError:
            missing.append(cpu)
        except PermissionError:
            permission_denied.append(cpu)

    for governor, cpus in sorted(by_governor.items()):
        if governor == "performance":
            logging.info(
                f"CPU governor: {len(cpus)}/{total} online CPUs set to 'performance'."
            )
        else:
            logging.warning(
                f"CPU governor: {len(cpus)}/{total} online CPUs set to '{governor}', "
                "expected 'performance'."
            )

    if missing:
        logging.error(
            f"CPU governor: scaling_governor file not found on {len(missing)}/{total} "
            "online CPUs. The cpufreq driver may not be loaded (e.g. amd-pstate, "
            "intel_pstate, or cppc_cpufreq). Performance scaling cannot be checked."
        )
    if permission_denied:
        logging.error(
            f"CPU governor: permission denied reading scaling_governor on "
            f"{len(permission_denied)}/{total} online CPUs. Run as root."
        )


def read_mrrs(pci_address):
    # Device Control is eight bytes into the PCI Express capability, whose
    # absolute offset is device-dependent. The MRRS field occupies bits 14:12.
    register = int(tuning_command("setpci", "-s", pci_address, PCIE_DEVICE_CONTROL_REGISTER), 16)
    return 128 << ((register & PCIE_MRRS_MASK) >> 12)


def check_mrrs():
    """
    Checks if the Maximum Read Request Size (MRRS) of NVIDIA Ethernet controllers
    is set to 4096.
    """
    try:
        nic_info = get_nic_info()
        if nic_info is None:
            return
        for intf in nic_info:
            name = intf[0]
            pci_address = intf[1]

            mrrs_value = read_mrrs(pci_address)
            if mrrs_value == 4096:
                logging.info(f"{name}/{pci_address}: MRRS is correctly set to 4096.")
            else:
                logging.warning(
                    f"{name}/{pci_address}: MRRS is set to {mrrs_value}, not 4096."
                )

    except FileNotFoundError:
        logging.error("The required tools (lspci or setpci) are not available on this system.")
        sys.exit(1)
    except (subprocess.CalledProcessError, ValueError) as e:
        logging.error(f"Error while checking MRRS: {e}")
        sys.exit(1)


def check_max_payload_size():
    """
    Checks the Maximum Payload Size (MPS) of NVIDIA Ethernet controllers.
    Reads the hardware-maximum MPS from DevCap and warns if the DevCtl value is less than that.
    If DevCap cannot be parsed, warns with the current MPS value for manual inspection.
    """
    try:
        nic_info = get_nic_info()
        if nic_info is None:
            return
        for intf in nic_info:
            name = intf[0]
            pci_address = intf[1]

            # Query detailed device information using lspci -vv
            mps_result = subprocess.run(
                ["lspci", "-vv", "-s", pci_address], capture_output=True, text=True, check=True
            )

            lines = mps_result.stdout.splitlines()

            # Parse hardware-maximum MPS from DevCap (appears on the same line)
            devcap_max = None
            for line in lines:
                if "DevCap:" in line and "MaxPayload" in line:
                    try:
                        devcap_max = int(line.split("MaxPayload")[1].split("bytes")[0].strip())
                    except (ValueError, IndexError):
                        pass
                    break

            # Parse current MPS from the DevCtl section
            devctl_found = False
            for i, line in enumerate(lines):
                if "DevCtl:" in line:
                    devctl_found = True
                    base_indent = len(line) - len(line.lstrip())
                    for j in range(i + 1, len(lines)):
                        current_indent = len(lines[j]) - len(lines[j].lstrip())
                        if current_indent <= base_indent:
                            break
                        if "MaxPayload" in lines[j]:
                            payload_info = lines[j].strip()
                            try:
                                current_mps = int(
                                    payload_info.split("MaxPayload")[1].split("bytes")[0].strip()
                                )
                            except (ValueError, IndexError):
                                logging.error(
                                    f"{name}/{pci_address}: Could not parse MaxPayload value under DevCtl."
                                )
                                break
                            if devcap_max is None:
                                logging.warning(
                                    f"{name}/{pci_address}: Could not determine hardware-maximum MPS from DevCap."
                                    f" Current MPS is {current_mps} bytes — verify this is optimal for your system."
                                )
                            elif current_mps < devcap_max:
                                logging.warning(
                                    f"{name}/{pci_address}: PCIe Max Payload Size is {current_mps} bytes,"
                                    f" but the NIC supports up to {devcap_max} bytes."
                                )
                            else:
                                logging.info(
                                    f"{name}/{pci_address}: PCIe Max Payload Size is correctly set to {current_mps} bytes"
                                    f" (hardware maximum)."
                                )
                            break
                    else:
                        logging.error(
                            f"{name}/{pci_address}: Unable to find MaxPayload information under DevCtl."
                        )
                    break

            if not devctl_found:
                logging.error(f"{name}/{pci_address}: DevCtl section not found.")

    except FileNotFoundError:
        logging.error("The required tools (lspci) are not available on this system.")
        sys.exit(1)
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while checking Max Payload Size: {e}")
        sys.exit(1)


def hugepage_count_path(size_kib):
    return HUGEPAGE_SYSFS / f"hugepages-{size_kib}kB" / "nr_hugepages"


def read_hugepage_pools():
    pools = {}
    for path in HUGEPAGE_SYSFS.iterdir():
        match = re.fullmatch(r"hugepages-([1-9][0-9]*)kB", path.name)
        if match:
            size_kib = int(match.group(1))
            pools[size_kib] = int(hugepage_count_path(size_kib).read_text())
    return pools


def check_hugepages():
    """Reports allocated hugepage memory across all supported page sizes."""
    try:
        pools = read_hugepage_pools()
    except (OSError, ValueError) as e:
        logging.error(f"Could not read hugepage pools: {e}")
        return False
    for size_kib, count in sorted(pools.items()):
        logging.info(f"Hugepages of {size_kib} KiB: {count} allocated.")
    total_mib = sum(size * count for size, count in pools.items()) / 1024
    if total_mib >= MIN_HUGEPAGE_KIB / 1024:
        logging.info(f"Total allocated hugepage memory: {total_mib:g} MiB.")
        return True
    logging.warning(
        f"Total allocated hugepage memory: {total_mib:g} MiB, "
        f"below the {MIN_HUGEPAGE_KIB // 1024} MiB tuning target."
    )
    return False


def check_numa():
    """
    Checks for libnuma, which DAQIRI uses (optionally) to pin its lock-free
    rings and object pools -- and kind: HUGE memory regions -- to a specific
    NUMA node, matching the placement DPDK gets from rte_socket_id() /
    rte_malloc_socket(). libnuma is an optional build/runtime dependency: when it
    is missing, DAQIRI still works but those allocations follow the kernel's
    first-touch policy and may land off-node, costing memory bandwidth in some
    situations (most noticeably on multi-socket hosts and when the NIC/GPU and
    the polling cores sit on different NUMA nodes).
    """
    from ctypes.util import find_library

    # Count NUMA nodes; on a single-node system placement is moot.
    num_nodes = 0
    try:
        num_nodes = len(
            [n for n in os.listdir("/sys/devices/system/node") if re.fullmatch(r"node\d+", n)]
        )
    except FileNotFoundError:
        pass

    lib = find_library("numa")
    if lib:
        logging.info(
            f"libnuma available ({lib}); {num_nodes} NUMA node(s) detected. DAQIRI can pin "
            "its rings/pools and HUGE memory regions to the correct node."
        )
        return True

    if num_nodes <= 1:
        logging.info(
            "libnuma not found, but this host has a single NUMA node, so pool/ring "
            "placement is not a concern here."
        )
        return False

    logging.warning(
        f"libnuma not found and this host has {num_nodes} NUMA nodes. DAQIRI's rings, object "
        "pools, and kind: HUGE memory regions will use the kernel's first-touch placement "
        "instead of being pinned to a chosen node. This can cost memory bandwidth in some "
        "situations -- especially when the NIC/GPU and the polling cores are on different NUMA "
        "nodes. Install libnuma (e.g. 'apt-get install libnuma-dev') and rebuild to enable "
        "NUMA-aware allocation that matches DPDK."
    )
    return False


def check_nvidia_gpu_clocks():
    """Compare sampled GPU clocks with the reported maxima."""
    try:
        rows = query_gpu_fields("clocks.sm,clocks.max.sm,clocks.mem,clocks.max.mem")
        for idx, fields in enumerate(rows):
            sm, sm_max, memory, memory_max = (gpu_clock_mhz(field) for field in fields)
            for name, current, maximum, margin in (
                ("SM", sm, sm_max, 500),
                ("Memory", memory, memory_max, 1),
            ):
                if maximum is None:
                    logging.info(f"GPU {idx}: {name} clock maximum is unavailable.")
                elif current is None:
                    logging.warning(f"GPU {idx}: {name} clock is unavailable (maximum {maximum} MHz).")
                elif abs(current - maximum) > margin:
                    logging.warning(
                        f"GPU {idx}: {name} clock measured {current} MHz "
                        f"(reported maximum {maximum} MHz)."
                    )
                else:
                    logging.info(f"GPU {idx}: {name} clock measured {current} MHz.")

    except FileNotFoundError:
        logging.error("nvidia-smi command not found. Ensure NVIDIA drivers are installed.")
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while querying NVIDIA GPUs: {e}")
    except Exception as e:
        logging.error(f"An unexpected error occurred: {e}")


def _log_bar1_check(gpu_id, gpu_name, bar1_total):
    gpu_is_blackwell = "Blackwell Server Edition" in gpu_name
    if gpu_is_blackwell and bar1_total < BAR1_BLACKWELL_MIN_MIB:
        logging.warning(
            f"GPU {gpu_id} ({gpu_name}): BAR1 size is {bar1_total} MiB. "
            f"Expected at least {BAR1_BLACKWELL_MIN_MIB} MiB "
            f"({BAR1_BLACKWELL_MIN_MIB // 1024} GiB) with Resizable BAR fully "
            "enabled. Check the system BIOS for the Resizable BAR / Above 4G "
            "Decoding settings."
        )
    elif bar1_total > 1024:
        logging.info(f"GPU {gpu_id}: BAR1 size is {bar1_total} MiB.")
    else:
        logging.warning(
            f"GPU {gpu_id}: BAR1 size is {bar1_total} MiB. This may indicate an issue."
        )


def _query_gpu_bar1_rows():
    """
    One nvidia-smi call returning (pci_bus_id, name, bar1_mib) per GPU, or None if
    memory.bar1.total is unavailable in --query-gpu on this driver.
    """
    try:
        result = subprocess.run(
            [
                "nvidia-smi",
                "--query-gpu=pci.bus_id,name,memory.bar1.total",
                "--format=csv,noheader,nounits",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        return None

    rows = []
    for line in result.stdout.splitlines():
        parts = [part.strip() for part in line.split(",", 2)]
        if len(parts) != 3:
            continue

        bus_id, name, bar1_str = parts
        if bar1_str in ("", "[N/A]", "N/A", "-"):
            continue

        try:
            bar1_mib = int(float(bar1_str))
        except ValueError:
            continue

        rows.append((bus_id, name, bar1_mib))

    return rows or None


def check_bar1_size():
    """
    Checks the BAR1 size of all NVIDIA GPUs using nvidia-smi.
    Logs the BAR1 size for each GPU and ensures it is non-zero.
    """
    if is_any_integrated_gpu():
        logging.info(
            "BAR1 size check skipped: integrated GPU detected (unified memory). "
            "There is no resizable BAR1 to enlarge on platforms like GB10 / DGX Spark."
        )
        return
    # On RTX PRO 6000 Blackwell Server Edition (96 GB GDDR7) the generic
    # > 1024 MiB threshold passes trivially even with Resizable BAR disabled
    # (the card still exposes a multi-GiB BAR1 in some platform configs).
    # 32 GiB is the conservative "rebar is fully unlocked" floor: well below
    # the 96 GB card capacity but high enough that any platform exposing less
    # is almost certainly missing Resizable BAR / Above 4G Decoding in BIOS.
    # The threshold is applied per-GPU so heterogeneous boxes (e.g. RTX PRO
    # 6000 + H100) only get the Blackwell rule on the Blackwell card.
    try:
        bar1_rows = _query_gpu_bar1_rows()
        if bar1_rows is not None:
            for bus_id, name, bar1_total in bar1_rows:
                _log_bar1_check(bus_id, name, bar1_total)
            return

        gpu_info_by_bdf = get_nvidia_gpu_info_by_bdf()
        result = subprocess.run(
            ["nvidia-smi", "-q", "-d", "MEMORY"], capture_output=True, text=True, check=True
        )

        output = result.stdout.splitlines()
        current_gpu = None
        bar1_total = None

        for i, line in enumerate(output):
            line = line.strip()

            if line.startswith("GPU"):
                current_gpu = line.split()[1].strip(":")
                bar1_total = None
            elif "BAR1 Memory Usage" in line:
                continue
            elif "Total" in line and "BAR1" in output[i - 1]:
                bar1_total_str = line.split(":")[1].strip()
                if "MiB" in bar1_total_str:
                    bar1_total = int(bar1_total_str.split()[0])

            if current_gpu is not None and bar1_total is not None:
                gpu_bdf = normalize_pci_address(current_gpu) or current_gpu
                gpu_name = gpu_info_by_bdf.get(gpu_bdf, {}).get("name", "")
                _log_bar1_check(current_gpu, gpu_name, bar1_total)
                current_gpu = None

    except FileNotFoundError:
        logging.error("nvidia-smi command not found. Ensure NVIDIA drivers are installed.")
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while querying NVIDIA GPUs: {e}")
    except Exception as e:
        logging.error(f"An unexpected error occurred: {e}")


def read_text_file(path, default=""):
    """
    Reads a small text file and returns a stripped string. Missing sysfs/procfs
    entries are common on different platforms, so callers can provide a default.
    """
    try:
        with open(path, "r") as file:
            return file.read().strip()
    except (FileNotFoundError, PermissionError, OSError):
        return default


def normalize_pci_address(address):
    """
    Normalizes a PCI BDF to the Linux sysfs form, e.g. 0000:17:00.0.
    nvidia-smi can report an 8-hex-digit domain, so keep the low 16 bits.
    """
    match = PCI_BDF_RE.match(os.path.basename(address.strip()))
    if not match:
        return None

    domain, bus, device, function = match.groups()
    return f"{domain[-4:].lower()}:{bus.lower()}:{device.lower()}.{function}"


def pci_bdfs_from_path(path):
    """
    Extracts the PCI BDF chain from a sysfs path.
    """
    bdfs = []
    for part in os.path.realpath(path).split(os.sep):
        bdf = normalize_pci_address(part)
        if bdf is not None and (not bdfs or bdfs[-1] != bdf):
            bdfs.append(bdf)
    return bdfs


def pci_root_from_path(path):
    """
    Extracts the sysfs PCI root identifier, e.g. pci0000:00.
    """
    for part in os.path.realpath(path).split(os.sep):
        if PCI_ROOT_RE.match(part):
            return part.lower()
    return "pci????:??"


def class_name_for_code(class_code):
    """
    Returns a readable PCI class fallback when lspci is unavailable.
    """
    base = (class_code >> 16) & 0xFF
    subclass = (class_code >> 8) & 0xFF

    if base == 0x01 and subclass == 0x08:
        return "Non-Volatile memory controller"
    if base == 0x01:
        return "Mass storage controller"
    if base == 0x02:
        return "Network controller"
    if base == 0x03:
        return "Display controller"
    if base == 0x06 and subclass == 0x00:
        return "Host bridge"
    if base == 0x06 and subclass == 0x04:
        return "PCI bridge"
    return f"PCI class 0x{class_code:06x}"


def classify_pci_kind(class_code, vendor_id=""):
    """
    Classifies a PCI device into the kinds shown in the schematic.
    """
    base = (class_code >> 16) & 0xFF
    subclass = (class_code >> 8) & 0xFF

    if base == 0x03 and vendor_id.lower() == "0x10de":
        return "GPU"
    if base == 0x03:
        return "DISPLAY"
    if base == 0x02:
        return "NIC"
    if base == 0x01 and subclass == 0x08:
        return "NVME"
    if base == 0x01:
        return "DISK"
    if base == 0x06 and subclass == 0x00:
        return "HOST"
    if base == 0x06 and subclass == 0x04:
        return "BRIDGE"
    return "OTHER"


def get_lspci_descriptions():
    """
    Gets machine-readable lspci descriptions keyed by normalized BDF.
    """
    descriptions = {}
    try:
        result = subprocess.run(["lspci", "-Dmm"], capture_output=True, text=True, check=True)
    except (FileNotFoundError, subprocess.CalledProcessError):
        return descriptions

    for line in result.stdout.splitlines():
        try:
            parts = shlex.split(line)
        except ValueError:
            continue

        if len(parts) < 4:
            continue

        bdf = normalize_pci_address(parts[0])
        if bdf is None:
            continue

        class_name = parts[1]
        description = " ".join(part for part in parts[2:4] if part)
        descriptions[bdf] = (class_name, description)

    return descriptions


def get_lspci_link_info():
    """
    Gets PCIe link status/capability data keyed by normalized BDF.
    """
    link_info = {}
    try:
        result = subprocess.run(["lspci", "-Dvv"], capture_output=True, text=True, check=True)
    except (FileNotFoundError, subprocess.CalledProcessError):
        return link_info

    current_bdf = None
    for line in result.stdout.splitlines():
        header_match = re.match(r"^([0-9a-fA-F:.]+)\s+", line)
        if header_match:
            current_bdf = normalize_pci_address(header_match.group(1))
            if current_bdf is not None:
                link_info.setdefault(current_bdf, {})
            continue

        if current_bdf is None:
            continue

        stripped = line.strip()
        if stripped.startswith("LnkCap:"):
            speed, width = parse_lspci_link_line(stripped)
            if speed:
                link_info.setdefault(current_bdf, {})["max_speed"] = speed
            if width:
                link_info.setdefault(current_bdf, {})["max_width"] = width
        elif stripped.startswith("LnkSta:"):
            speed, width = parse_lspci_link_line(stripped)
            if speed:
                link_info.setdefault(current_bdf, {})["speed"] = speed
            if width:
                link_info.setdefault(current_bdf, {})["width"] = width

    return link_info


def parse_lspci_link_line(line):
    """
    Parses speed and width from an lspci LnkCap/LnkSta line.
    """
    speed = ""
    width = ""

    speed_match = re.search(r"Speed\s+([0-9.]+GT/s)", line)
    if speed_match:
        speed = speed_match.group(1)

    width_match = re.search(r"Width\s+x([0-9]+)", line)
    if width_match:
        width = f"x{width_match.group(1)}"

    return speed, width


def parse_pcie_speed_gtps(speed):
    match = re.search(r"([0-9.]+)\s*GT/s", speed or "")
    if not match:
        return None

    try:
        return float(match.group(1))
    except ValueError:
        return None


def parse_pcie_width(width):
    match = re.search(r"x([0-9]+)", width or "")
    if not match:
        return None

    try:
        return int(match.group(1))
    except ValueError:
        return None


def pcie_generation(speed):
    gtps = parse_pcie_speed_gtps(speed)
    if gtps is None:
        return ""

    generation_by_speed = {
        2.5: "Gen1",
        5.0: "Gen2",
        8.0: "Gen3",
        16.0: "Gen4",
        32.0: "Gen5",
        64.0: "Gen6",
    }
    closest = min(generation_by_speed, key=lambda candidate: abs(candidate - gtps))
    if abs(closest - gtps) < 0.2:
        return generation_by_speed[closest]
    return f"{gtps:g}GT/s"


def pcie_bandwidth_gb_per_sec(speed, width):
    gtps = parse_pcie_speed_gtps(speed)
    lanes = parse_pcie_width(width)
    if gtps is None or lanes is None:
        return None

    closest = min(
        PCIE_EFFECTIVE_GB_PER_SEC_PER_LANE,
        key=lambda candidate: abs(candidate - gtps),
    )
    if abs(closest - gtps) >= 0.2:
        return None

    return PCIE_EFFECTIVE_GB_PER_SEC_PER_LANE[closest] * lanes


def format_pcie_link_label(device):
    """
    Formats the upstream link from a device's parent bridge to the device.
    """
    speed = device.max_link_speed or device.link_speed
    width = device.max_link_width or device.link_width
    if not speed or not width:
        return "link unknown"

    generation = pcie_generation(speed)
    bandwidth = pcie_bandwidth_gb_per_sec(speed, width)
    label = f"{generation} {width}"
    if bandwidth is not None:
        label += f"\n{bandwidth:.1f} GB/s"

    if (
        device.link_speed
        and device.link_width
        and (device.link_speed != speed or device.link_width != width)
    ):
        current_generation = pcie_generation(device.link_speed)
        label += f"\ncurrent {current_generation} {device.link_width}"

    return label


@functools.lru_cache(maxsize=1)
def get_nvidia_gpu_info_by_bdf():
    """
    Gets nvidia-smi GPU labels and names keyed by normalized BDF.

    Cached so --check all (bar1-size fallback, schematic/topo collection) reuses
    one nvidia-smi query per process.
    """
    gpus = {}
    try:
        result = subprocess.run(
            [
                "nvidia-smi",
                "--query-gpu=index,pci.bus_id,name",
                "--format=csv,noheader",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        return gpus

    for line in result.stdout.splitlines():
        parts = [part.strip() for part in line.split(",", 2)]
        if len(parts) != 3:
            continue

        index, bus_id, name = parts
        bdf = normalize_pci_address(bus_id)
        if bdf is None:
            continue

        gpus[bdf] = {"label": f"GPU{index}", "name": name}

    return gpus


def collect_names_by_pci_bdf(sysfs_dir, skip_names=None):
    """
    Maps sysfs objects such as netdevs, RDMA devices, or block devices to PCI BDFs.
    """
    names_by_bdf = defaultdict(list)
    skip_names = set(skip_names or [])

    if not os.path.isdir(sysfs_dir):
        return names_by_bdf

    for name in sorted(os.listdir(sysfs_dir)):
        if name in skip_names:
            continue

        path = os.path.join(sysfs_dir, name)
        chain = pci_bdfs_from_path(path)
        if chain:
            names_by_bdf[chain[-1]].append(name)

    return names_by_bdf


def collect_cpu_nodes():
    """
    Reads NUMA CPU node cpulists from sysfs.
    """
    nodes = {}
    node_dir = "/sys/devices/system/node"

    if os.path.isdir(node_dir):
        for name in sorted(os.listdir(node_dir)):
            if not name.startswith("node") or not name[4:].isdigit():
                continue

            node_id = int(name[4:])
            cpulist = read_text_file(os.path.join(node_dir, name, "cpulist"), "unknown")
            nodes[node_id] = cpulist or "unknown"

    if not nodes:
        nodes[0] = read_text_file("/sys/devices/system/cpu/online", "unknown") or "unknown"

    return nodes


def next_unused_label(prefix, used_labels):
    """
    Returns the next prefixN label not already in use.
    """
    index = 0
    while f"{prefix}{index}" in used_labels:
        index += 1

    label = f"{prefix}{index}"
    used_labels.add(label)
    return label


def assign_topology_labels(devices, gpu_info_by_bdf):
    """
    Assigns readable labels to GPUs, NICs, and storage endpoints.
    """
    used_gpu_labels = set()
    for bdf, gpu_info in gpu_info_by_bdf.items():
        if bdf not in devices or devices[bdf].kind != "GPU":
            continue

        devices[bdf].label = gpu_info["label"]
        used_gpu_labels.add(gpu_info["label"])
        if gpu_info.get("name"):
            devices[bdf].description = gpu_info["name"]

    for device in sorted(
        [device for device in devices.values() if device.kind == "GPU"],
        key=lambda item: item.bdf,
    ):
        if not device.label:
            device.label = next_unused_label("GPU", used_gpu_labels)

    used_nic_labels = set()
    for device in sorted(
        [device for device in devices.values() if device.kind == "NIC"],
        key=lambda item: item.bdf,
    ):
        if device.net_names:
            label = device.net_names[0]
        elif device.rdma_names:
            label = device.rdma_names[0]
        else:
            device.label = next_unused_label("NIC", used_nic_labels)
            continue

        if label in used_nic_labels:
            label = f"{label}/{device.bdf}"
        device.label = label
        used_nic_labels.add(label)

    for prefix, kind in [("NVME", "NVME"), ("DISK", "DISK")]:
        used_labels = set()
        for device in sorted(
            [device for device in devices.values() if device.kind == kind],
            key=lambda item: item.bdf,
        ):
            device.label = next_unused_label(prefix, used_labels)


def collect_pci_devices():
    """
    Collects PCI devices from sysfs and annotates them with useful endpoint aliases.
    """
    devices = {}
    if not os.path.isdir(PCI_SYSFS_DEVICES):
        return devices

    lspci_descriptions = get_lspci_descriptions()
    lspci_link_info = get_lspci_link_info()
    gpu_info_by_bdf = get_nvidia_gpu_info_by_bdf()
    net_names_by_bdf = collect_names_by_pci_bdf("/sys/class/net", skip_names={"lo"})
    rdma_names_by_bdf = collect_names_by_pci_bdf("/sys/class/infiniband")
    block_names_by_bdf = collect_names_by_pci_bdf(
        "/sys/block",
        skip_names={"loop0", "loop1", "loop2", "loop3", "loop4", "loop5", "loop6", "loop7"},
    )

    for entry in sorted(os.listdir(PCI_SYSFS_DEVICES)):
        bdf = normalize_pci_address(entry)
        if bdf is None:
            continue

        device_path = os.path.join(PCI_SYSFS_DEVICES, entry)
        class_text = read_text_file(os.path.join(device_path, "class"), "0x000000")
        try:
            class_code = int(class_text, 16)
        except ValueError:
            class_code = 0

        class_name, description = lspci_descriptions.get(
            bdf, (class_name_for_code(class_code), "")
        )
        vendor_id = read_text_file(os.path.join(device_path, "vendor"), "").lower()
        path_chain = pci_bdfs_from_path(device_path)
        parent_bdf = path_chain[-2] if len(path_chain) >= 2 else ""
        numa_text = read_text_file(os.path.join(device_path, "numa_node"), "-1")
        try:
            numa_node = int(numa_text)
        except ValueError:
            numa_node = -1
        link_info = lspci_link_info.get(bdf, {})

        devices[bdf] = PciDevice(
            bdf=bdf,
            class_code=class_code,
            vendor_id=vendor_id,
            class_name=class_name,
            description=description,
            kind=classify_pci_kind(class_code, vendor_id),
            numa_node=numa_node,
            root=pci_root_from_path(device_path),
            parent_bdf=parent_bdf,
            link_speed=link_info.get("speed", ""),
            link_width=link_info.get("width", ""),
            max_link_speed=link_info.get("max_speed", ""),
            max_link_width=link_info.get("max_width", ""),
            path_chain=path_chain,
            net_names=net_names_by_bdf.get(bdf, []),
            rdma_names=rdma_names_by_bdf.get(bdf, []),
            block_names=block_names_by_bdf.get(bdf, []),
        )

    assign_topology_labels(devices, gpu_info_by_bdf)
    return devices


def topology_endpoint_devices(devices):
    """
    Returns the endpoint devices shown in the schematic.
    """
    return sorted(
        [
            device
            for device in devices.values()
            if device.kind in {"GPU", "NIC", "NVME"}
            or (device.kind == "DISK" and device.block_names)
        ],
        key=lambda item: (item.kind, item.bdf),
    )


def infer_root_numa_nodes(devices, cpu_nodes=None):
    """
    Infers each PCI root's NUMA node from child devices.
    """
    root_numa_nodes = {}
    cpu_nodes = cpu_nodes or {}
    fallback_numa_node = next(iter(cpu_nodes.keys())) if len(cpu_nodes) == 1 else -1
    roots = sorted({device.root for device in devices.values()})

    for root in roots:
        candidates = [
            device.numa_node
            for device in devices.values()
            if device.root == root and device.numa_node >= 0
        ]
        if candidates:
            root_numa_nodes[root] = Counter(candidates).most_common(1)[0][0]
        else:
            root_numa_nodes[root] = fallback_numa_node

    return root_numa_nodes


def included_topology_bdfs(devices, endpoints):
    """
    Includes each endpoint and its PCI bridge ancestry.
    """
    included = set()
    for endpoint in endpoints:
        for bdf in endpoint.path_chain:
            if bdf in devices:
                included.add(bdf)
    return included


def common_prefix_length(left, right):
    """
    Counts matching items at the start of two lists.
    """
    count = 0
    for left_item, right_item in zip(left, right):
        if left_item != right_item:
            break
        count += 1
    return count


def common_pci_ancestor(left, right):
    """
    Returns the deepest common PCI BDF in two endpoint paths.
    """
    shared_depth = common_prefix_length(left.path_chain, right.path_chain)
    if shared_depth <= 0:
        return ""
    return left.path_chain[shared_depth - 1]


def classify_topology_connection(left, right, devices, root_numa_nodes):
    """
    Classifies two PCI endpoints using nvidia-smi topo -m nomenclature.
    """
    if left.bdf == right.bdf:
        return "X"

    if left.root == right.root:
        shared_depth = common_prefix_length(left.path_chain, right.path_chain)
        if shared_depth > 0:
            common_bdf = common_pci_ancestor(left, right)
            common_device = devices.get(common_bdf)
            if shared_depth == 1 and common_device is not None and common_device.kind == "HOST":
                return "PHB"
            hops_below_common_bridge = (
                len(left.path_chain) - shared_depth + len(right.path_chain) - shared_depth
            )
            return "PIX" if hops_below_common_bridge <= 2 else "PXB"
        return "PHB"

    left_numa = left.numa_node if left.numa_node >= 0 else root_numa_nodes.get(left.root, -1)
    right_numa = right.numa_node if right.numa_node >= 0 else root_numa_nodes.get(right.root, -1)

    if left_numa >= 0 and left_numa == right_numa:
        return "NODE"
    return "SYS"


def connection_description(connection_type):
    """
    Describes the nvidia-smi topo -m connection class.
    """
    return {
        "X": "same device",
        "PIX": "traverses at most one PCIe bridge",
        "PXB": "traverses multiple PCIe bridges without crossing a host bridge",
        "PHB": "crosses a PCIe host bridge",
        "NODE": "crosses PCIe host bridges within one NUMA node",
        "SYS": "crosses NUMA nodes or CPU sockets",
    }.get(connection_type, "unknown topology class")


def render_topology_connection_summary(devices, root_numa_nodes):
    """
    Renders optimal and suboptimal GPU-to-I/O connection lines.
    """
    gpus = sorted(
        [device for device in devices.values() if device.kind == "GPU"],
        key=lambda item: item.label,
    )
    io_devices = sorted(
        [
            device
            for device in devices.values()
            if device.kind in {"NIC", "NVME"}
            or (device.kind == "DISK" and device.block_names)
        ],
        key=lambda item: (item.kind, item.label),
    )

    lines = [
        "",
        "Topology connection classes:",
        "  PIX  " + connection_description("PIX"),
        "  PXB  " + connection_description("PXB"),
        "  PHB  " + connection_description("PHB"),
        "  NODE " + connection_description("NODE"),
        "  SYS  " + connection_description("SYS"),
        "",
    ]

    if not gpus:
        lines.append("No GPUs were found for GPU-to-I/O connection classification.")
        return lines
    if not io_devices:
        lines.append("No NICs, NVMe devices, or PCIe disks were found for classification.")
        return lines

    optimal = []
    suboptimal = []
    for gpu in gpus:
        for io_device in io_devices:
            connection_type = classify_topology_connection(
                gpu, io_device, devices, root_numa_nodes
            )
            line = (
                f"  {gpu.label} <-> {io_device.label}: {connection_type} - "
                f"{connection_description(connection_type)} "
                f"({gpu.bdf} <-> {io_device.bdf})"
            )
            if connection_type in OPTIMAL_TOPOLOGY_CONNECTIONS:
                optimal.append(line)
            else:
                suboptimal.append(line)

    lines.append("Optimal connections (PIX/PXB):")
    if optimal:
        lines.extend(optimal)
    else:
        lines.append("  None found.")

    lines.append("")
    lines.append("Suboptimal connections (PHB/NODE/SYS):")
    if suboptimal:
        lines.extend(suboptimal)
    else:
        lines.append("  None found.")

    return lines


def annotate_optimal_peer_fabrics(devices, root_numa_nodes):
    """
    Marks shared PCIe switch/bridge ancestors for optimal GPU-to-I/O peer paths.
    """
    for device in devices.values():
        device.notes = []

    gpus = sorted(
        [device for device in devices.values() if device.kind == "GPU"],
        key=lambda item: item.label,
    )
    io_devices = sorted(
        [
            device
            for device in devices.values()
            if device.kind in {"NIC", "NVME"}
            or (device.kind == "DISK" and device.block_names)
        ],
        key=lambda item: (item.kind, item.label),
    )

    peer_fabrics = defaultdict(lambda: defaultdict(lambda: defaultdict(list)))
    for gpu in gpus:
        for io_device in io_devices:
            connection_type = classify_topology_connection(
                gpu, io_device, devices, root_numa_nodes
            )
            if connection_type not in OPTIMAL_TOPOLOGY_CONNECTIONS:
                continue

            common_bdf = common_pci_ancestor(gpu, io_device)
            if common_bdf not in devices:
                continue

            peer_fabrics[common_bdf][gpu.label][connection_type].append(io_device.label)

    for common_bdf, gpu_map in peer_fabrics.items():
        device = devices[common_bdf]
        if device.kind not in {"BRIDGE", "HOST"}:
            continue

        for gpu_label, connection_map in sorted(gpu_map.items()):
            for connection_type, io_labels in sorted(connection_map.items()):
                device.notes.append(
                    f"{connection_type} peer fabric: {gpu_label} <-> {','.join(sorted(io_labels))}"
                )


def device_schematic_lines(device):
    """
    Returns compact box text for one PCI device.
    """
    if device.kind == "GPU":
        first_line = f"{device.label} GPU"
    elif device.kind == "NIC":
        first_line = f"{device.label} NIC"
    elif device.kind == "NVME":
        first_line = f"{device.label} NVMe"
    elif device.kind == "DISK":
        first_line = f"{device.label} Disk"
    elif device.kind == "BRIDGE":
        if "ConnectX" in device.description:
            first_line = "ConnectX PCIe Switch"
        elif "Switch" in device.description:
            first_line = "PCIe Switch"
        else:
            first_line = "PCIe Bridge / Root Port"
    elif device.kind == "HOST":
        first_line = "Host Bridge"
    else:
        first_line = device.class_name

    lines = [first_line, device.bdf]
    if device.description:
        lines.append(device.description)

    aliases = []
    if device.net_names:
        net_aliases = [name for name in device.net_names if name != device.label]
        if net_aliases:
            aliases.append("net " + ",".join(net_aliases))
    if device.rdma_names:
        aliases.append("rdma " + ",".join(device.rdma_names))
    if device.block_names:
        aliases.append("block " + ",".join(device.block_names))
    if aliases:
        lines.append("; ".join(aliases))
    lines.extend(device.notes)
    if device.numa_node >= 0:
        lines.append(f"NUMA node {device.numa_node}")

    return lines


def schematic_node_width(kind):
    return {
        "CPU": 260,
        "HOST": 270,
        "BRIDGE": 340,
        "GPU": 360,
        "NIC": 360,
        "NVME": 360,
        "DISK": 360,
    }.get(kind, 320)


def build_schematic_forest(devices, cpu_nodes, root_numa_nodes):
    """
    Builds a visual tree: CPU node -> host bridge -> PCIe bridge/switch -> endpoint.
    """
    endpoints = topology_endpoint_devices(devices)
    included = included_topology_bdfs(devices, endpoints)
    children_by_parent = defaultdict(list)
    roots = set()

    for bdf in included:
        device = devices[bdf]
        roots.add(device.root)
        parent = device.parent_bdf if device.parent_bdf in included else device.root
        children_by_parent[parent].append(bdf)

    roots_by_numa = defaultdict(list)
    unknown_roots = []
    for root in sorted(roots):
        numa_node = root_numa_nodes.get(root, -1)
        if numa_node >= 0:
            roots_by_numa[numa_node].append(root)
        else:
            unknown_roots.append(root)

    def build_device_node(bdf, depth):
        device = devices[bdf]
        node = SchematicNode(
            key=bdf,
            lines=device_schematic_lines(device),
            kind=device.kind,
            depth=depth,
            link_label=format_pcie_link_label(device),
        )
        node.children = [
            build_device_node(child_bdf, depth + 1)
            for child_bdf in sorted(children_by_parent.get(bdf, []))
        ]
        return node

    def build_host_node(root, depth):
        node = SchematicNode(
            key=root,
            lines=["Host Bridge", root],
            kind="HOST",
            depth=depth,
            link_label="root complex",
        )
        node.children = [
            build_device_node(child_bdf, depth + 1)
            for child_bdf in sorted(children_by_parent.get(root, []))
        ]
        return node

    forest = []
    for node_id in sorted(roots_by_numa):
        cpus = cpu_nodes.get(node_id, "unknown")
        cpu_node = SchematicNode(
            key=f"cpu-node-{node_id}",
            lines=[f"CPU/SoC NODE{node_id}", f"CPUs {cpus}"],
            kind="CPU",
            depth=0,
        )
        cpu_node.children = [
            build_host_node(root, 1) for root in sorted(roots_by_numa[node_id])
        ]
        forest.append(cpu_node)

    if unknown_roots:
        cpu_node = SchematicNode(
            key="cpu-node-unknown",
            lines=["CPU/SoC NODE?", "NUMA unknown"],
            kind="CPU",
            depth=0,
        )
        cpu_node.children = [build_host_node(root, 1) for root in sorted(unknown_roots)]
        forest.append(cpu_node)

    return forest


def flatten_schematic_nodes(forest):
    rows = []

    def visit(node):
        rows.append(node)
        for child in node.children:
            visit(child)

    for root in forest:
        visit(root)

    return rows


def wrap_schematic_lines(lines, width):
    max_chars = max(18, int((width - 28) / 7.4))
    wrapped = []
    for line in lines:
        wrapped.extend(textwrap.wrap(line, width=max_chars) or [""])
    return wrapped


def layout_schematic_nodes(forest):
    """
    Assigns node boxes to a left-to-right tree layout.
    """
    rows = flatten_schematic_nodes(forest)
    margin_x = 40
    margin_y = 88
    x_step = 540
    line_height = 18
    vertical_padding = 24
    leaf_step = 140

    for node in rows:
        node.width = schematic_node_width(node.kind)
        node.render_lines = wrap_schematic_lines(node.lines, node.width)
        node.height = max(64, vertical_padding + line_height * len(node.render_lines))
        node.x = margin_x + node.depth * x_step

    next_leaf = 0

    def assign_y(node):
        nonlocal next_leaf
        if not node.children:
            node.y = margin_y + next_leaf * leaf_step
            next_leaf += 1
            return node.y + node.height / 2

        child_centers = [assign_y(child) for child in node.children]
        center = (min(child_centers) + max(child_centers)) / 2
        node.y = int(center - node.height / 2)
        return center

    for root in forest:
        assign_y(root)

    width = max((node.x + node.width for node in rows), default=640) + margin_x
    height = max((node.y + node.height for node in rows), default=360) + 40
    return rows, width, height


def schematic_edges(forest):
    edges = []

    def visit(parent):
        for child in parent.children:
            edges.append((parent, child))
            visit(child)

    for root in forest:
        visit(root)

    return edges


def schematic_colors(node):
    colors = {
        "CPU": ("#dcecff", "#5c7fa6"),
        "HOST": ("#eceff4", "#8a95a5"),
        "BRIDGE": ("#f4f0e6", "#b88a35"),
        "GPU": ("#e5f6de", "#5f9d3b"),
        "NIC": ("#e2f4f7", "#3b91a3"),
        "NVME": ("#efe7fb", "#8b65b7"),
        "DISK": ("#efe7fb", "#8b65b7"),
    }
    fill, outline = colors.get(node.kind, ("#f7f7f7", "#aaaaaa"))
    if any("peer fabric" in line for line in node.lines):
        return "#f0fdf4", "#16a34a"
    return fill, outline


def split_label_lines(label):
    return [line for line in (label or "").splitlines() if line]


def edge_label_geometry(parent, child, label_lines):
    """
    Places edge labels in the left side of the inter-box gap so multi-line labels
    do not run underneath the destination box.
    """
    x1 = parent.x + parent.width
    x2 = child.x
    y2 = child.y + child.height / 2
    label_width = 156
    label_height = 10 + len(label_lines) * 14
    gap = x2 - x1

    if gap > label_width + 32:
        label_x = x1 + max(12, (gap * 0.28) - label_width / 2)
        label_x = min(label_x, x2 - label_width - 16)
    else:
        label_x = x1 + 8

    label_y = y2 - label_height / 2
    return label_x, label_y, label_width, label_height


def draw_pil_multiline_center(draw, lines, x, y, width, font, fill):
    line_height = 14
    for index, line in enumerate(lines):
        bbox = draw.textbbox((0, 0), line, font=font)
        text_width = bbox[2] - bbox[0]
        draw.text((x + (width - text_width) / 2, y + index * line_height), line, font=font, fill=fill)


def write_schematic_png(output_path, forest, width, height):
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        return False

    image = Image.new("RGB", (width, height), "#ffffff")
    draw = ImageDraw.Draw(image)

    try:
        font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 13)
        bold_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 15)
        small_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 11)
        title_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 22)
    except OSError:
        font = ImageFont.load_default()
        bold_font = font
        small_font = font
        title_font = font

    draw.text((40, 28), "PCIe Topology Schematic", font=title_font, fill="#1f2937")
    draw.text(
        (40, 56),
        "Root complexes show PCIe enumeration; highlighted switch boxes show PIX/PXB peer fabrics.",
        font=small_font,
        fill="#4b5563",
    )

    for parent, child in schematic_edges(forest):
        x1 = parent.x + parent.width
        y1 = parent.y + parent.height / 2
        x2 = child.x
        y2 = child.y + child.height / 2
        mid_x = (x1 + x2) / 2
        draw.line([(x1, y1), (mid_x, y1), (mid_x, y2), (x2, y2)], fill="#6b7280", width=2)

        label_lines = split_label_lines(child.link_label)
        if label_lines:
            label_x, label_y, label_width, label_height = edge_label_geometry(
                parent, child, label_lines
            )
            draw.rounded_rectangle(
                (label_x, label_y, label_x + label_width, label_y + label_height),
                radius=6,
                fill="#ffffff",
                outline="#d1d5db",
            )
            draw_pil_multiline_center(
                draw, label_lines, label_x, label_y + 5, label_width, small_font, "#374151"
            )

    for node in flatten_schematic_nodes(forest):
        fill, outline = schematic_colors(node)
        draw.rounded_rectangle(
            (node.x, node.y, node.x + node.width, node.y + node.height),
            radius=8,
            fill=fill,
            outline=outline,
            width=2,
        )
        text_y = node.y + 12
        for index, line in enumerate(node.render_lines):
            current_font = bold_font if index == 0 else font
            draw.text((node.x + 14, text_y), line, font=current_font, fill="#111827")
            text_y += 19 if index == 0 else 17

    image.save(output_path)
    return True


def svg_text(x, y, text, size=13, weight="400", fill="#111827"):
    return (
        f'<text x="{x}" y="{y}" font-family="DejaVu Sans, Arial, sans-serif" '
        f'font-size="{size}" font-weight="{weight}" fill="{fill}">'
        f"{html.escape(text)}</text>"
    )


def write_schematic_svg(output_path, forest, width, height):
    elements = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}">',
        '<rect width="100%" height="100%" fill="#ffffff"/>',
        svg_text(40, 45, "PCIe Topology Schematic", size=22, weight="700", fill="#1f2937"),
        svg_text(
            40,
            68,
            "Root complexes show PCIe enumeration; highlighted switch boxes show PIX/PXB peer fabrics.",
            size=11,
            fill="#4b5563",
        ),
    ]

    for parent, child in schematic_edges(forest):
        x1 = parent.x + parent.width
        y1 = parent.y + parent.height / 2
        x2 = child.x
        y2 = child.y + child.height / 2
        mid_x = (x1 + x2) / 2
        points = f"{x1},{y1} {mid_x},{y1} {mid_x},{y2} {x2},{y2}"
        elements.append(
            f'<polyline points="{points}" fill="none" stroke="#6b7280" stroke-width="2"/>'
        )

        label_lines = split_label_lines(child.link_label)
        if label_lines:
            label_x, label_y, label_width, label_height = edge_label_geometry(
                parent, child, label_lines
            )
            elements.append(
                f'<rect x="{label_x}" y="{label_y}" width="{label_width}" '
                f'height="{label_height}" rx="6" fill="#ffffff" stroke="#d1d5db"/>'
            )
            for index, line in enumerate(label_lines):
                elements.append(
                    svg_text(
                        label_x + label_width / 2,
                        label_y + 16 + index * 14,
                        line,
                        size=11,
                        fill="#374151",
                    ).replace("<text ", '<text text-anchor="middle" ')
                )

    for node in flatten_schematic_nodes(forest):
        fill, outline = schematic_colors(node)
        elements.append(
            f'<rect x="{node.x}" y="{node.y}" width="{node.width}" height="{node.height}" '
            f'rx="8" fill="{fill}" stroke="{outline}" stroke-width="2"/>'
        )
        text_y = node.y + 25
        for index, line in enumerate(node.render_lines):
            elements.append(
                svg_text(
                    node.x + 14,
                    text_y,
                    line,
                    size=15 if index == 0 else 13,
                    weight="700" if index == 0 else "400",
                )
            )
            text_y += 19 if index == 0 else 17

    elements.append("</svg>")
    with open(output_path, "w") as file:
        file.write("\n".join(elements))


def write_schematic_image(output_path, forest):
    rows, width, height = layout_schematic_nodes(forest)
    if not rows:
        logging.warning("No PCIe devices found for schematic output.")
        return None

    output_path = os.path.abspath(output_path)
    output_dir = os.path.dirname(output_path)
    if output_dir:
        os.makedirs(output_dir, exist_ok=True)

    extension = os.path.splitext(output_path)[1].lower()
    if extension == ".svg":
        write_schematic_svg(output_path, forest, width, height)
        return output_path

    if extension != ".png":
        logging.warning(
            f"Unsupported schematic extension '{extension}'. Writing SVG instead."
        )
        output_path = os.path.splitext(output_path)[0] + ".svg"
        write_schematic_svg(output_path, forest, width, height)
        return output_path

    if write_schematic_png(output_path, forest, width, height):
        return output_path

    fallback_path = os.path.splitext(output_path)[0] + ".svg"
    logging.warning("Pillow is not installed; writing SVG schematic instead of PNG.")
    write_schematic_svg(fallback_path, forest, width, height)
    return fallback_path


def check_topology_schematic(output_path="pcie_schematic.png"):
    """
    Writes a pictorial PCIe topology schematic and classifies GPU-to-I/O paths.
    """
    devices = collect_pci_devices()
    cpu_nodes = collect_cpu_nodes()
    root_numa_nodes = infer_root_numa_nodes(devices, cpu_nodes)
    annotate_optimal_peer_fabrics(devices, root_numa_nodes)
    forest = build_schematic_forest(devices, cpu_nodes, root_numa_nodes)
    schematic_path = write_schematic_image(output_path, forest)
    if schematic_path:
        logging.info(f"Wrote PCIe topology schematic to {schematic_path}")

    print("\n".join(render_topology_connection_summary(devices, root_numa_nodes)))


def check_topology_connections():
    """
    Executes `nvidia-smi topo -m`, parses its output, and ensures that every GPU has at least one PIX or PXB connection to a NIC.
    If not, logs an error specifying the GPU, NIC, and the actual connection type.
    """
    if is_any_integrated_gpu():
        logging.info(
            "Skipping PIX/PXB topology requirement: integrated GPU detected. "
            "On single-SoC unified-memory platforms (e.g. GB10 / DGX Spark) there is "
            "no separable PCIe path GPU↔NIC to optimize."
        )
        return
    try:
        # Run nvidia-smi topo -m to get topology information
        result = subprocess.run(
            ["nvidia-smi", "topo", "-m"], capture_output=True, text=True, check=True
        )

        # Parse the output of nvidia-smi topo -m
        topo_output = result.stdout.splitlines()

        ansi_escape = re.compile(r'\x1b\[[0-9;]*m')

        # Find the header line (contains GPU/NIC labels)
        header_index = 0

        if header_index is None:
            logging.error("Could not find topology table in the nvidia-smi output.")
            return

        # Extract labels (e.g., GPU0, NIC0, etc.), stripping ANSI codes first
        header = ansi_escape.sub('', topo_output[header_index]).strip()
        labels = []
        for label in header.split():
            if re.match(r'^(GPU|NIC)\d+$', label):
                labels.append(label)

        # Parse the topology table rows
        gpu_to_nic_connections = {}
        for row_idx, row in enumerate(topo_output[header_index + 1 :]):
            row = ansi_escape.sub('', row).strip()
            if not row:
                continue  # Skip empty lines

            # Split row into columns
            columns = row.split()
            device_label = columns[0]  # First column is the device label (e.g., GPU0)

            # Check connections for GPUs only
            if "GPU" in device_label:
                # We need to align the columns with the labels
                # The first column after the device label corresponds to the first label
                for label_idx, label in enumerate(labels):
                    if "NIC" in label:
                        # label_idx + 1 because columns[0] is the device label
                        connection_type = columns[label_idx + 1]

                        if device_label not in gpu_to_nic_connections:
                            gpu_to_nic_connections[device_label] = []
                        gpu_to_nic_connections[device_label].append((label, connection_type))

        # Verify that each GPU has at least one PIX or PXB connection to a NIC
        for gpu, connections in gpu_to_nic_connections.items():
            has_valid_connection = False
            for nic, connection_type in connections:
                if connection_type in {"PIX", "PXB"}:
                    logging.info(f"{gpu} has a {connection_type} connection to {nic}")
                    has_valid_connection = True
                    break

            if not has_valid_connection:
                for nic, connection_type in connections:
                    logging.warning(
                        f"{gpu} does not have a PIX or PXB connection to {nic}. "
                        f"Current connection type: {connection_type}."
                    )

    except FileNotFoundError:
        logging.error("nvidia-smi command not found. Ensure NVIDIA drivers are installed.")
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while executing nvidia-smi topo -m: {e}")
    except Exception as e:
        logging.error(f"An unexpected error occurred: {e}")


def parse_boot_options(command_line):
    options = defaultdict(list)
    for argument in shlex.split(command_line):
        if argument == "--":
            break
        name, _, value = argument.partition("=")
        options[name].append(value)
    return options


def read_cpu_boot_options():
    return parse_boot_options(KERNEL_CMDLINE.read_text())


def read_grub_boot_options(paths):
    """Read literal GRUB arguments and the usual variable-appending drop-ins."""
    values = {"GRUB_CMDLINE_LINUX": "", "GRUB_CMDLINE_LINUX_DEFAULT": ""}
    assignment = r"^\s*(?:export\s+)?(GRUB_CMDLINE_LINUX(?:_DEFAULT)?)(\+?=)(.*)$"
    variable = r"\$\{(GRUB_CMDLINE_LINUX(?:_DEFAULT)?)\}|\$(GRUB_CMDLINE_LINUX(?:_DEFAULT)?)(?!\w)"
    for path in paths:
        source = path.read_text().replace("\\\n", "")
        matches = list(re.finditer(assignment, source, re.MULTILINE))
        if matches and re.search(r"^\s*(?:if|for|while|until|case|function)\b|^\s*\w+\s*\(\)", source, re.MULTILINE):
            raise ValueError(f"{path} uses shell control flow. Select a resolved boot entry with --boot-config.")
        for match in matches:
            name, operator, raw = match.groups()
            lexer = shlex.shlex(raw.strip(), posix=True, punctuation_chars=True)
            lexer.whitespace_split = True
            words = list(lexer)
            if len(words) > 1 or (words and words[0] in (";", "&", "|", "<", ">")):
                raise ValueError(f"{path} has a nonliteral {name} assignment.")
            value = words[0] if words else ""
            if not raw.strip().startswith("'"):
                value = re.sub(variable, lambda ref: values[ref.group(1) or ref.group(2)], value)
            if "$" in value or "`" in value:
                raise ValueError(f"{path} has an unresolved {name} value. Use --boot-config with a resolved entry.")
            values[name] = values[name] + value if operator == "+=" else value
    return parse_boot_options(" ".join(values.values()))


def read_boot_config(path):
    if path == GRUB_DEFAULTS:
        dropins = sorted(path.with_suffix(".d").glob("*.cfg"))
        label = f"{path} and {len(dropins)} GRUB drop-ins" if dropins else str(path)
        return label, read_grub_boot_options([path, *dropins])
    content = path.read_text()
    if re.search(r"^\s*(?:export\s+)?GRUB_CMDLINE_LINUX(?:_DEFAULT)?\+?=", content, re.MULTILINE):
        return str(path), read_grub_boot_options([path])
    entries = re.findall(r"^\s*(?:options|append)\s+([^\n]+)", content, re.IGNORECASE | re.MULTILINE)
    lines = [line.strip() for line in content.splitlines() if line.strip() and not line.lstrip().startswith("#")]
    if len(entries) > 1 or (not entries and len(lines) > 1):
        raise ValueError(f"{path} has multiple lines. Select one boot entry or a resolved command-line file.")
    options = entries[0] if entries else " ".join(lines)
    if re.search(r"\$(?:\{|[A-Za-z_])", options):
        raise ValueError(f"{path} contains unresolved boot variables. Select a resolved command-line file.")
    return str(path), parse_boot_options(options)


def saved_boot_options(path, *, strict=False):
    if path is not None:
        label, options = read_boot_config(path)
        return {label: options}
    sources = {}
    for candidate in (GRUB_DEFAULTS, KERNEL_INSTALL_CMDLINE):
        try:
            label, options = read_boot_config(candidate)
        except (OSError, ValueError) as e:
            if (isinstance(e, FileNotFoundError) and e.filename == os.fspath(candidate)
                    and not candidate.is_symlink()):
                continue
            if strict:
                raise ValueError(
                    f"Could not read saved boot settings from {candidate}: {e}. "
                    "Select a resolved boot entry with --boot-config."
                ) from e
            logging.warning(f"Could not read saved boot settings: {e}")
        else:
            sources[label] = options
    if not sources:
        logging.info("No saved boot source verified. Select a persistent boot configuration with --boot-config.")
    elif len(sources) > 1:
        logging.info("Multiple saved boot sources found. Select the one used by your bootloader with --boot-config.")
    return sources


def cpu_boot_list(options, name, maximum, flag=None):
    cpus = set()
    values = options.get(name, [])
    if name == "irqaffinity":
        values = values[-1:]
    for value in values:
        if name == "isolcpus":
            flags = []
            while re.match(r"^(domain|nohz|managed_irq),", value):
                option, _, value = value.partition(",")
                flags.append(option)
            if flag is not None and flag not in (flags or ["domain"]):
                continue
        cpus.update(parse_cpu_list(value, maximum))
    return cpus


def cpu_limits():
    online = set(get_online_cpus())
    possible = parse_cpu_list((CPU_SYSFS / "possible").read_text().strip())
    return online, max(possible or online)


def reserved_cpus(options, maximum):
    cpus = cpu_boot_list(options, "isolcpus", maximum) | cpu_boot_list(options, "nohz_full", maximum)
    for name in ("isolated", "nohz_full"):
        value = read_text_file(CPU_SYSFS / name)
        if value != "(null)":
            cpus.update(parse_cpu_list(value))
    return cpus


CPU_ISOLATION_OPTIONS = ("isolcpus", "nohz_full", "rcu_nocbs", "rcu_nocb_poll", "irqaffinity")
IOMMU_OPTIONS = (
    "iommu", "iommu.passthrough", "intel_iommu", "amd_iommu", "vfio-pci.ids", "vfio_pci.ids",
    "vfio.enable_unsafe_noiommu_mode",
)
HUGEPAGE_BOOT_OPTIONS = ("default_hugepagesz", "hugepagesz", "hugepages")


def show_boot_arguments(label, options):
    logging.info(f"Boot settings from {label}")
    for name in CPU_ISOLATION_OPTIONS + IOMMU_OPTIONS + HUGEPAGE_BOOT_OPTIONS:
        values = options.get(name, [])
        if name in CPU_ISOLATION_OPTIONS or values:
            logging.info(f"  {name}: {', '.join(value or 'present' for value in values) or 'absent'}.")


def check_vfio_binding():
    devices = Path(PCI_SYSFS_DEVICES)
    vfio_devices = [
        path for path in sorted(devices.glob("*"))
        if (path / "driver").is_symlink() and (path / "driver").resolve().name == "vfio-pci"
    ]
    if not vfio_devices:
        logging.info("No PCI devices currently bound to vfio-pci. DAQIRI's mlx5 path uses mlx5 kernel drivers.")
    for path in vfio_devices:
        group = path / "iommu_group"
        if group.is_symlink():
            logging.info(f"{path.name}: vfio-pci bound with IOMMU group {group.resolve().name}.")
        else:
            logging.warning(
                f"{path.name}: vfio-pci bound without an IOMMU group. Verify hardware and kernel IOMMU support."
            )


def check_kernel_cmdline(boot_config=None):
    """Report the isolation, RCU offload, and default IRQ CPU lists."""
    try:
        options = read_cpu_boot_options()
        online, maximum = cpu_limits()
        sources = saved_boot_options(boot_config)
        show_boot_arguments(f"running kernel ({KERNEL_CMDLINE})", options)
        for source, settings in sources.items():
            show_boot_arguments(f"saved source ({source})", settings)
            changed = [name for name in CPU_ISOLATION_OPTIONS + IOMMU_OPTIONS + HUGEPAGE_BOOT_OPTIONS
                       if options.get(name) != settings.get(name)]
            if changed:
                logging.info(f"{source} differs from the running kernel for {', '.join(changed)}.")
            if {"no_rcucb", "no_rcucbs"}.intersection(settings):
                logging.warning(f"{source}: use rcu_nocbs=<CPU list> for RCU callback offload.")
        check_vfio_binding()
        if {"no_rcucb", "no_rcucbs"}.intersection(options):
            logging.warning("Use rcu_nocbs=<CPU list> for RCU callback offload.")

        reserved = reserved_cpus(options, maximum) & online
        if not reserved:
            logging.info("No polling CPUs identified from the boot isolation settings.")
            return
        _, _, tickless, rcu, default_irq = cpu_isolation_masks(options, maximum)
        rcu_offload = tickless | rcu
        if reserved - rcu_offload:
            logging.warning(f"Polling CPUs without configured RCU offload: {format_cpu_list(reserved - rcu_offload)}.")
        overlap = default_irq & reserved
        if overlap:
            logging.warning(f"Default IRQ affinity includes polling CPUs {format_cpu_list(overlap)}.")
        elif not default_irq:
            logging.warning("No default IRQ CPU list specified. Check actual NIC IRQs with --check irq-affinity.")
    except (OSError, ValueError) as e:
        logging.error(f"Could not check kernel boot settings: {e}")


def select_polling_cpus(value, online, current):
    if value is not None:
        cpus = parse_cpu_list(value, max(online))
        if not cpus or not cpus < online:
            raise ValueError("Choose online polling CPUs and leave at least one online CPU for housekeeping.")
        return cpus

    default = format_cpu_list(current & online)
    print(f"Online CPUs: {format_cpu_list(online)}.")
    while True:
        answer = input(f"DAQIRI polling CPUs [{default or 'CPU list'}, or 'skip']: ").strip()
        if answer.lower() == "skip":
            return set()
        try:
            return select_polling_cpus(answer or default, online, current)
        except ValueError as e:
            print(e)


def cpu_isolation_masks(options, maximum):
    domain = cpu_boot_list(options, "isolcpus", maximum, flag="domain")
    managed = cpu_boot_list(options, "isolcpus", maximum, flag="managed_irq")
    tickless = cpu_boot_list(options, "nohz_full", maximum)
    tickless |= cpu_boot_list(options, "isolcpus", maximum, flag="nohz")
    rcu = cpu_boot_list(options, "rcu_nocbs", maximum)
    irq = cpu_boot_list(options, "irqaffinity", maximum)
    return domain, managed, tickless, rcu, irq


def plan_cpu_isolation(value, boot_config=None):
    online, maximum = cpu_limits()
    current = read_cpu_boot_options()
    sources = saved_boot_options(boot_config, strict=True)
    if len(sources) > 1:
        raise ValueError("Select the saved boot source to use with --boot-config.")
    source, options = next(iter(sources.items()), ("running kernel", current))
    domain, managed, tickless, rcu, irq = cpu_isolation_masks(options, maximum)
    reserved = domain | managed | tickless
    polling = select_polling_cpus(value, online, reserved or reserved_cpus(current, maximum))
    if not polling:
        return True
    if 0 in polling:
        raise ValueError("Keep CPU 0 on housekeeping duties for the proposed full-dynticks configuration.")
    protected = reserved | polling
    planned_domain = domain | polling
    planned_managed = managed | polling
    planned_tickless = tickless | polling
    release = os.uname().release
    version = re.match(r"^(\d+)\.(\d+)", release)
    # Linux 5.18 introduced per-type housekeeping masks. Older kernels require
    # every isolcpus and nohz_full argument to use the same CPU mask.
    split_masks = version is not None and tuple(map(int, version.groups())) >= (5, 18)
    if not split_masks and not (planned_domain == planned_managed == planned_tickless):
        raise ValueError(
            f"Cannot preserve distinct scheduler, managed IRQ, and tickless CPUs on Linux {release}. "
            "Choose a shared online CPU list that includes all the saved isolation CPUs "
            "and leaves at least one housekeeping CPU."
        )
    if sources and polling <= domain & managed & tickless and irq & online and not irq & protected:
        print(f"{source} already covers CPUs {format_cpu_list(polling)} with isolation, RCU offload, and IRQ separation.")
        active_domain, active_managed, active_tickless, _, active_irq = cpu_isolation_masks(current, maximum)
        if not (polling <= active_domain & active_managed & active_tickless
                and active_irq & online and not active_irq & protected
                and (split_masks or active_domain == active_managed == active_tickless)):
            print("The running kernel differs. Verify the boot entry, regenerate it if required, and reboot.")
        return True

    housekeeping = (irq or online) - protected
    if not housekeeping & online:
        raise ValueError("The selected polling CPUs and saved settings leave no online IRQ CPU. Review irqaffinity.")
    if planned_domain == planned_managed:
        isolate = f"isolcpus=domain,managed_irq,{format_cpu_list(planned_domain)}"
    else:
        isolate = (f"isolcpus=domain,{format_cpu_list(planned_domain)} "
                   f"isolcpus=managed_irq,{format_cpu_list(planned_managed)}")
    print(
        f"Plan based on {source}. Polling CPUs {format_cpu_list(polling)}. "
        f"Default IRQ CPUs {format_cpu_list(housekeeping)}.\n"
        f"{isolate} nohz_full={format_cpu_list(planned_tickless)} "
        f"rcu_nocbs={format_cpu_list(rcu | polling)} irqaffinity={format_cpu_list(housekeeping)}\n"
        "Replace the corresponding arguments in your bootloader configuration, then reboot and run "
        f"--check cmdline and --check irq-affinity. See {SYSTEM_TUNING_GUIDE}#step-5-isolate-cpu-cores"
    )
    return True


def read_mtu(iface):
    return int(Path("/sys/class/net", iface, "mtu").read_text())


def check_mtu_size():
    """
    Checks the MTU size of each NVIDIA NIC using the sysfs interface and prints a warning if it's not over 1500 bytes.
    """
    try:
        nic_info = get_nic_info()
        if nic_info is None:
            return
        for intf in nic_info:
            iface = intf[0]

            try:
                mtu_value = read_mtu(iface)
            except (OSError, ValueError) as e:
                logging.error(f"Could not read MTU for interface {iface}: {e}")
                continue
            if mtu_value <= STANDARD_MTU_LIMIT:
                logging.warning(
                    f"Interface {iface} has an MTU of {mtu_value} bytes. If possible use "
                    f"an MTU above {STANDARD_MTU_LIMIT} bytes for better performance."
                )
            else:
                logging.info(f"Interface {iface} has an acceptable MTU of {mtu_value} bytes.")

    except FileNotFoundError:
        logging.error(
            "The ibdev2netdev command is not found. Install mlnx-tools from the NVIDIA "
            "DOCA-Host APT repository."
        )
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while executing a command: {e}")
    except Exception as e:
        logging.error(f"An unexpected error occurred: {e}")


def read_pause(iface):
    params = tuning_command("ethtool", "-a", iface)
    # Anchor field names so negotiated RX/TX lines cannot match.
    fields = dict(re.findall(r"^(Autonegotiate|RX|TX):[ \t]+(on|off)[ \t]*$", params, re.MULTILINE))
    if len(fields) != 3:
        raise ValueError(f"Could not parse pause parameters for {iface}")
    return fields["Autonegotiate"], fields["RX"], fields["TX"]


def check_pause_frames():
    """
    Reports 802.3x link-level pause (flow control) state on each NVIDIA NIC.

    Many mlx5 ports come up with pause enabled, which silently caps raw-Ethernet
    throughput without incrementing a single drop counter: the receiver asserts
    XOFF on a conservative internal watermark, the sender obeys, and the link
    sits idle. On a 400 GbE loopback this cost 21.7% of line rate (308 Gb/s
    versus 393.6 Gb/s once disabled) while rx_discards_phy and rx_out_of_buffer
    stayed at 0 throughout, so no other counter distinguishes it from a slow
    transmitter.

    Pause is not always wrong, so this only reports. Keep it enabled on lossless
    RoCE/PFC fabrics and on links whose peer cannot absorb line rate (an FPGA or
    another shallow-buffer device), where disabling it turns the throttling into
    drops.
    """
    try:
        nic_info = get_nic_info()
        if nic_info is None:
            return
        for intf in nic_info:
            iface = intf[0]

            try:
                _, rx, tx = read_pause(iface)
            except (subprocess.CalledProcessError, ValueError) as e:
                logging.error(f"Could not read pause parameters for interface {iface}: {e}")
                continue

            if rx == tx == "off":
                logging.info(f"Interface {iface} has 802.3x pause disabled (RX: off, TX: off).")
                continue

            # Deliberately no per-direction claim about the configuration: ethtool
            # and systemd-networkd document their rx/tx pause naming with opposite
            # senses, so the advice is to disable both rather than reason about one.
            logging.warning(
                f"Interface {iface} has 802.3x pause enabled "
                f"(RX: {rx}, TX: {tx}). Link-level flow control "
                f"can idle the link and prevent achieving higher rates, with no drop counter to "
                f"reveal it. Disable both directions with `ethtool -A {iface} rx off tx off` "
                f"if this link is meant to be lossy; keep it on lossless RoCE/PFC fabrics and "
                f"on links whose peer cannot absorb line rate, where disabling it turns the "
                f"throttling into drops."
            )

            # Enabled but never asserted is harmless. These counters are cumulative
            # since boot, so they show that pause has fired on this link at some
            # point, which is the difference between a real and a latent problem.
            asserted = {}
            try:
                stats = subprocess.run(
                    ["ethtool", "-S", iface], capture_output=True, text=True, check=True
                ).stdout
                for counter in ("rx_pause_ctrl_phy", "tx_pause_ctrl_phy"):
                    match = re.search(rf"^\s*{counter}:\s+(\d+)", stats, re.MULTILINE)
                    if match and int(match.group(1)) > 0:
                        asserted[counter] = int(match.group(1))
            except subprocess.CalledProcessError as e:
                logging.debug(f"Could not read pause counters for interface {iface}: {e}")

            if asserted:
                detail = ", ".join(f"{name}={value:,}" for name, value in asserted.items())
                # The counters, unlike the `ethtool -A` knobs, do say which end asked
                # for backpressure: rx_pause_ctrl_phy counts frames received,
                # tx_pause_ctrl_phy frames sent.
                if len(asserted) > 1:
                    cause = "both ends have asserted pause"
                elif "rx_pause_ctrl_phy" in asserted:
                    cause = "the link partner asserted pause, throttling this interface's transmit"
                else:
                    cause = "this interface asserted pause, asking the link partner to slow down"
                logging.warning(
                    f"Interface {iface} has exchanged pause frames since boot ({detail}): "
                    f"{cause}. Flow control has actually throttled this link, not merely been "
                    "enabled. Confirm the peer can absorb line rate before disabling pause: "
                    "against a device that cannot (an FPGA or other shallow-buffer device) this "
                    "is working backpressure, and disabling it turns the throttling into drops."
                )

    except FileNotFoundError:
        logging.error(
            "The ethtool or ibdev2netdev command is not found. Ensure that they are installed and available in your PATH."
        )
    except subprocess.CalledProcessError as e:
        logging.error(f"Error while executing a command: {e}")
    except Exception as e:
        logging.error(f"An unexpected error occurred: {e}")


def tuning_command(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def confirm_change(description, prompt="Apply this runtime change?"):
    print(description)
    return input(f"{prompt} [y/N] ").strip().lower() in ("y", "yes")


def approve_unattended(description, prompt=None):
    logging.info(f"Approved with --yes. {description}")
    return True


def prompt_integer(description, default, is_valid, requirements):
    while True:
        answer = input(f"{description} [{default}, or 'skip']: ").strip()
        if answer.lower() == "skip":
            return None
        try:
            value = int(answer) if answer else default
        except ValueError:
            value = None
        if value is not None and is_valid(value):
            return value
        print(f"Enter {requirements}, or 'skip'.")


def write_and_verify(label, read, write, before, target):
    """Apply an approved change and report the observed state."""
    observed = read()
    if observed == target:
        logging.info(f"{label}: already set to {target}.")
        return True
    if observed != before:
        raise ValueError(f"{label} changed to {observed} during review. Rerun to review it again.")
    write(target)
    observed = read()
    if observed != target:
        raise ValueError(f"{label}: requested {target}, read back {observed}.")
    logging.info(f"{label}: verified {observed}.")
    return True


def run_tuning_action(label, action, *args):
    try:
        return action(*args)
    except (OSError, ValueError, subprocess.CalledProcessError) as e:
        detail = ""
        if isinstance(e, subprocess.CalledProcessError):
            detail = (e.stderr or e.stdout or "").strip()
        logging.error(f"{label}: {e}" + (f" ({detail})" if detail else ""))
        return False


def set_cpu_governor(confirm=confirm_change):
    policies = {}
    for cpu in get_online_cpus():
        path = cpu_governor_path(cpu).resolve()
        policies.setdefault(path, []).append(cpu)

    changes = {}
    unavailable = []
    for path, cpus in policies.items():
        try:
            current = path.read_text().strip()
            available = path.with_name("scaling_available_governors").read_text().split()
        except FileNotFoundError:
            unavailable.extend(cpus)
            continue
        if current == "performance":
            continue
        if "performance" in available:
            changes[path] = current
        else:
            unavailable.extend(cpus)

    if unavailable:
        logging.warning(f"CPU governor: performance unavailable on {len(unavailable)} online CPUs.")
    if not changes:
        logging.info("CPU governor: no supported policies need a change.")
        return True

    counts = Counter(changes.values())
    governors = ", ".join(f"{count} {name}" for name, count in sorted(counts.items()))
    affected = sum(len(policies[path]) for path in changes)
    if not confirm(
        f"Set the CPU governor to performance for {affected} online CPUs "
        f"({len(changes)} policies currently using {governors}). This can increase power usage."
    ):
        return True

    success = True
    for path, current in changes.items():
        cpu_list = ", ".join(str(cpu) for cpu in policies[path])
        label = f"CPU governor (CPUs {cpu_list})"
        success &= run_tuning_action(
            label, write_and_verify, label, lambda: path.read_text().strip(),
            lambda value: path.write_text(f"{value}\n"), current, "performance",
        )
    return success


def set_hugepages(only_if_below_target=False, *, size=None, count=None, confirm=confirm_change):
    pools = read_hugepage_pools()
    if not pools:
        raise ValueError("No hugepage pools found.")
    if (only_if_below_target and size is None and count is None
            and sum(page_size * pages for page_size, pages in pools.items()) >= MIN_HUGEPAGE_KIB):
        logging.info("Hugepages: allocation meets the tuning target.")
        return True

    meminfo = dict(
        re.findall(r"^(Hugepagesize|MemTotal):[ \t]+(\d+) kB$", MEMINFO.read_text(), re.MULTILINE)
    )
    default_size = int(meminfo.get("Hugepagesize", 0))
    if default_size not in pools:
        default_size = min(pools)

    if size is None:
        print("Supported hugepage sizes and current allocations:")
        for page_size, pages in sorted(pools.items()):
            print(f"  {page_size} KiB: {pages} pages")
        size = prompt_integer("Hugepage size in KiB", default_size, lambda value: value in pools, "a listed size")
        if size is None:
            return True
    elif size not in pools:
        raise ValueError(f"No {size} KiB hugepage pool found.")

    current = pools[size]
    maximum = int(meminfo.get("MemTotal", 0)) // size
    if count is None:
        if current >= maximum:
            raise ValueError(f"Cannot increase the {size} KiB pool within the system's reported RAM.")
        recommended = (MIN_HUGEPAGE_KIB + size - 1) // size
        count = prompt_integer(
            f"Total number of {size} KiB hugepages",
            min(maximum, max(current + 1, recommended)),
            lambda value: current < value <= maximum,
            f"a total from {current + 1} to {maximum}",
        )
        if count is None:
            return True
    elif count > maximum:
        raise ValueError(f"{count} hugepages of {size} KiB exceed the system's reported RAM.")
    elif current >= count:
        logging.info(f"Hugepages: the {size} KiB pool already has {current} pages.")
        return True

    additional_mib = (count - current) * size / 1024
    if not confirm(
        f"Increase the {size} KiB hugepage pool from {current} to {count} pages "
        f"({additional_mib:g} MiB of additional reserved RAM)."
    ):
        return True
    path = hugepage_count_path(size)
    return write_and_verify(
        f"Hugepage count ({size} KiB)", lambda: int(path.read_text()),
        lambda value: path.write_text(f"{value}\n"), current, count,
    )


def set_nic_mrrs(name, pci_address, *, confirm=confirm_change):
    current = read_mrrs(pci_address)
    label = f"MRRS for {name}/{pci_address}"
    if current == 4096:
        logging.info(f"{label}: already set to 4096 bytes.")
        return True
    if not confirm(f"Set {label} from {current} to 4096 bytes."):
        return True
    # Mask the write to preserve unrelated fields in the Device Control register.
    register = f"{PCIE_DEVICE_CONTROL_REGISTER}={PCIE_MRRS_4096:04x}:{PCIE_MRRS_MASK:04x}"
    return write_and_verify(
        label, lambda: read_mrrs(pci_address),
        lambda _: tuning_command("setpci", "-s", pci_address, register), current, 4096,
    )


def set_interface_mtu(iface, pci_address, *, target=None, confirm=confirm_change):
    current = read_mtu(iface)
    label = f"MTU for {iface}/{pci_address}"
    if current == target or (target is None and current > STANDARD_MTU_LIMIT):
        logging.info(f"{label}: already set to {current} bytes.")
        return True

    (link,) = json.loads(tuning_command("ip", "-j", "-d", "link", "show", "dev", iface))
    minimum = max(STANDARD_MTU_LIMIT + 1, link.get("min_mtu", 0))
    # Older iproute2 versions may omit the reported limit. Use the documented
    # jumbo-frame target in that case and let the kernel validate the write.
    maximum = link.get("max_mtu") or 9000
    if maximum < minimum and target is None:
        logging.info(f"{label}: jumbo MTUs are unsupported (maximum {maximum} bytes).")
        return True

    if target is None:
        target = prompt_integer(
            f"{label} in bytes (currently {current}, choose {minimum}–{maximum})",
            min(maximum, max(minimum, 9000)),
            lambda value: minimum <= value <= maximum,
            f"an MTU from {minimum} to {maximum} bytes",
        )
    elif not minimum <= target <= maximum:
        raise ValueError(f"{label}: cannot set {target} bytes (jumbo MTU range {minimum}–{maximum}).")
    if target is None or not confirm(
        f"Set {label} from {current} to {target} bytes. "
        f"Verify that the peer and network path support {target} bytes before proceeding."
    ):
        return True
    return write_and_verify(
        label, lambda: read_mtu(iface),
        lambda value: tuning_command("ip", "link", "set", "dev", iface, "mtu", str(value)),
        current, target,
    )


def set_interface_pause(iface, pci_address, *, confirm=confirm_change):
    current = read_pause(iface)
    autoneg, rx, tx = current
    label = f"802.3x pause for {iface}/{pci_address}"
    if rx == tx == "off":
        logging.info(f"{label}: RX and TX are already off.")
        return True
    if not confirm(
        f"Set {label} to off for RX, TX, and pause autonegotiation "
        f"(currently RX {rx}, TX {tx}, pause autonegotiation {autoneg}). "
        "Approve only for a dedicated lossy raw-Ethernet link whose peer can absorb line rate."
    ):
        return True
    return write_and_verify(
        label, lambda: read_pause(iface),
        lambda _: tuning_command("ethtool", "-A", iface, "autoneg", "off", "rx", "off", "tx", "off"),
        current, ("off", "off", "off"),
    )


def query_gpu_fields(fields, gpu=None):
    command = ["nvidia-smi"]
    if gpu is not None:
        command.extend(("-i", gpu))
    output = tuning_command(*command, f"--query-gpu={fields}", "--format=csv,noheader,nounits")
    return csv.reader(output.splitlines(), skipinitialspace=True)


def gpu_clock_mhz(value):
    value = value.strip()
    return int(value) if re.fullmatch(r"[1-9][0-9]*", value) else None


def can_lock_memory_at_runtime(gpu, label):
    try:
        info = tuning_command("nvidia-smi", "-i", gpu, "-lmci")
    except subprocess.CalledProcessError as e:
        detail = f"{e.stdout} {e.stderr}".lower()
        if "not supported for this gpu" in detail:
            logging.info(f"{label}: memory clock locking is unsupported.")
            return False
        # Older drivers may expose the setter without the capability query.
        return True
    match = re.search(
        r"^[ \t]*Memory Clock Switching Type:[ \t]*(Deferred|Not Supported)\b", info, re.MULTILINE
    )
    if not match:
        return True
    if match.group(1) == "Deferred":
        logging.info(f"{label}: memory clock locking requires a GPU reinitialization.")
    else:
        logging.info(f"{label}: memory clock locking is unsupported.")
    return False


def enable_gpu_persistence(gpu, label, already_enabled):
    command = ("nvidia-smi", "-i", gpu, "--persistence-mode=1")
    if not already_enabled:
        try:
            reply = tuning_command(*command)
        except subprocess.CalledProcessError as e:
            reply = f"{e.stdout} {e.stderr}"
            if "not supported" not in reply.lower():
                raise
        if "not supported" in reply.lower():
            logging.warning(f"{label}: persistence mode is unsupported. Applying clock locks for this session.")
            return True
        ((mode,),) = query_gpu_fields("persistence_mode", gpu)
        if mode.strip() != "Enabled":
            raise ValueError(f"Persistence mode read back as {mode.strip()}.")
        logging.info(f"{label}: persistence mode enabled for the current boot.")
    logging.info(f"Boot service command: {shlex.join(command)}")
    return True


def lock_gpu_clock(gpu, label, option, field, target):
    command = ("nvidia-smi", "-i", gpu, f"--{option}={target},{target}")
    reply = tuning_command(*command)
    # The lock command reports the requested bounds. The read-only clock query
    # reports an instantaneous frequency, which can differ from those bounds.
    bounds = re.search(rf"\({field}Min (\d+), {field}Max (\d+)\)", reply)
    if not bounds or tuple(map(int, bounds.groups())) != (target, target):
        raise ValueError(f"nvidia-smi did not confirm a {target} MHz lock: {reply.strip()}")
    logging.info(f"{label}: nvidia-smi confirmed a {target} MHz lock request.")
    logging.info(f"Boot service command: {shlex.join(command)}")
    return True


def set_gpu_clocks(gpu, label, persistence, sm_max, memory_max, confirm=confirm_change):
    clocks = []
    if sm_max is not None:
        clocks.append(("SM", "lock-gpu-clocks", "gpuClk", sm_max))
    if memory_max is not None and can_lock_memory_at_runtime(gpu, label):
        clocks.append(("memory", "lock-memory-clocks", "memClk", memory_max))
    if not clocks:
        logging.info(f"{label}: no runtime clock targets available.")
        return True

    targets = ", ".join(f"{name} at {target} MHz" for name, _, _, target in clocks)
    enable_persistence = persistence == "Disabled"
    persistence_message = (
        " Also enable persistence mode for the current boot to keep the GPU initialized."
        if enable_persistence else ""
    )
    if not confirm(
        f"Request clock locks for {label} ({targets}). This can increase power usage."
        f"{persistence_message}"
    ):
        return True

    logging.info("To reapply GPU settings at boot, put the listed commands in a root systemd oneshot service.")
    success = True
    if persistence in ("Disabled", "Enabled"):
        success &= run_tuning_action(label, enable_gpu_persistence, gpu, label, persistence == "Enabled")
    for name, option, field, target in clocks:
        clock_label = f"{label} {name}"
        success &= run_tuning_action(clock_label, lock_gpu_clock, gpu, clock_label, option, field, target)
    if success:
        ((sm, memory),) = query_gpu_fields("clocks.sm,clocks.mem", gpu)
        logging.info(f"{label}: sampled SM clock {sm}, memory clock {memory} (MHz where available).")
    return success


def tune_gpu_clocks(optional=False, *, confirm=confirm_change):
    try:
        rows = query_gpu_fields("uuid,name,persistence_mode,clocks.max.sm,clocks.max.mem")
    except FileNotFoundError:
        if not optional:
            raise
        logging.info("GPU clocks: nvidia-smi is unavailable.")
        return True
    except subprocess.CalledProcessError as e:
        if not optional or e.returncode != 6:  # nvidia-smi found no usable devices.
            raise
        logging.info("GPU clocks: no NVIDIA GPU detected.")
        return True

    success = True
    for gpu, name, persistence, sm, memory in rows:
        if not re.fullmatch(r"GPU-[0-9a-fA-F-]+", gpu):
            logging.error(f"Invalid NVIDIA GPU UUID {gpu!r}.")
            success = False
            continue
        label = f"{name} ({gpu})"
        success &= run_tuning_action(
            label, set_gpu_clocks, gpu, label, persistence.strip(), gpu_clock_mhz(sm), gpu_clock_mhz(memory), confirm
        )
    return success


def tune_nics(action, per_device=False):
    nic_info = get_nic_info()
    if nic_info is None:
        return False
    seen = set()
    success = True
    for name, address in nic_info:
        # setpci accepts partial addresses and wildcards, so only pass a full
        # BDF. Interface names must be safe to use in sysfs paths and commands.
        if (not PCI_BDF_RE.fullmatch(address) or "/" in name
                or name in ("", ".", "..") or name.startswith("-")):
            logging.error(f"Invalid NVIDIA NIC target {name!r}/{address!r}.")
            success = False
            continue
        address = normalize_pci_address(address)
        key = address if per_device else name
        if key in seen:
            continue
        seen.add(key)
        success &= run_tuning_action(f"{name}/{address}", action, name, address)
    if not seen:
        logging.info("No NVIDIA NIC targets detected.")
    return success


def nvidia_nic_devices():
    """Discover Mellanox NIC physical functions, including unbound adapters."""
    addresses = []
    for path in sorted(Path(PCI_SYSFS_DEVICES).iterdir()):
        if (PCI_BDF_RE.fullmatch(path.name)
                and read_text_file(path / "vendor") == "0x15b3"
                and read_text_file(path / "class").startswith("0x02")
                and not (path / "physfn").is_symlink()):
            addresses.append(path.name)
    return addresses


def select_nic_devices(addresses):
    devices = nvidia_nic_devices()
    requested = list(dict.fromkeys(address.lower() for address in addresses))
    unavailable = set(requested) - set(devices)
    if unavailable:
        raise ValueError(f"No NVIDIA NIC physical function found at {', '.join(sorted(unavailable))}.")
    return requested or devices


def nic_msi_irqs(address):
    directory = Path(PCI_SYSFS_DEVICES, address, "msi_irqs")
    return sorted(int(path.name) for path in directory.glob("*") if path.name.isdecimal())


def irq_affinity_list(irq, effective=False):
    name = "effective_affinity_list" if effective else "smp_affinity_list"
    return parse_cpu_list((IRQ_PROCFS / str(irq) / name).read_text().strip())


def check_irq_affinity(addresses=(), value=None):
    online, maximum = cpu_limits()
    polling = reserved_cpus(read_cpu_boot_options(), maximum) & online
    if value is not None:
        polling |= select_polling_cpus(value, online, polling)
    if not polling:
        logging.info("No polling CPUs identified. Use --cpus to compare IRQs with a polling CPU list.")
    devices = select_nic_devices(addresses)
    if not devices:
        logging.info("No NVIDIA NIC physical functions detected.")
    for address in devices:
        checked = 0
        cpus = set()
        for irq in nic_msi_irqs(address):
            try:
                effective = irq_affinity_list(irq, effective=True)
            except OSError as e:
                logging.warning(f"{address} IRQ {irq}: effective affinity unavailable ({e.strerror}).")
                continue
            checked += 1
            cpus.update(effective)
            overlap = effective & polling
            if overlap:
                try:
                    configured = irq_affinity_list(irq)
                except OSError:
                    configured = set()
                restricted = " The configured mask contains only polling CPUs." if configured and configured <= polling else ""
                logging.warning(
                    f"{address} IRQ {irq}: effective affinity includes polling CPUs {format_cpu_list(overlap)}."
                    f"{restricted}"
                )
        logging.info(f"{address}: checked {checked} MSI IRQs. Effective CPUs {format_cpu_list(cpus) or 'unavailable'}.")
    return True


def move_nic_irq(address, irq, before, target, polling):
    if not Path(PCI_SYSFS_DEVICES, address, "msi_irqs", str(irq)).exists():
        raise ValueError(f"IRQ {irq} is no longer assigned to {address}.")
    label = f"{address} IRQ {irq}"
    path = IRQ_PROCFS / str(irq) / "smp_affinity_list"
    write_and_verify(
        label, lambda: format_cpu_list(irq_affinity_list(irq)),
        lambda value: path.write_text(f"{value}\n"), format_cpu_list(before), format_cpu_list(target),
    )
    overlap = irq_affinity_list(irq, effective=True) & polling
    if overlap:
        raise ValueError(f"{label} still has effective affinity on polling CPUs {format_cpu_list(overlap)}.")
    return True


def set_irq_affinity(addresses, value, confirm=confirm_change):
    devices = select_nic_devices(addresses)
    if not devices:
        logging.info("No NVIDIA NIC physical functions detected.")
        return True

    online, maximum = cpu_limits()
    reserved = reserved_cpus(read_cpu_boot_options(), maximum) & online
    selected = select_polling_cpus(value, online, reserved)
    if not selected:
        return True
    polling = reserved | selected
    housekeeping = online - polling
    if not housekeeping:
        raise ValueError("The selected and already isolated CPUs leave no online housekeeping CPUs.")

    changes = []
    preview = []
    success = True
    for address in devices:
        for irq in nic_msi_irqs(address):
            current = run_tuning_action(f"{address} IRQ {irq}", irq_affinity_list, irq)
            if current is False:
                success = False
                continue
            if current & polling:
                path = IRQ_PROCFS / str(irq) / "smp_affinity_list"
                try:
                    mode = path.stat().st_mode
                except OSError as e:
                    logging.error(f"{address} IRQ {irq}: could not inspect affinity permissions: {e}")
                    success = False
                    continue
                # procfs exposes the owner write bit only on user-settable vectors.
                # Root can bypass mode checks, so use the bit directly.
                if not mode & stat.S_IWUSR:
                    logging.warning(f"{address} IRQ {irq}: affinity is read-only. Use kernel or driver policy.")
                    continue
                target = current & housekeeping or housekeeping
                changes.append((address, irq, current, target))
                preview.append(f"  {address} IRQ {irq}: {format_cpu_list(current)} to {format_cpu_list(target)}")

    if not changes:
        logging.info("No writable NVIDIA NIC IRQ affinity masks include the polling CPUs.")
        return success
    if not confirm("\n".join((f"Move NIC IRQs off polling CPUs {format_cpu_list(polling)}.", *preview))):
        return success
    logging.info(
        "IRQ affinity writes apply at runtime. For persistence, configure boot IRQ isolation and "
        "exclude the polling CPUs in irqbalance if it is active. Kernel-managed IRQ affinity "
        "is controlled by the kernel. See "
        f"{SYSTEM_TUNING_GUIDE}#step-5-isolate-cpu-cores"
    )
    for address, irq, current, target in changes:
        success &= run_tuning_action(
            f"{address} IRQ {irq}", move_nic_irq, address, irq, current, target, polling,
        )
    return success


def parse_mlxconfig(output):
    columns = []
    settings = {}
    for line in output.splitlines():
        if line.lstrip().startswith("Configurations:"):
            columns = re.findall(r"Default|Current|Next Boot", line)
            continue
        fields = line.lstrip().lstrip("*").split()
        if ("Next Boot" in columns and fields and fields[0] in MLXCONFIG_SETTINGS
                and len(fields) == len(columns) + 1):
            settings[fields[0]] = dict(zip(columns, fields[1:]))
    if "Next Boot" not in columns:
        raise ValueError("mlxconfig did not report a Next Boot column.")
    return settings


def read_mlxconfig(address):
    try:
        output = tuning_command("mlxconfig", "--enable_verbosity", "-d", address, "query")
    except subprocess.CalledProcessError:
        # Some MFT/firmware combinations expose only the next-boot values.
        output = tuning_command("mlxconfig", "-d", address, "query")
    return parse_mlxconfig(output)


def mlxconfig_number(value):
    match = re.fullmatch(r"([0-9]+)|[\w-]+\(([0-9]+)\)", value or "")
    return int(match.group(1) or match.group(2)) if match else None


def show_mlxconfig(address, settings):
    for name in MLXCONFIG_SETTINGS:
        fields = settings.get(name)
        if fields is None:
            logging.info(f"{address} {name}: unavailable in this firmware query.")
            continue
        current = fields.get("Current", "unavailable")
        next_boot = fields["Next Boot"]
        active = mlxconfig_number(current)
        pending = mlxconfig_number(next_boot)
        status = " (change pending)" if None not in (active, pending) and active != pending else ""
        logging.info(f"{address} {name}: current {current}, next boot {next_boot}{status}.")


def stage_mlxconfig(devices, confirm=confirm_change):
    profiles = (
        ("Real-time NIC clock and TX WAIT WQE", {MLXCONFIG_CLOCK: 1},
         "Use for real-time timestamps or accurate TX scheduling. TX WAIT WQE requires "
         "ConnectX-7 or later. Synchronize the NIC clock with PTP."),
        ("Programmable flex parser for hardware reorder", {MLXCONFIG_FLEX: 1, MLXCONFIG_PROFILE: 4},
         'Use on receiving adapters for configurations with reorder_engine: "hw". '
         "Changing the firmware profile can affect workloads using the existing parser."),
        ("Aggressive CQE compression", {MLXCONFIG_CQE: 1},
         "Use for small-packet throughput on queues that opt into compression. "
         "Compare latency before adopting this mode. DAQIRI raw ibverbs requires "
         "single-region striding RX queues without RX hardware timestamps or packet reordering."),
    )
    approved = defaultdict(dict)
    for title, required, context in profiles:
        planned = {}
        preview = []
        for address, settings in devices.items():
            targets = required.copy()
            if MLXCONFIG_CLOCK in targets and mlxconfig_number(
                settings.get(MLXCONFIG_SCHEDULER, {}).get("Next Boot")
            ) is not None:
                targets[MLXCONFIG_SCHEDULER] = 1
            before = {name: settings.get(name, {}).get("Next Boot") for name in targets}
            if any(mlxconfig_number(value) is None for value in before.values()):
                logging.info(f"{address}: {title} cannot be configured from the reported settings.")
                continue
            changes = [
                f"{name} from {before[name]} to {value}"
                for name, value in targets.items() if mlxconfig_number(before[name]) != value
            ]
            if changes:
                planned[address] = targets
                preview.append(f"  {address}: {', '.join(changes)}")
        if planned and confirm(
            "\n".join((title, context, "Proposed next-boot settings:", *preview,
                      "Activation requires a firmware reload.")),
            prompt="Stage these persistent firmware changes?",
        ):
            for address, targets in planned.items():
                approved[address].update(targets)

    success = True
    for address, targets in approved.items():
        success &= run_tuning_action(address, write_mlxconfig, address, devices[address], targets)
    return success


def write_mlxconfig(address, settings, approved):
    latest = read_mlxconfig(address)
    changes = []
    for name, value in approved.items():
        next_boot = mlxconfig_number(latest.get(name, {}).get("Next Boot"))
        if next_boot == value:
            continue
        if next_boot != mlxconfig_number(settings[name]["Next Boot"]):
            raise ValueError(f"{name} changed during review. Rerun to review the new settings.")
        changes.append(f"{name}={value}")
    if changes:
        tuning_command("mlxconfig", "-d", address, "--yes", "set", *changes)
        latest = read_mlxconfig(address)
    for name, value in approved.items():
        next_boot = latest.get(name, {}).get("Next Boot", "unavailable")
        if mlxconfig_number(next_boot) != value:
            raise ValueError(f"{name}: requested {value} for next boot, read back {next_boot}.")
    logging.info(
        f"{address}: verified persistent next-boot settings. Cold reboot or power-cycle the host "
        "to reload the adapter firmware, then rerun --check mlxconfig to verify current values."
    )
    return True


def inspect_mlxconfig_device(address):
    settings = read_mlxconfig(address)
    show_mlxconfig(address, settings)
    return settings


def review_mlxconfig(addresses=(), apply=False, optional=False, confirm=confirm_change):
    devices = select_nic_devices(addresses)
    if not devices:
        logging.info("mlxconfig: no NVIDIA NIC physical functions detected.")
        return True
    if not shutil.which("mlxconfig"):
        message = "mlxconfig is unavailable. Install NVIDIA Firmware Tools (MFT) to inspect NIC firmware."
        if optional:
            logging.info(message)
            return True
        raise FileNotFoundError(message)
    success = True
    settings_by_device = {}
    for address in devices:
        settings = run_tuning_action(address, inspect_mlxconfig_device, address)
        if settings is False:
            success = False
        else:
            settings_by_device[address] = settings
    if apply:
        success &= stage_mlxconfig(settings_by_device, confirm)
    return success


def tune_system(setting, *, hugepage_size=None, hugepage_count=None, mtu=None, confirm=confirm_change):
    logging.info(
        "Runtime tuning changes must be reapplied after reboot. "
        f"See the persistent options in {SYSTEM_TUNING_GUIDE}"
    )
    actions = {
        "cpu-freq": functools.partial(set_cpu_governor, confirm),
        "mrrs": functools.partial(tune_nics, functools.partial(set_nic_mrrs, confirm=confirm), per_device=True),
        "hugepages": functools.partial(
            set_hugepages, setting == "all", size=hugepage_size, count=hugepage_count, confirm=confirm,
        ),
        "gpu-clocks": functools.partial(tune_gpu_clocks, setting == "all", confirm=confirm),
        "mtu": functools.partial(tune_nics, functools.partial(set_interface_mtu, target=mtu, confirm=confirm)),
        "pause": functools.partial(tune_nics, functools.partial(set_interface_pause, confirm=confirm)),
    }
    success = True
    for name in actions if setting == "all" else (setting,):
        success &= run_tuning_action(name, actions[name])
    return 0 if success else 1


def main():
    setup_logging()
    args = parse_args()
    if args.plan == "cpu-isolation":
        try:
            return 0 if run_tuning_action("CPU isolation", plan_cpu_isolation, args.cpus, args.boot_config) else 1
        except (EOFError, KeyboardInterrupt):
            return 130
    if args.set is not None:
        if os.geteuid() != 0:
            sys.exit("Changing system settings requires root. Please use 'sudo'.")
        if not args.yes and not sys.stdin.isatty():
            sys.exit("Use an interactive terminal for confirmation or pass --yes to approve unattended changes.")
        confirm = approve_unattended if args.yes else confirm_change
        try:
            if args.set == "mlxconfig":
                return 0 if run_tuning_action("mlxconfig", review_mlxconfig, args.pci, True, False, confirm) else 1
            if args.set == "irq-affinity":
                return 0 if run_tuning_action("IRQ affinity", set_irq_affinity, args.pci, args.cpus, confirm) else 1
            return tune_system(
                args.set, hugepage_size=args.hugepage_size_kib, hugepage_count=args.hugepage_count,
                mtu=args.mtu, confirm=confirm,
            )
        except (EOFError, KeyboardInterrupt):
            logging.info("Tuning cancelled. Earlier approved changes may already be applied.")
            return 130

    if args.check is not None:
        if args.check == "mlxconfig":
            return 0 if run_tuning_action("mlxconfig", review_mlxconfig, args.pci) else 1
        if args.check == "irq-affinity":
            return 0 if run_tuning_action("IRQ affinity", check_irq_affinity, args.pci, args.cpus) else 1
        if args.check == "all":
            run_tuning_action("mlxconfig", review_mlxconfig, (), False, True)
        if args.check == "all" or args.check == "cpu-freq":
            check_cpu_governor()
        if args.check == "all" or args.check == "mrrs":
            check_mrrs()
        if args.check == "all" or args.check == "mps":
            check_max_payload_size()
        if args.check == "all" or args.check == "hugepages":
            check_hugepages()
        if args.check == "all" or args.check == "numa":
            check_numa()
        if args.check == "all" or args.check == "gpu-clocks":
            check_nvidia_gpu_clocks()
        if args.check == "all" or args.check == "bar1-size":
            check_bar1_size()
        if args.check == "all" or args.check == "topo":
            check_topology_connections()
        if args.check == "all" or args.check == "schematic":
            check_topology_schematic(args.schematic_output)
        if args.check == "all" or args.check == "cmdline":
            check_kernel_cmdline(args.boot_config)
        if args.check == "all":
            run_tuning_action("IRQ affinity", check_irq_affinity)
        if args.check == "all" or args.check == "mtu":
            check_mtu_size()
        if args.check == "all" or args.check == "pause":
            check_pause_frames()
        if args.check == "all" or args.check == "gpudirect":
            check_gpudirect_support()
        if args.check == "all" or args.check == "peermem":
            check_peermem_kernel()
    return 0


if __name__ == "__main__":
    sys.exit(main())
