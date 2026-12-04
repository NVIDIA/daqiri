# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
# SPDX-License-Identifier: Apache-2.0
"""RX idle lifecycle on a provisioned raw-ibverbs port and physical cable.

Set DAQIRI_PLATFORM_IBVERBS_BDF to the receiving port. For a same-host cable,
set DAQIRI_PLATFORM_PAUSE_TX_NETDEV to the peer port. Otherwise a peer must
send the finite series described by each RX_PAUSE_READY JSON stdout line using
this file's --send mode. Run pytest with -s so those markers are visible.
"""

import ctypes
import json
import os
from pathlib import Path
import socket
import struct
import threading
import time

import pytest

pytestmark = [pytest.mark.bindings, pytest.mark.platform]


def _require_sender():
    if not (os.environ.get("DAQIRI_PLATFORM_PAUSE_TX_NETDEV") or
            os.environ.get("DAQIRI_PLATFORM_PAUSE_ACK_DIR")):
        pytest.skip("set DAQIRI_PLATFORM_PAUSE_TX_NETDEV or DAQIRI_PLATFORM_PAUSE_ACK_DIR")


def send_series(netdev, destination, series, count=32, queues=2, first=0):
    """Send a finite unpaced series of uniquely identified UDP packets."""
    source = Path(f"/sys/class/net/{netdev}/address").read_text().strip()
    ethernet = bytes.fromhex(destination.replace(":", "") + source.replace(":", "")) + b"\x08\x00"
    with socket.socket(socket.AF_PACKET, socket.SOCK_RAW) as sender:
        sender.bind((netdev, 0))
        for sequence in range(first, first + count):
            for queue in range(queues):
                payload = struct.pack("!4sIII", b"P382", series, queue, sequence)
                udp = struct.pack("!HHHH", 49000, 49001 + queue, 8 + len(payload), 0)
                ipv4 = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp) + len(payload),
                                   0, 0, 64, 17, 0, socket.inet_aton("192.0.2.1"),
                                   socket.inet_aton("192.0.2.2"))
                total = sum(struct.unpack("!10H", ipv4))
                while total >> 16:
                    total = (total & 0xffff) + (total >> 16)
                ipv4 = ipv4[:10] + struct.pack("!H", (~total) & 0xffff) + ipv4[12:]
                sender.send((ethernet + ipv4 + udp + payload).ljust(60, b"\0"))


def capture_series(netdev, token, count):
    seen = set()
    duplicates = 0
    with socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3)) as receiver:
        receiver.bind((netdev, 0))
        receiver.settimeout(.5)
        print("TX_SINK_READY", flush=True)
        end = time.monotonic() + 18
        while len(seen) < count and time.monotonic() < end:
            try:
                data = receiver.recv(65536)
            except socket.timeout:
                continue
            if len(data) < 58 or data[42:46] != b"P382":
                continue
            _, epoch, queue, sequence = struct.unpack("!4sIII", data[42:58])
            if epoch != token or queue != 9:
                continue
            assert sequence < count
            duplicates += sequence in seen
            seen.add(sequence)
    print("TX_SINK_RESULT " + json.dumps(dict(expected=count, received=len(seen),
          duplicates=duplicates)), flush=True)
    assert len(seen) == count and duplicates == 0


def _config(bdf, polling, memory):
    cpus = sorted(os.sched_getaffinity(0))
    assert len(cpus) >= 3, "RX pause test requires three allowed CPUs"
    queues = []
    for queue in range(2):
        q = {"name": f"q{queue}", "id": queue, "memory_regions": [f"RX{queue}"],
             "poll_mode": "direct" if polling == "direct" else "indirect"}
        if polling != "direct":
            q.update(cpu_core=cpus[1 if polling == "shared" else queue + 1],
                     batch_size=8, timeout_us=1000)
        queues.append(q)
    return {"daqiri": {"cfg": {
        "version": 1, "stream_type": "raw", "engine": "ibverbs", "master_core": cpus[0],
        "log_level": "warn", "rx_meta_buffers": 128, "tx_meta_buffers": 128,
        "memory_regions": [{"name": f"RX{q}", "kind": memory, "affinity": 0,
                            "num_bufs": 4096, "buf_size": 512} for q in range(2)],
        "interfaces": [{"name": "rx", "address": bdf, "rx": {
            "flow_isolation": True, "queues": queues}}]}}}


