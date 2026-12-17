# Evenly spaced UDP data frames with filler

This example sends **8192-byte data frames at 80 Gb/s L2** on a dedicated
**100 GbE** link. One raw ibverbs send queue alternates a data frame with a
2000-byte filler frame. Including the FCS, preamble/SFD and nominal inter-frame
gap, each pair occupies `8192 + 2000 + 2 × 24 = 10240` byte times, or **819.2 ns**
at 100 Gb/s. A continuously fed queue lets serialization set the cadence. The
filler consumes the rest of the link.

TX prepares alternating frames once in a cyclic GPU memory region. RX uses
GPUDirect, polls one queue directly, and records NIC timestamps for data frames.
The sample RX configuration steers UDP destination port **18515** to that queue
and gives **18541** an explicit hardware `drop` action. The receiver needs the
raw ibverbs drop-flow support from [DAQIRI PR 445](https://github.com/NVIDIA/daqiri/pull/445).
The example requires a build with that support on both hosts for a common SDK
version.

## Build

Copy this directory and build against an installed shared DAQIRI SDK with
the ibverbs engine. A C++17 compiler, CMake 3.20 or newer, and the SDK's CUDA
toolkit and runtime dependencies are required. The DAQIRI build also exposes
`daqiri_example_filler_pacing` when examples and ibverbs are enabled.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/opt/daqiri
cmake --build build -j
```

## Configure a dedicated cable

Use two GPUDirect-capable ConnectX ports on one host or one port on each of two
hosts. Verify 100 Gb/s full duplex with `ethtool`. Give the raw NIC access to the
process and configure both ports for jumbo frames. For example, an MTU of 9000
covers the 8178-byte IPv4 packet carried by the data frame. Record the original
MTUs if you plan to restore them after the run. Use a dedicated cable because
the sender fills a 100 GbE link.

Copy `tx.yaml` and `rx.yaml` to your run directory. Substitute the PCI addresses
and the transmitting and receiving port MAC addresses. On each host, obtain
local values from the selected network device.

```bash
NETDEV=your_netdev
basename "$(readlink -f "/sys/class/net/$NETDEV/device")"
cat "/sys/class/net/$NETDEV/address"
ethtool "$NETDEV"
```

- Set each `affinity` to the GPU ordinal local to its NIC. Adjust `master_core`,
  `app_cpu`, and the TX queue `cpu_core` for the host's available cores. Give the
  TX app, TX poller, and RX app distinct physical cores when sharing a host.
- If you change UDP ports, update `filler_pacing` in both files and update the
  matching rules in `rx.yaml`. The raw example uses test IPv4 addresses inside
  the frames and steers them by UDP destination port.
- The data and filler lengths are full Ethernet frames excluding FCS. Keep the
  even TX batch of 128, one cyclic memory region, and the per-queue rate limiter
  disabled. The RX queue requires full CQEs for per-packet timestamps.

Validate each resolved configuration before running.

```bash
/opt/daqiri/bin/daqiri_config_validate tx.yaml rx.yaml
```

## Capture and analyze

Start the receiver first. After it prints `RX ready`, start the sender in a
second shell. Use the same duration for both commands. The receiver exits after
250 ms of idle time once traffic has started and writes its buffered hardware
timestamps to CSV. Its wait for the first packet is bounded at 30 seconds. The
traces use differences of one NIC's hardware clock, so clock alignment between
hosts is unnecessary.

```bash
# Receiver
sudo ./build/daqiri_example_filler_pacing rx rx.yaml rx-times.csv 12
```

```bash
# Sender
sudo ./build/daqiri_example_filler_pacing tx tx.yaml 12
```

Compare `data_sent` and `data_received` after the TX drain. The RX program checks
the data flow ID and frame length for every captured packet. While the example
runs, `mlnx_perf -i <RX_NETDEV> -t 1` should show the link running near capacity
because the physical counters include filler. The receive timestamp rate
counts only 8192-byte data frames.

Use Python with NumPy and Matplotlib to calculate timing and produce a CDF.
The default trim excludes one second from each end to focus on steady traffic.
Pass `--trim-seconds 0` to analyze the complete capture.

```bash
python3 -m pip install numpy matplotlib
python3 plot_gaps.py rx-times.csv rx-gap-cdf.pdf
```
