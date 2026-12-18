# TCP PHY-loopback scaling

This benchmark runs one kernel TCP connection per hardware RX queue. A socket
sender and the DAQIRI receiver run on the same host. Each ConnectX port uses
PHY local loopback. The harness steers each connection to its own queue and
pins the sender, DAQIRI I/O thread, and DAQIRI application thread separately.

Use Linux with Device Memory TCP, mlx5, a discrete NVIDIA GPU with CUDA device
DMA-BUF export, and dedicated, disconnected ConnectX ports that support PHY
loopback, hardware GRO, and TCP header splitting. Run in the project's CUDA
development container with host networking, all test GPUs visible, and the
privileges needed to create network namespaces and configure the test ports.
Install `iproute2`, `ethtool`, `iputils-ping`, and NVIDIA MFT (`mlxlink` and
`mlxreg`). Use the project's normal container build instructions.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
  -DDAQIRI_ENGINE="" -DDAQIRI_BUILD_EXAMPLES=OFF -DBUILD_TESTING=ON
cmake --build build --target daqiri_tcp_devmem_scale -j
```

List the ports in a JSON file. Each entry supplies the Linux interface, NIC PCI
address, interface MAC, CUDA device ordinal, and first CPU in the port's range.
The runner uses the first requested entries. Allocate three consecutive CPUs
per queue and choose non-overlapping ranges local to each port and GPU. For
example, replace the interface, MAC, and affinity values in this file with those
on the test host.

```json
[
  {"netdev": "enp1s0f0np0", "bdf": "0000:01:00.0", "mac": "02:00:00:00:00:01", "gpu": 0, "core_base": 8},
  {"netdev": "enp2s0f0np0", "bdf": "0000:02:00.0", "mac": "02:00:00:00:00:02", "gpu": 1, "core_base": 24}
]
```

Pass the run name, port count, queues per port, GiB per flow, and receive memory
kind. Keep the topology and transfer settings matched for `host` and `device`.
Select enough bytes per flow to leave several one-second samples after warmup.

```bash
runner=tests/platform/tcp_devmem_scale/run_phy_loopback.py
sudo python3 "$runner" gpu-2p4q 2 4 192 device --ports-file ports.json
sudo python3 "$runner" cpu-2p4q 2 4 192 host --ports-file ports.json
python3 tests/platform/tcp_devmem_scale/summarize_scale.py tcp-scale-results
```

The ports start administratively down, with the default RSS indirection table
and no addresses, routes, steering rules, or loopback. The runner moves them to
a temporary network namespace and restores their settings on exit. It verifies
that PHY counters and the intended hardware RX queue counters advanced. Each
flow must deliver the configured byte count through the public DAQIRI burst API.
The device run checks that each flow returns a CUDA device pointer.

The benchmark times delivery into DAQIRI buffers. The receiver counts and
releases bursts without processing their payload, and the host run ends in
CPU memory. `steady_gbps` is the median across one-second samples after the
first two seconds in which every flow advanced and remained active for the
whole sample. `wall_gbps` includes the tail through the last completed flow.
The runs use MTU 1500 and a 128 MiB receive pool per queue by default. The CSV
also records the RX work queue error and out-of-buffer counter deltas.