def _completion(d, submit, resource=False):
    status, op = submit
    assert status == d.Status.SUCCESS and op != 0
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        status, result = (d.poll_resource_op if resource else d.poll_flow_op)()
        if status == d.Status.SUCCESS:
            assert result.op_id == op and result.status == d.Status.SUCCESS
            return result
        assert status == d.Status.NOT_READY
        time.sleep(0.001)
    pytest.fail("control operation did not complete")


def _cpu_sample(seconds=0.35):
    def ticks():
        result = {}
        for task in Path("/proc/self/task").iterdir():
            try:
                fields = (task / "stat").read_text().rsplit(")", 1)[1].split()
                result[task.name] = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
            except FileNotFoundError:
                pass
        return result
    before = ticks()
    time.sleep(seconds)
    return {tid: value - before.get(tid, value) for tid, value in ticks().items()}


def _assert_paused(pollers):
    paused = _cpu_sample()
    assert all(tid in paused and paused[tid] <= 0.02 for tid in pollers), paused
    for tid in pollers:
        assert "futex" in Path(f"/proc/self/task/{tid}/wchan").read_text()
    return paused


def _flow(d, queue=0):
    flow = d.FlowRuleConfig()
    flow.name = f"q{queue}"
    flow.action.type = d.FlowType.QUEUE
    flow.action.id = queue
    flow.match.type = d.FlowMatchType.IPV4_UDP
    flow.match.udp_dst = 49001 + queue
    return flow


def _trigger(polling, memory, series, destination, count=32, queues=2, first=0):
    ack = os.urandom(8).hex()
    marker = dict(polling=polling, memory=memory, series=series, destination=destination,
                  count=count, queues=queues, first=first, ack=ack)
    print("RX_PAUSE_READY " + json.dumps(marker), flush=True)
    if os.environ.get("DAQIRI_PLATFORM_PAUSE_TX_NETDEV"):
        sender = threading.Thread(target=send_series, args=(
            os.environ["DAQIRI_PLATFORM_PAUSE_TX_NETDEV"], destination, series, count, queues, first))
        sender.start()
        sender.join(timeout=10)
        assert not sender.is_alive(), "finite local sender did not finish"
    elif os.environ.get("DAQIRI_PLATFORM_PAUSE_ACK_DIR"):
        path = Path(os.environ["DAQIRI_PLATFORM_PAUSE_ACK_DIR"]) / ack
        deadline = time.monotonic() + 12
        while not path.exists() and time.monotonic() < deadline:
            time.sleep(0.001)
        assert path.exists(), "peer did not acknowledge its finite send"


def _read(d, burst, memory, queue):
    packets = []
    try:
        for index in range(d.get_num_packets(burst)):
            pointer = d.get_packet_ptr(burst, index)
            if memory == "device":
                packet = ctypes.create_string_buffer(60)
                cuda = ctypes.CDLL("libcudart.so")
                cuda.cudaMemcpy.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                            ctypes.c_size_t, ctypes.c_int]
                assert cuda.cudaMemcpy(packet, pointer, 60, 2) == 0
                data = packet.raw
            else:
                data = ctypes.string_at(pointer, 60)
            magic, epoch, target, sequence = struct.unpack("!4sIII", data[42:58])
            assert magic == b"P382" and target == queue
            packets.append((epoch, target, sequence, d.get_packet_flow_id(burst, index)))
    finally:
        d.free_all_packets_and_burst_rx(burst)
    return packets


def _expect_series(d, port, polling, memory, series, destination, flow_ids):
    queues = len(flow_ids)
    _trigger(polling, memory, series, destination, queues=queues)
    packets = _collect(d, port, 32 * queues, memory, queues=queues)
    assert {(epoch, q, seq) for epoch, q, seq, _ in packets} == {
        (series, q, seq) for q in range(queues) for seq in range(32)}
    assert all(flow_id == flow_ids[q] for _, q, _, flow_id in packets)


def _collect(d, port, count, memory, queues=2):
    packets = []
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline and len(packets) < count:
        for q in range(queues):
            status, burst = d.get_rx_burst(port, q)
            if status == d.Status.SUCCESS:
                packets.extend(_read(d, burst, memory, q))
            else:
                assert status == d.Status.NOT_READY
        time.sleep(0.0001)
    assert len(packets) == count, (len(packets), count)
    assert len({p[:3] for p in packets}) == count, "duplicate packet"
    return packets


