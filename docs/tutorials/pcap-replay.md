# Capture and Replay UDP Traffic

Use `daqiri_example_pcap_writer` to record traffic and `daqiri_pcap_replay` to
send the capture through a raw ibverbs or DPDK TX queue. Build with
`DAQIRI_BUILD_EXAMPLES=ON` for the writer. The replay tool is installed in raw
engine builds.

## Record a capture

Copy [the PCAP writer YAML](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_example_pcap_writer_tx_rx.yaml)
to `capture.yaml` and set its PCI addresses, MAC addresses, and CPU cores.
Connect the configured TX and RX ports and pass `--tx` to generate example UDP
traffic. For an existing traffic source, use the receiving port and omit
`--tx`.

```bash
daqiri_example_pcap_writer capture.yaml udp-capture.pcap --tx
```

Stop capture with Ctrl+C. The writer reports the number of recorded packets.

## Replay to a receiver

Copy [the TX-only replay YAML](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_example_pcap_replay_tx.yaml)
to `replay.yaml`. Set the transmit port's PCI address, CPU cores, and memory
affinity. Set `engine: "dpdk"` for a DPDK TX port. Size `buf_size` and the link
MTU for the frames you intend to replay. Start the receiving application and
configure it for the destination address and UDP port you plan to use.

```bash
daqiri_pcap_replay replay.yaml udp-capture.pcap --interface tx_port --queue 0 \
  --src-mac 02:00:00:00:00:10 --dst-mac 02:00:00:00:00:20 \
  --src-ip 192.0.2.10 --dst-ip 192.0.2.20 --dst-port 5000 \
  --repeat 2 --rate-mbps 25
```

Replace the example MACs and IPs with addresses for your sender and receiver.
Provide the destination MAC explicitly when the next hop changes. Each
omitted address or port keeps its captured value. Replay updates the affected
IPv4 and UDP checksums in software.

The CLI reports submitted packets and captured Ethernet frame bytes, skipped
records by reason, TX retries, submission failures, and the TX drain result.
Retries keep the same pending packets in order. After five seconds without
TX progress the run fails. A capture with zero eligible packets or a broken
file header or record also fails. A capture with some eligible packets can
complete successfully with skips. Use the receiver's packet count to verify
delivery. With zero skips and a healthy link, the example above sends two
copies of the captured UDP stream.

## Timing and supported traffic

| Option | Behavior |
| --- | --- |
| Default | One pass at maximum software submission throughput. |
| `--repeat N` | Replay `N` total passes. |
| `--loop` | Repeat until Ctrl+C. |
| `--rate-mbps RATE` | Cap the software submission rate in megabits per second of captured Ethernet bytes, excluding wire overhead. |
| `--timing software [--speed X]` | Use host sleeps to approximate the capture intervals. `--timing capture` is an alias. |
| `--timing hardware [--speed X]` | Schedule packet transmission on the NIC using the capture intervals. Requires hardware timed-send support. |
| `--capture-epoch` | With either timing mode, use the original epoch timestamps from a file with a future start time. Requires one pass at 1× and timestamps in order. |

Relative capture timing starts a new timeline on each pass. With `--speed 2`,
a recorded 100 ms interval becomes 50 ms. Backward timestamps get the same
target as the previous packet, preserving file order. DAQIRI's writers
timestamp when writing records, so the file timing can differ from NIC arrival
timing.

For hardware timing, set `tx.accurate_send: true` on the selected interface and
synchronize its NIC clock with the host's `CLOCK_REALTIME` using PTP. Hardware
capture timing uses the raw ibverbs WAIT-on-time WQE or the DPDK mlx5 send-on-
timestamp offload. Replay submits targets up to 100 ms ahead and fails if it
misses a hardware submission deadline. NIC frame serialization, transmit queue
backpressure, and clock synchronization affect actual departure times. Software
timing is best effort and also depends on OS scheduling.

The tool reads classic Ethernet PCAP 2.4 with microsecond or nanosecond
timestamps in either byte order. It sends complete untagged IPv4 UDP frames
with standard 20-byte IPv4 headers, retaining each datagram and any captured
Ethernet padding. The NIC can add padding to short frames and supplies the
Ethernet FCS. Use captures without an FCS in the records. PCAPNG and non-Ethernet
link types fail at open. Snaplen-truncated records, IPv6, VLAN, fragmented
IPv4, IPv4 options, and oversized frames are skipped.

The selected TX queue needs one host-backed memory region. Keep TX transforms,
`tx_eth_src`, and hardware pacing disabled for replay. Raw ibverbs supports
both indirect and direct polling. For C++ applications, see
[Replaying UDP from a PCAP file](../api-reference/cpp.md#replaying-udp-from-a-pcap-file).