@pytest.mark.parametrize("polling", ["shared", "separate", "direct"])
@pytest.mark.parametrize("memory", os.environ.get("DAQIRI_PLATFORM_PAUSE_MEMORY", "host_pinned").split(","))
def test_rx_pause_resume(polling, memory):
    bdf = os.environ.get("DAQIRI_PLATFORM_IBVERBS_BDF")
    if not bdf:
        pytest.skip("set DAQIRI_PLATFORM_IBVERBS_BDF to an mlx5 receiving port")
    _require_sender()
    import daqiri as d

    affinity = os.sched_getaffinity(0)
    config = _config(bdf, polling, memory)
    netdev = next(Path(f"/sys/bus/pci/devices/{bdf}/net").iterdir()).name
    destination = Path(f"/sys/class/net/{netdev}/address").read_text().strip()
    assert d.daqiri_init(config) == d.Status.SUCCESS
    try:
        port = d.get_port_id("rx")
        flows = [_flow(d, q) for q in range(2)]
        active = _cpu_sample()
        pollers = {tid for tid, seconds in active.items() if seconds > 0.10}
        if polling != "direct":
            assert len(pollers) == (1 if polling == "shared" else 2), active
        assert d.pause_rx() == d.pause_rx() == d.Status.SUCCESS
        _assert_paused(pollers)
        ids = _completion(d, d.add_rx_flows_async(port, flows)).flow_ids
        assert len(ids) == len(set(ids)) == 2 and all(ids)
        paused_batch = _assert_paused(pollers)
        assert d.resume_rx() == d.resume_rx() == d.Status.SUCCESS
        _expect_series(d, port, polling, memory, 0, destination, ids)

        # Keep the same installed rules across a pause/resume interval.
        assert d.pause_rx() == d.Status.SUCCESS
        paused_installed = _assert_paused(pollers)
        assert d.resume_rx() == d.Status.SUCCESS
        _expect_series(d, port, polling, memory, 1, destination, ids)

        assert d.pause_rx() == d.Status.SUCCESS
        _assert_paused(pollers)
        for flow_id in ids:
            _completion(d, d.delete_flow_async(flow_id))
        ids = [_completion(d, d.add_rx_flow_async(port, flow)).flow_id for flow in flows]
        assert len(set(ids)) == 2 and all(ids)
        paused_scalar = _assert_paused(pollers)
        assert d.resume_rx() == d.Status.SUCCESS
        _expect_series(d, port, polling, memory, 2, destination, ids)

        assert d.pause_rx() == d.Status.SUCCESS
        for flow_id in ids:
            _completion(d, d.delete_flow_async(flow_id))
        # The queue lifecycle joins paused pollers and starts replacements paused.
        _completion(d, d.delete_rx_queue_async(port, 1), resource=True)
        queue = d.RxQueueConfig()
        qcfg = config["daqiri"]["cfg"]["interfaces"][0]["rx"]["queues"][1]
        queue.common.name = qcfg["name"]
        queue.common.id = 1
        queue.common.memory_regions = ["RX1"]
        queue.poll_mode = d.QueuePollMode.DIRECT if polling == "direct" else d.QueuePollMode.INDIRECT
        if polling != "direct":
            queue.common.cpu_core = str(qcfg["cpu_core"])
            queue.common.batch_size = 8
            queue.timeout_us = 1000
        _completion(d, d.add_rx_queue_async(port, queue), resource=True)
        ids = _completion(d, d.add_rx_flows_async(port, flows)).flow_ids
        assert len(ids) == len(set(ids)) == 2 and all(ids)
        restarted = _cpu_sample()
        assert max(restarted.values(), default=0) <= 0.03, restarted
        # Replacement workers must also resume and receive correctly.
        assert d.resume_rx() == d.Status.SUCCESS
        _expect_series(d, port, polling, memory, 3, destination, ids)
        assert d.pause_rx() == d.Status.SUCCESS
        print("RX_PAUSE_RESULT " + json.dumps(dict(polling=polling, memory=memory,
              active_cpu=active, paused_batch_cpu=paused_batch, paused_scalar_cpu=paused_scalar,
              paused_installed_cpu=paused_installed, restarted_cpu=restarted, packets=256)), flush=True)
    finally:
        d.shutdown()  # Must also finish with the restarted workers still paused.
        os.sched_setaffinity(0, affinity)


@pytest.mark.parametrize("policy", ["retain-zero-timeout", "drain-timeout", "reset-queue", "direct-cq"])
@pytest.mark.parametrize("memory", os.environ.get("DAQIRI_PLATFORM_PAUSE_MEMORY", "host_pinned").split(","))
def test_rx_pending_packets(policy, memory):
    bdf = os.environ.get("DAQIRI_PLATFORM_IBVERBS_BDF")
    if not bdf:
        pytest.skip("set DAQIRI_PLATFORM_IBVERBS_BDF")
    _require_sender()
    import daqiri as d
    affinity = os.sched_getaffinity(0)
    polling = "direct" if policy == "direct-cq" else "shared"
    config = _config(bdf, polling, memory)
    rx = config["daqiri"]["cfg"]["interfaces"][0]["rx"]
    if polling != "direct":
        for q in rx["queues"]:
            q["timeout_us"] = 2000 if policy == "drain-timeout" else 0
    destination = next(Path(f"/sys/bus/pci/devices/{bdf}/net").glob("*/address")).read_text().strip()
    assert d.daqiri_init(config) == d.Status.SUCCESS
    held = None
    try:
        port = d.get_port_id("rx")
        flow = _flow(d)
        old_id = _completion(d, d.add_rx_flow_async(port, flow)).flow_id
        _trigger(policy, memory, 10, destination, count=13, queues=1)
        # A live poller assembles one full burst and a 5-packet partial burst.
        # Direct mode intentionally leaves the packets in the hardware CQ.
        time.sleep(0.15)
        assert d.pause_rx() == d.Status.SUCCESS
        _completion(d, d.delete_flow_async(old_id))
        visible = 13 if policy in {"drain-timeout", "direct-cq"} else 8
        if policy == "reset-queue":
            status, held = d.get_rx_burst(port, 0)
            assert status == d.Status.SUCCESS
            assert d.get_rx_burst(port, 0)[0] == d.Status.NOT_READY
            removal = d.delete_rx_queue_async(port, 0)
            assert removal[0] == d.Status.SUCCESS and removal[1] != 0
            assert d.poll_resource_op()[0] == d.Status.NOT_READY
            # The draining queue must retain the app's burst until it is freed.
            burst, held = held, None
            old = _read(d, burst, memory, 0)
            _completion(d, removal, resource=True)
            queue = d.RxQueueConfig()
            queue.common.name = "replacement"
            queue.common.id = 0
            queue.common.memory_regions = ["RX0"]
            queue.common.cpu_core = str(rx["queues"][0]["cpu_core"])
            queue.common.batch_size = 8
            queue.timeout_us = 0
            _completion(d, d.add_rx_queue_async(port, queue), resource=True)
        else:
            old = _collect(d, port, visible, memory, queues=1)
            assert d.get_rx_burst(port, 0)[0] == d.Status.NOT_READY
        assert {p[:3] for p in old} == {(10, 0, i) for i in range(visible)}
        new_id = _completion(d, d.add_rx_flow_async(port, flow)).flow_id
        assert d.resume_rx() == d.Status.SUCCESS
        time.sleep(0.01)
        assert d.get_rx_burst(port, 0)[0] == d.Status.NOT_READY
        # IDs identify steering rules, not receive-session generations.
        assert new_id == old_id
        new_count = 8 if policy == "reset-queue" else 3
        _trigger(policy, memory, 11, destination, count=new_count, queues=1)
        expected = {(11, 0, i) for i in range(new_count)}
        if policy == "retain-zero-timeout":
            expected |= {(10, 0, i) for i in range(8, 13)}
        arrived = _collect(d, port, len(expected), memory, queues=1)
        assert {p[:3] for p in arrived} == expected
        assert all(p[3] == new_id for p in arrived)
        assert d.pause_rx() == d.Status.SUCCESS
        _completion(d, d.delete_flow_async(new_id))
        print("RX_PAUSE_PENDING " + json.dumps(dict(policy=policy, memory=memory,
              visible_while_paused=visible, old_flow_id=old_id, new_flow_id=new_id,
              after_resume=len(arrived), discarded_by_queue_reset=5 if policy == "reset-queue" else 0)),
              flush=True)
    finally:
        if held is not None:
            d.free_all_packets_and_burst_rx(held)
        d.shutdown()
        os.sched_setaffinity(0, affinity)


def test_pause_before_first_runtime_rx_queue():
    bdf = os.environ.get("DAQIRI_PLATFORM_IBVERBS_BDF")
    if not bdf:
        pytest.skip("set DAQIRI_PLATFORM_IBVERBS_BDF")
    import daqiri as d
    affinity = os.sched_getaffinity(0)
    config = _config(bdf, "shared", "host_pinned")
    rx = config["daqiri"]["cfg"]["interfaces"][0]["rx"]
    core = str(rx["queues"][0]["cpu_core"])
    rx["queues"] = []
    rx["flow_isolation"] = False
    # The public configuration requires an initial queue; TX opens this port
    # while the first RX queue is created later at runtime.
    config["daqiri"]["cfg"]["interfaces"][0]["tx"] = {"queues": [dict(
        name="bootstrap-tx", id=0, batch_size=8, cpu_core=sorted(affinity)[2],
        poll_mode="indirect", memory_regions=["RX1"])]}
    # YAML requires a nonempty queues list whenever the rx section is present.
    del config["daqiri"]["cfg"]["interfaces"][0]["rx"]
    assert d.daqiri_init(config) == d.Status.SUCCESS
    try:
        assert d.pause_rx() == d.Status.SUCCESS
        queue = d.RxQueueConfig()
        queue.common.name = "first-runtime-rx"
        queue.common.id = 0
        queue.common.memory_regions = ["RX0"]
        queue.common.cpu_core = core
        queue.common.batch_size = 8
        queue.timeout_us = 1000
        _completion(d, d.add_rx_queue_async(0, queue), resource=True)
        assert d.pause_rx() == d.Status.SUCCESS
        for _ in range(3):
            assert d.resume_rx() == d.Status.SUCCESS
            assert d.pause_rx() == d.Status.SUCCESS
        print("RX_PAUSE_FIRST_QUEUE passed", flush=True)
    finally:
        d.shutdown()
        os.sched_setaffinity(0, affinity)


@pytest.mark.parametrize("steering", ["static", "catch-all"])
def test_rx_pause_startup_steering(steering):
    bdf = os.environ.get("DAQIRI_PLATFORM_IBVERBS_BDF")
    if not bdf:
        pytest.skip("set DAQIRI_PLATFORM_IBVERBS_BDF")
    if steering == "catch-all" and os.environ.get("DAQIRI_PLATFORM_PAUSE_CATCH_ALL") != "1":
        pytest.skip("set DAQIRI_PLATFORM_PAUSE_CATCH_ALL=1 on a catch-all-capable backend")
    if steering == "static":
        _require_sender()
    import daqiri as d
    affinity = os.sched_getaffinity(0)
    config = _config(bdf, "shared", "host_pinned")
    cfg = config["daqiri"]["cfg"]
    rx = cfg["interfaces"][0]["rx"]
    rx["queues"] = rx["queues"][:1]
    rx["flow_isolation"] = False
    cfg["memory_regions"] = cfg["memory_regions"][:1]
    if steering == "static":
        rx["flows"] = [dict(name="startup", id=1, action=dict(type="queue", id=0),
                            match=dict(udp_dst=49001))]
    destination = next(Path(f"/sys/bus/pci/devices/{bdf}/net").glob("*/address")).read_text().strip()
    try:
        assert d.daqiri_init(config) == d.Status.SUCCESS
        port = d.get_port_id("rx")
        active = _cpu_sample()
        pollers = {tid for tid, seconds in active.items() if seconds > 0.10}
        assert len(pollers) == 1, active
        assert d.pause_rx() == d.Status.SUCCESS
        _assert_paused(pollers)
        assert d.drop_all_traffic(port) == d.Status.SUCCESS
        assert d.allow_all_traffic(port) == d.Status.SUCCESS
        paused = _assert_paused(pollers)
        assert d.resume_rx() == d.Status.SUCCESS
        if steering == "static":
            _expect_series(d, port, steering, "host_pinned", 20, destination, [1])
        assert d.pause_rx() == d.Status.SUCCESS
        print("RX_PAUSE_STARTUP " + json.dumps(dict(steering=steering, paused_cpu=paused)),
              flush=True)
    finally:
        d.shutdown()
        os.sched_setaffinity(0, affinity)


def test_tx_continues_while_rx_paused():
    bdf = os.environ.get("DAQIRI_PLATFORM_IBVERBS_BDF")
    peer = os.environ.get("DAQIRI_PLATFORM_PAUSE_TX_PEER_MAC")
    ack_dir = os.environ.get("DAQIRI_PLATFORM_PAUSE_ACK_DIR")
    if not bdf or not peer or not ack_dir:
        pytest.skip("set RX BDF, PAUSE_TX_PEER_MAC and PAUSE_ACK_DIR for wire TX verification")
    import daqiri as d
    affinity = os.sched_getaffinity(0)
    cpus = sorted(affinity)
    assert len(cpus) >= 4
    config = _config(bdf, "shared", "host_pinned")
    cfg = config["daqiri"]["cfg"]
    cfg["memory_regions"].append(dict(name="TX", kind="host_pinned", affinity=0,
                                       num_bufs=512, buf_size=512))
    cfg["interfaces"][0]["tx"] = {"queues": [dict(name="tx", id=0, batch_size=8,
        cpu_core=cpus[3], poll_mode="indirect", memory_regions=["TX"])]}
    local = next(Path(f"/sys/bus/pci/devices/{bdf}/net").glob("*/address")).read_text().strip()
    assert d.daqiri_init(config) == d.Status.SUCCESS
    try:
        assert d.pause_rx() == d.Status.SUCCESS
        token = int.from_bytes(os.urandom(4), "big")
        ack = os.urandom(8).hex()
        marker = dict(token=token, count=2048, ack=ack)
        print("RX_PAUSE_TX_READY " + json.dumps(marker), flush=True)
        ready = Path(ack_dir) / ack
        deadline = time.monotonic() + 15
        while not ready.exists() and time.monotonic() < deadline:
            time.sleep(.001)
        assert ready.exists(), "peer capture was not ready"
        for first in range(0, 2048, 8):
            assert d.pause_rx() == d.Status.SUCCESS
            burst = d.create_tx_burst_params()
            assert burst is not None
            d.set_header(burst, 0, 0, 8, 1)
            deadline = time.monotonic() + 3
            while not d.is_tx_burst_available(burst) and time.monotonic() < deadline:
                time.sleep(.0001)
            if not d.is_tx_burst_available(burst):
                d.free_tx_metadata(burst)
                pytest.fail("TX stopped making progress while RX was paused")
            assert d.get_tx_packet_burst(burst) == d.Status.SUCCESS
            for index in range(8):
                payload = struct.pack("!4sIII", b"P382", token, 9, first + index)
                udp = struct.pack("!HHHH", 49000, 49010, 8 + len(payload), 0)
                ipv4 = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp) + len(payload),
                    0, 0, 64, 17, 0, socket.inet_aton("192.0.2.1"), socket.inet_aton("192.0.2.2"))
                total = sum(struct.unpack("!10H", ipv4))
                while total >> 16:
                    total = (total & 0xffff) + (total >> 16)
                ipv4 = ipv4[:10] + struct.pack("!H", (~total) & 0xffff) + ipv4[12:]
                ethernet = bytes.fromhex(peer.replace(":", "") + local.replace(":", "")) + b"\x08\x00"
                frame = (ethernet + ipv4 + udp + payload).ljust(60, b"\0")
                ctypes.memmove(d.get_packet_ptr(burst, index), frame, len(frame))
                assert d.set_packet_lengths(burst, index, [len(frame)]) == d.Status.SUCCESS
            assert d.send_tx_burst(burst) == d.Status.SUCCESS
        delivered = Path(ack_dir) / (ack + ".done")
        deadline = time.monotonic() + 15
        while not delivered.exists() and time.monotonic() < deadline:
            time.sleep(.001)
        assert delivered.exists(), "peer did not verify every transmitted packet"
        assert d.pause_rx() == d.Status.SUCCESS
        print("RX_PAUSE_TX_RESULT " + json.dumps(dict(sent=2048, token=token)), flush=True)
    finally:
        d.shutdown()
        os.sched_setaffinity(0, affinity)


if __name__ == "__main__":
    import sys
    if sys.argv[1] == "--send":
        send_series(sys.argv[2], sys.argv[3], int(sys.argv[4]),
                    *(int(v) for v in sys.argv[5:]))
    elif sys.argv[1] == "--capture":
        capture_series(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    else:
        raise SystemExit("expected --send or --capture")
