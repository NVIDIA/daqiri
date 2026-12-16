/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <infiniband/verbs.h>
#include <infiniband/mlx5dv.h>

#include <cuda_runtime.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/engine.h"
#include <daqiri/daqiri.h>

#include "src/daqiri_ring.h"
#include "src/daqiri_pool.h"
#include "shared_tx.h"

namespace daqiri::detail {
struct RawVerbsApi;
}

namespace daqiri {

// ---- GPU packet reordering (mirrors the DPDK reorder path, on MPRQ RX) ----
// One output buffer in the reorder output pool. The kernel reorders a batch of
// input packets into `ptr`; `event` fires when the copy completes, at which
// point the source strides (src_wqe/src_strd) are released.
struct IbvReorderOutBuf {
  uint8_t* ptr = nullptr;
  bool consumer_done = true;
  bool event_complete = true;
  cudaEvent_t event = nullptr;
  uint64_t* h_batch_id = nullptr;
  uint64_t* d_batch_id = nullptr;
  uint64_t* h_received_bitmap = nullptr;
  uint64_t* d_received_bitmap = nullptr;
  uint32_t bitmap_word_count = 0;
  std::vector<uint16_t> src_wqe;
  std::vector<uint16_t> src_strd;
  uint32_t src_count = 0;
};

// One reorder plan (one ReorderConfig mapped to this queue). Accumulates input
// packets until packets_per_batch, then launches the reorder kernel.
struct IbvReorderPlan {
  ReorderConfig cfg;
  uint16_t port_id = 0;
  uint16_t queue_id = 0;
  uint32_t packets_per_batch = 0;
  uint32_t copy_source_offset = 0;
  uint32_t slot_stride = 0;
  bool data_type_conversion = false;
  int cuda_device_id = 0;
  CUcontext cuda_context = nullptr;
  cudaStream_t stream = nullptr;
  void** d_input_ptrs = nullptr;
  std::vector<IbvReorderOutBuf> out_bufs;
  size_t next_out = 0;
  // Accumulation for the in-progress batch.
  std::vector<void*> acc_ptrs;
  std::vector<uint16_t> acc_wqe;
  std::vector<uint16_t> acc_strd;
  uint32_t acc_input_payload_len = 0;
  uint32_t acc_output_payload_len = 0;
  uint64_t first_packet_ns = 0;
  uint64_t timeout_ns = 0;
};

struct IbvReorderState {
  bool enabled = false;
  std::vector<IbvReorderPlan> plans;
  std::unordered_map<FlowId, size_t> flow_to_plan;
  std::deque<BurstParams*> ready;
  std::mutex lock;
};

// Per-output-burst context (held in burst->custom_pkt_data) for a reordered
// burst handed to the application.
struct IbvReorderBurstCtx {
  IbvReorderState* state = nullptr;
  IbvReorderPlan* plan = nullptr;
  size_t out_idx = 0;
  std::array<void*, 1> pkt_ptrs{};
  std::array<uint32_t, 1> pkt_lens{};
  ReorderBurstInfo info{};
  std::vector<uint64_t> missing_bitmap;
  const uint64_t* h_received_bitmap = nullptr;
  const uint64_t* h_batch_id = nullptr;
  bool released = false;
  std::atomic<uint64_t>* outstanding_outputs = nullptr;
};

// ---- First-DMA hardware reorder ------------------------------------------
// A hardware plan replaces one public RX queue with private RQs, one per
// (batch, sequence) destination.  Every private RQ scatters the fixed header
// into a null MR and the payload directly into its final aggregate slot.  The
// application still sees one logical DAQIRI queue and one aggregate
// BurstParams notification per completed batch.
enum class IbvDirectBatchState : uint8_t {
  RECEIVING,
  QUIESCING,
  READY_PENDING,
  READY,
  OWNED,
  REARMING,
};

struct IbvDirectReorderPlan;

struct IbvDirectDestination {
  uint32_t destination = 0;
  uint64_t wq_offset = 0;
  uint64_t dbr_offset = 0;
  uint8_t* wq = nullptr;
  uint32_t* dbr = nullptr;
  struct mlx5dv_devx_obj* rq_obj = nullptr;
  struct mlx5dv_devx_obj* tir_obj = nullptr;
  struct mlx5dv_dr_action* dest_action = nullptr;
  uint32_t rqn = 0;
  uint32_t producer = 0;
  uint32_t consumer = 0;
};

struct IbvDirectBatchSlot {
  IbvDirectReorderPlan* plan = nullptr;
  uint32_t batch_id = 0;
  uint32_t remaining = 0;
  std::vector<uint64_t> seen;
  std::vector<uint64_t> missing_bitmap;
  uint64_t first_packet_ns = 0;
  uint32_t quiesce_cq_ci = 0;
  bool rqs_reset = false;
  std::atomic<IbvDirectBatchState> state{IbvDirectBatchState::RECEIVING};
  BurstParams burst{};
  std::array<void*, 1> pkt_ptrs{};
  std::array<uint32_t, 1> pkt_lens{};
  ReorderBurstInfo info{};
};

struct IbvDirectFlexSample {
  // Aligned four-byte sample offset from the start of the UDP payload.
  uint16_t parser_offset = 0;
  uint32_t sample_field_id = 0;
};

struct IbvDirectReorderPlan {
  ReorderConfig cfg;
  uint16_t port_id = 0;
  uint16_t queue_id = 0;
  uint32_t packets_per_batch = 0;
  uint32_t batch_count = 0;
  uint32_t destination_count = 0;
  // Hardware routes the low bits needed to address the finite output ring.
  uint16_t sequence_match_bit_offset = 0;
  uint8_t sequence_match_bit_width = 0;
  uint16_t batch_match_bit_offset = 0;
  uint8_t batch_match_bit_width = 0;
  uint32_t header_bytes = 0;
  uint32_t packet_size = 0;
  // Keep a cyclic WQ for firmware compatibility, but expose only one credit
  // per destination until the application releases the owning batch.
  uint32_t rq_depth = 64;
  uint64_t timeout_ns = 0;
  MemoryKind output_kind = MemoryKind::INVALID;
  int cuda_device_id = 0;
  bool gpu_flush_required = false;
  uint8_t* output_base = nullptr;
  uint32_t output_lkey = 0;
  uint32_t pdn = 0;
  size_t output_buffer_stride = 0;
  struct ibv_mr* null_mr = nullptr;

  void* wq_memory = nullptr;
  size_t wq_memory_bytes = 0;
  size_t wq_block_bytes = 0;
  struct mlx5dv_devx_umem* wq_umem = nullptr;
  std::vector<std::unique_ptr<IbvDirectDestination>> destinations;
  std::vector<std::unique_ptr<IbvDirectBatchSlot>> batches;
  std::deque<uint32_t> pending_ready;

  struct mlx5dv_devx_obj* parser_node = nullptr;
  std::vector<IbvDirectFlexSample> samples;

  uint64_t packets = 0;
  uint64_t placements = 0;
  uint64_t completed_batches = 0;
  uint64_t timed_out_batches = 0;
  uint64_t dropped_batches = 0;
  uint64_t duplicate_packets = 0;
  uint64_t malformed_packets = 0;
  uint64_t cq_errors = 0;
  uint64_t tag_errors = 0;
  uint64_t wqe_errors = 0;
  uint64_t ownership_violations = 0;
  uint64_t ring_full_retries = 0;
  std::atomic<uint64_t> reposts{0};
};

/**
 * @brief Per-queue striding-RQ (MPRQ) receive context.
 *
 * One large memory region is carved into `num_wqe` stride regions; each region
 * is posted as a single recv WQE on the striding RQ. The NIC DMAs many packets
 * into each region, strided by `stride_size`, and the CQ reports one CQE per
 * packet carrying its stride count and byte length. Packet pointers are pure
 * arithmetic into the region (no per-packet allocation), and a region is
 * reposted only once every stride in it has been consumed AND released by the
 * application -- this per-WQE reclaim replaces the DPDK per-mbuf free.
 */
struct IbvRxQueue {
  std::atomic<ResourceState> state{ResourceState::CREATING};
  std::atomic<uint64_t> active_users{0};
  int if_idx = 0;
  int port_id = -1;
  int queue_id = -1;
  int cpu_core = -1;
  int batch_size = 1;
  uint64_t timeout_us = 0;
  QueuePollMode poll_mode = QueuePollMode::INDIRECT;
  int num_segs = 1;
  int split_boundary = 0;
  // Flow id reported for packets on this queue. When a single configured flow
  // steers to this queue, get_packet_flow_id returns its id (per-queue fallback
  // for the flow_tag/MARK the DPDK backend used).
  FlowId flow_id = 0;

  // When false, a DevX *regular* (cyclic) RQ is used instead of MPRQ: one WQE
  // per packet, each WQE a multi-segment scatter list. Selected for physical HDS
  // (header -> CPU MR, payload -> GPU MR) or multi-region queues, which MPRQ's
  // single-stride scatter can't express. Slower than MPRQ (1 WQE+CQE/packet).
  bool striding = true;

  // Striding-RQ geometry.
  uint32_t stride_size = 0;      // bytes per stride
  uint32_t strides_per_wqe = 0;  // strides in one WQE / region
  uint32_t num_wqe = 0;          // number of stride regions / outstanding WQEs
  uint32_t region_size = 0;      // strides_per_wqe * stride_size
  uint8_t two_byte_shift = 0;    // mlx5 2-byte L3 alignment pad

  // RQ WQE geometry (set in devx_create_rq): striding -> 32 B mlx5_wqe_mprq
  // (data seg at +16); regular -> num_segs*16 B of data segs at offset 0.
  uint32_t wqe_stride = 0;    // WQE byte size in the WQ ring
  uint32_t wqe_dseg_off = 0;  // offset of the first data segment within a WQE

  // Backing memory region(s). The striding path uses the single mr_base/lkey;
  // the regular path scatters across `regions` (one data seg per region, in
  // order). Scatter lengths are configured buf_size values; slot_size retains
  // allocation padding. HDS is the two-region CPU-header/GPU-payload case.
  struct RxRegion {
    uint8_t* base = nullptr;
    uint32_t lkey = 0;
    uint32_t slot_size = 0;  // per-packet buffer stride within the region
    uint32_t seg_len = 0;    // scatter length for this region's data seg
  };
  std::vector<RxRegion> regions;
  std::vector<struct ibv_mr*> registrations;
  std::vector<std::string> mr_names;  // configured MR list for this queue
  std::string mr_name;
  uint8_t* mr_base = nullptr;  // base VA of the stride pool (striding path)
  uint32_t lkey = 0;

  // ibverbs/mlx5dv objects.
  struct ibv_context* ctx = nullptr;
  struct ibv_pd* pd = nullptr;
  struct ibv_cq* cq = nullptr;
  struct ibv_wq* wq = nullptr;  // verbs (non-striding / legacy) path
  struct ibv_rwq_ind_table* ind_table = nullptr;
  struct ibv_qp* qp = nullptr;

  // DevX MPRQ objects (striding path). The RQ + its WQE ring/doorbell are built
  // by hand; a direct TIR + mlx5dv_dr rule steer matching traffic to the RQ.
  struct mlx5dv_devx_uar* devx_uar = nullptr;
  struct mlx5dv_devx_obj* cq_obj = nullptr;  // DevX CQ (striding path)
  void* cq_buf = nullptr;                    // CQ buffer + dbr (single umem)
  struct mlx5dv_devx_umem* cq_umem = nullptr;
  void* wq_buf = nullptr;  // RQ WQE ring (one scatter seg/WQE)
  struct mlx5dv_devx_umem* wq_umem = nullptr;
  uint32_t* rq_dbr = nullptr;  // RQ doorbell record
  struct mlx5dv_devx_umem* dbr_umem = nullptr;
  struct mlx5dv_devx_obj* td_obj = nullptr;
  uint32_t td_num = 0;
  struct mlx5dv_devx_obj* rq_obj = nullptr;
  uint32_t rqn = 0;
  struct mlx5dv_devx_obj* tir_obj = nullptr;
  uint32_t rq_pi = 0;  // RQ producer index (WQEs posted)
  struct mlx5dv_dr_domain* dr_domain = nullptr;
  struct mlx5dv_dr_table* dr_table = nullptr;
  struct mlx5dv_dr_matcher* dr_matcher = nullptr;
  struct mlx5dv_dr_rule* dr_rule = nullptr;
  struct mlx5dv_dr_action* dr_action = nullptr;

  // Direct mlx5dv views (we own the CQ consumer index; rdma-core owns the RQ).
  struct mlx5dv_cq dv_cq {};
  uint32_t cq_ci = 0;  // CQ consumer index (monotonic)
  bool realtime_timestamps = false;

  // Per-WQE stride accounting for the reclaim path. Indexed by WQE/region.
  std::vector<uint32_t> consumed_strides;  // strides handed to the app (verbs path)
  std::vector<uint32_t> released_strides;  // strides freed by the app (verbs path)
  // DevX path: strides freed per region, fetch_add'd by both the app (data
  // frees) and the poller (filler frees); drained by the queue's active poller.
  std::unique_ptr<std::atomic<uint32_t>[]> freed_strides;
  uint32_t cur_wqe = 0;              // region currently being filled
  uint32_t cur_consumed = 0;         // strides consumed in cur_wqe
  std::atomic<uint64_t> reposts{0};  // diagnostic: WQE reposts
  std::atomic<uint64_t> outstanding_strides{0};  // published in RX bursts
  std::atomic<uint64_t> outstanding_reorder_outputs{0};

  // Indirect-mode app-facing burst ring (worker enqueues, get_rx_burst dequeues).
  daqiri::Ring* ring = nullptr;

  // Direct polling transfers CQ ownership to the get_rx_burst caller. Only one
  // caller may poll a queue at a time; frees remain safe from other threads via
  // freed_strides' atomic counters.
  std::atomic<uint64_t> direct_poll_owner{0};
  std::atomic<uint64_t> direct_poll_conflicts{0};

  // Optional GPU reordering state for this queue.
  std::unique_ptr<IbvReorderState> reorder;

  // Optional first-DMA hardware reorder state.  Mutually exclusive with the
  // software/GPU reorder state above.
  std::unique_ptr<IbvDirectReorderPlan> direct_reorder;

  // In-progress burst accumulator (kept in the queue, not on the worker stack,
  // so one poller thread can round-robin several queues and hold a partial
  // burst per queue between passes).
  BurstParams* cur_burst = nullptr;
  int cur_n = 0;
  uint32_t cur_strides = 0;
  uint64_t last_flush_tsc = 0;
  uint64_t dbg_cqe = 0, dbg_data = 0, dbg_filler = 0, dbg_err = 0;
  // Opt-in CQE compression. zip_* describe the compressed session currently
  // being decoded (zip_cnt == 0 when none); cq_ci stays on the session header
  // until every mini-CQE is consumed so the CQ doorbell never releases slots
  // that still hold mini-CQE arrays.
  bool cqe_compression = false;
  uint32_t zip_start = 0;
  uint32_t zip_cnt = 0;
  uint32_t zip_ai = 0;
  uint32_t zip_tag = 0;
  uint64_t zip_ts = 0;
  uint64_t compressed_sessions = 0;
  uint64_t compressed_cqes = 0;
  // App-ring-full drops: the worker assembled a burst but get_rx_burst wasn't
  // draining fast enough, so the burst was dropped (strides released, metadata
  // returned). Worker-written, read by print_stats.
  uint64_t ring_full_bursts = 0;
  uint64_t ring_full_pkts = 0;

  // Worker thread + lifecycle. With multiple queues sharing a cpu_core, only the
  // group's leader queue owns the thread; the rest are serviced by it.
  std::thread worker;
  std::atomic<bool> running{false};
};

/**
 * @brief Per-queue raw-packet TX context.
 *
 * The TX memory region is carved into fixed-size cyclic slots. The application
 * fills allocated slots and send_tx_burst posts their WQEs. Indirect queues use
 * a completion worker; single-packet direct queues do posting and completion
 * reclaim on their owner thread. No per-packet memory allocation.
 */
struct IbvTxQueue {
  std::atomic<ResourceState> state{ResourceState::CREATING};
  std::atomic<uint64_t> active_users{0};
  int port_id = -1;
  int queue_id = -1;
  QueuePollMode poll_mode = QueuePollMode::INDIRECT;
  int cpu_core = -1;
  int batch_size = 1;
  int num_segs = 1;
  // One TX region per packet segment. Single-region (normal) TX uses region 0
  // only; multi-segment TX gathers segment s from regions[s], each with its own
  // lkey. HDS is the two-region CPU-header/GPU-payload case. mr_base/lkey/slot_size
  // mirror region 0.
  struct TxRegion {
    uint8_t* base = nullptr;
    uint32_t lkey = 0;
    uint32_t slot_size = 0;
  };
  std::vector<TxRegion> regions;
  std::vector<struct ibv_mr*> registrations;
  std::vector<std::string> mr_names;
  std::string mr_name;
  uint8_t* mr_base = nullptr;
  uint32_t lkey = 0;
  uint32_t slot_size = 0;
  uint32_t num_slots = 0;
  struct ibv_context* ctx = nullptr;
  struct ibv_pd* pd = nullptr;
  struct ibv_cq* cq = nullptr;
  struct ibv_qp* qp = nullptr;
  // Direct mlx5 SQ access (build send WQEs by hand, ring the BlueFlame
  // doorbell -- bypasses ibv_post_send's per-WR overhead).
  struct mlx5dv_qp dv_qp {};
  struct mlx5dv_cq dv_txcq {};
  uint32_t sqn = 0;
  uint64_t sq_pi = 0;  // monotonic SQ producer (WQEBB units)
  uint64_t sq_completed = 0;
  uint32_t sq_capacity_wqebbs = 0;
  uint32_t bf_offset = 0;  // toggles between 0 and bf.size each doorbell
  // Direct, one-segment pinned-CPU-memory queues may embed small frames in the WQE.
  // The mlx5 QP must be created with matching inline capacity first.
  bool cpu_inline_enabled = false;
  uint32_t max_inline_data = 0;
  uint32_t tx_cq_ci = 0;  // TX CQ consumer index
  // Slots are handed out cyclically and posted/completed in order, so the whole
  // free/in-flight lifecycle is two counters instead of rings (slot k lives at
  // mr_base + (k % num_slots) * slot_size). alloc_head is owned by the app fill
  // thread; completed_tail is advanced by the TX worker or direct caller. In flight =
  // alloc_head - completed_tail, which must stay <= num_slots.
  uint64_t alloc_head = 0;
  std::atomic<uint64_t> completed_tail{0};
  // Accurate send scheduling (wait-on-time): a scheduled packet emits a WAIT
  // WQE before its send WQE, so a WQEBB index no longer maps 1:1 to a slot.
  // A WQE may span multiple WQEBBs, so packet-slot and SQ-credit completion
  // progress are tracked independently at each WQE's first WQEBB.
  std::vector<uint64_t> wqe_slot_cum;
  std::vector<uint64_t> wqe_wqebb_cum;
  // Only requested SENDs carry an ID. WAIT/NOP and untracked SENDs carry zero.
  std::vector<TxTimestampId> wqe_timestamp_ids;
  uint64_t slots_posted = 0;
  uint64_t last_signaled_slots = 0;
  bool accurate_send = false;    // request wall-clock CQ for timed transmission
  bool send_scheduling = false;  // HCA wait_on_time present + real-time clock
  uint64_t rt_timemask = 0;      // wait segment comparison mask
  bool empw_enabled = false;
  // Hand-off-ring-full drops: send_tx_burst couldn't enqueue (TX worker behind),
  // so the burst was dropped and its slots rolled back. App-thread-written.
  uint64_t handoff_drop_bursts = 0;
  uint64_t handoff_drop_pkts = 0;
  // Direct mode has no handoff worker. One caller thread owns the queue and may
  // have exactly one allocated-but-unposted packet at a time.
  std::atomic<uint64_t> direct_owner{0};
  BurstParams* direct_pending = nullptr;
  // The indirect worker may stop while an oldest dequeued burst is waiting
  // for SQ credits. Preserve it across worker regrouping; it cannot be rolled
  // back independently from newer allocations still queued behind it.
  BurstParams* worker_pending = nullptr;
  uint64_t worker_pending_wqebbs = 0;
  std::atomic<uint64_t> direct_conflicts{0};
  uint64_t direct_no_space = 0;
  uint64_t full_bf_wqebbs = 0;
  uint64_t inline_wqes = 0;
  uint64_t direct_cq_polls = 0;
  uint64_t direct_signaled_wqes = 0;
  uint64_t direct_drain_nops = 0;
  // tx_eth_src offload: when set, set_eth_header stamps the port's MAC as the
  // Ethernet source so the application doesn't have to supply it.
  bool insert_eth_src = false;
  uint8_t eth_src[6] = {0};
  daqiri::Ring* send_ring = nullptr;  // bursts handed off for posting
  std::thread compl_worker;
  std::atomic<bool> running{false};
  // Optional ownership state; keep the cyclic queue fields at their existing offsets.
  std::unique_ptr<detail::SharedTxState> shared_tx;
};

/**
 * @brief Pure-ibverbs raw-ethernet backend using a Mellanox/mlx5 Multi-Packet
 * (striding) Receive Queue.
 *
 * Selected via `stream_type: raw` + `engine: ibverbs`. Removes the per-packet
 * rte_mbuf allocation/free overhead of the DPDK backend: packets DMA into one
 * large pre-posted buffer strided by a fixed amount; RX only advances an index,
 * and reclaim happens per-WQE (one repost amortized over many packets).
 *
 * DPDK EAL is still initialized because the worker->app burst handoff reuses
 * rte_ring/rte_mempool (same as the RDMA backend); the NIC itself is driven
 * entirely through ibverbs/mlx5dv.
 */
class IbverbsEngine : public Engine {
 public:
  IbverbsEngine() = default;
  ~IbverbsEngine() override;

  bool set_config_and_initialize(const NetworkConfig& cfg) override;
  void initialize() override;
  void run() override;

  // Packet / segment accessors
  void* get_packet_ptr(BurstParams* burst, int idx) override;
  uint32_t get_packet_length(BurstParams* burst, int idx) override;
  void* get_segment_packet_ptr(BurstParams* burst, int seg, int idx) override;
  uint32_t get_segment_packet_length(BurstParams* burst, int seg, int idx) override;
  FlowId get_packet_flow_id(BurstParams* burst, int idx) override;
  Status get_packet_rx_timestamp(BurstParams* burst, int idx, uint64_t* timestamp_ns) override;
  Status request_packet_tx_timestamp(BurstParams* burst, int idx, TxTimestampId* id) override;
  Status get_packet_tx_timestamp(TxTimestampId id, uint64_t* timestamp_ns) override;
  Status release_tx_timestamp(TxTimestampId id) override;
  void* get_packet_extra_info(BurstParams* burst, int idx) override;

  // TX construction / header fill (implemented in the TX milestone)
  Status get_tx_packet_burst(BurstParams* burst) override;
  Status get_tx_packet_burst_checked(BurstParams* burst) override;
  Status resolve_pcap_replay_target(const PcapReplayOptions& options, PcapReplayTarget& target,
                                    std::string& error) override;
  Status resolve_ipv4_mac(int port, uint32_t dst_host, char* mac, uint32_t timeout_ms) override;
  Status set_eth_header(BurstParams* burst, int idx, char* dst_addr) override;
  Status set_ipv4_header(BurstParams* burst, int idx, int ip_len, uint8_t proto,
                         unsigned int src_host, unsigned int dst_host) override;
  Status set_udp_header(BurstParams* burst, int idx, int udp_len, uint16_t src_port,
                        uint16_t dst_port) override;
  Status set_udp_payload(BurstParams* burst, int idx, void* data, int len) override;
  bool is_tx_burst_available(BurstParams* burst) override;
  Status set_packet_lengths(BurstParams* burst, int idx,
                            const std::initializer_list<int>& lens) override;
  Status set_packet_tx_time(BurstParams* burst, int idx, uint64_t time) override;

  // Free family
  void free_all_segment_packets(BurstParams* burst, int seg) override;
  Status clone_tx_burst(const BurstParams* source, uint32_t shared_segment_mask,
                        BurstParams** clone) override;
  void free_all_packets(BurstParams* burst) override;
  void free_packet_segment(BurstParams* burst, int seg, int pkt) override;
  void free_packet(BurstParams* burst, int pkt) override;
  void free_rx_burst(BurstParams* burst) override;
  void free_tx_burst(BurstParams* burst) override;
  void free_rx_metadata(BurstParams* burst) override;
  void free_tx_metadata(BurstParams* burst) override;

  // Burst retrieval / submission
  Status get_rx_burst(BurstParams** burst, int port, int q) override;
  Status get_rx_burst(BurstParams** burst, int port) override;
  Status send_tx_burst(BurstParams* burst) override;
  Status send_tx_burst(EndpointId endpoint_id, uint16_t queue_id, BurstParams* burst) override;
  Status add_endpoint(const RawUdpEndpointConfig& config, EndpointId* endpoint_id) override;
  Status get_endpoint_id(const std::string& name, EndpointId* endpoint_id) override;
  Status delete_endpoint(EndpointId endpoint_id) override;
  Status delete_endpoint(const std::string& name) override;
  Status wait_for_tx_idle(uint32_t timeout_ms) override;
  BurstParams* create_tx_burst_params() override;
  uint64_t get_burst_tot_byte(BurstParams* burst) override;

  // Control / stats
  Status get_mac_addr(int port, char* mac) override;
  Status drop_all_traffic(int port) override;
  Status allow_all_traffic(int port) override;
  Status add_rx_flow_async(int port, const FlowRuleConfig& flow, FlowOpId* op_id) override;
  Status add_rx_flows_async(int port, const std::vector<FlowRuleConfig>& flows,
                            FlowOpId* op_id) override;
  Status delete_flow_async(FlowId flow_id, FlowOpId* op_id) override;
  Status poll_flow_op(FlowOpResult* result) override;
  Status pause_rx() override;
  Status resume_rx() override;
  Status add_memory_region_async(const MemoryRegionConfig& config,
                                 const ExternalMemoryRegion* binding, ResourceOpId* op_id) override;
  Status delete_memory_region_async(const std::string& name, ResourceOpId* op_id) override;
  Status add_rx_queue_async(int port, const RxQueueConfig& config, ResourceOpId* op_id) override;
  Status delete_rx_queue_async(int port, int queue_id, ResourceOpId* op_id) override;
  Status add_tx_queue_async(int port, const TxQueueConfig& config, ResourceOpId* op_id) override;
  Status delete_tx_queue_async(int port, int queue_id, ResourceOpId* op_id) override;
  Status poll_resource_op(ResourceOpResult* result) override;
  uint16_t get_num_rx_queues(int port_id) const override;
  bool validate_config() const override;
  void shutdown() override;
  void print_stats() override;

  // GPU reorder hooks
  Status set_reorder_cuda_stream(const std::string& interface_name, const std::string& reorder_name,
                                 cudaStream_t stream) override;
  Status get_reorder_burst_info(BurstParams* burst, ReorderBurstInfo* info) override;
  Status get_reorder_missing_info(BurstParams* burst, ReorderMissingInfo* info) override;

 private:
  friend class IbverbsEngineTxTestPeer;
  friend class IbverbsEngineRxTestPeer;

  const detail::RawVerbsApi* verbs_ = nullptr;
  struct TxTimestampRequest {
    IbvTxQueue* queue = nullptr;
    Status status = Status::NOT_READY;
    uint64_t timestamp_ns = 0;
  };
  static constexpr size_t kMaxTxTimestampRequests = 4096;
  std::mutex tx_timestamp_mutex_;
  std::unordered_map<TxTimestampId, TxTimestampRequest> tx_timestamp_requests_;
  void finish_tx_timestamp(TxTimestampId id, Status status, uint64_t timestamp_ns = 0);
  void fail_tx_timestamps(BurstParams* burst);
  void fail_queue_tx_timestamps(IbvTxQueue& q);
  struct PortSteering;

  bool use_hugepage_arenas() const override {
    return true;
  }

  static constexpr uint32_t kMaxEndpointSlots = 4096;

  struct EndpointFastPath {
    UDPIPV4Pkt header_template{};
    uint32_t mtu = 0;
    uint16_t port_id = 0;
  };

  struct alignas(64) EndpointSlot {
    std::atomic<EndpointId> published_id{INVALID_ENDPOINT_ID};
    std::atomic<uint32_t> readers{0};
    uint32_t generation = 0;
    uint32_t mtu = 0;
    uint16_t port_id = 0;
    UDPIPV4Pkt header_template{};
  };
  static_assert(sizeof(EndpointSlot) == 64);

  mutable std::mutex endpoint_mutex_;
  EndpointSlot* endpoint_slots_ = nullptr;
  std::vector<uint32_t> free_endpoint_slots_;
  std::vector<std::string> endpoint_slot_names_;
  std::unordered_map<std::string, EndpointId> endpoint_names_;

  bool initialize_endpoint_slots();
  void destroy_endpoint_slots();
  bool snapshot_endpoint(EndpointId endpoint_id, EndpointFastPath* endpoint) const;
  Status delete_endpoint_locked(EndpointId endpoint_id);

  // ---- bring-up ----
  struct ibv_context* open_device_for_interface(const InterfaceConfig& intf);
  Status enable_hw_loopback(struct ibv_context* ctx, struct ibv_pd* pd);
  Status setup_rx_queue(IbvRxQueue& q, const InterfaceConfig& intf, const RxQueueConfig& qcfg);
  Status register_rx_mr(IbvRxQueue& q);      // ibv_reg_mr (CPU); dmabuf later
  Status create_striding_rq(IbvRxQueue& q);  // verbs WQ + ind table + raw QP
  Status post_all_wqes(IbvRxQueue& q);
  Status repost_wqe(IbvRxQueue& q, uint32_t wqe_idx);

  // DevX striding-RQ (real MPRQ) path.
  Status create_striding_rq_devx(IbvRxQueue& q);
  Status create_regular_rq(IbvRxQueue& q);  // non-striding DevX RQ (multi-SGE / HDS)
  Status devx_create_cq(IbvRxQueue& q);
  Status devx_create_rq(IbvRxQueue& q, uint32_t stride_log, uint32_t strides_log);
  Status devx_create_tir(IbvRxQueue& q);  // also creates q.dr_action (dest TIR)
  // Per-port flow steering: one shared mlx5dv_dr domain+table per port, with a
  // matcher+rule per configured flow pointing at the target queue's TIR (or a
  // single catch-all rule -> the only queue when no flows are configured).
  // Installed once, after all RX queues on every port are set up.
  Status install_port_flows();
  Status install_tx_flows();
  // Probe HCA caps for accurate-send-scheduling (wait-on-time) support. Logs
  // wait_on_time + device_frequency_khz and returns true when the WAIT-WQE TX
  // scheduling path is usable (wait_on_time + real-time clock).
  bool probe_send_scheduling(struct ibv_context* ctx);
  bool probe_flex_parser(struct ibv_context* ctx);
  // Create a flex-parser (parse-graph) node anchored at `arc_node` (entered when
  // that node's transition value equals `compare_value`) that samples 4 bytes at
  // `offset`; returns the DevX object and the device-assigned sample field id
  // (used in the misc4 match parameters). Used for both flex-item matching
  // (anchor UDP, compare = udp dst port) and ipv4_len matching (anchor MAC,
  // compare = IPv4 ethertype, sampling the IPv4 header's total_length field).
  struct mlx5dv_devx_obj* create_flex_parser_node(struct ibv_context* ctx, uint8_t arc_node,
                                                  uint16_t compare_value, uint16_t offset,
                                                  uint32_t* out_sample_id);
  // Create the per-port eCPRI parse-graph node: anchored at MAC on the eCPRI
  // EtherType (0xAEFE) with two 4-byte samples -- offset 0 (common header, the
  // message type) and offset 4 (message body, the pc_id/rtc_id). Returns the
  // DevX object and the two device-assigned sample field ids.
  struct mlx5dv_devx_obj* create_ecpri_parser_node(struct ibv_context* ctx,
                                                   uint32_t* out_type_sample_id,
                                                   uint32_t* out_id_sample_id);
  void devx_build_wqe(IbvRxQueue& q, uint32_t wqe_idx);  // write one RQ WQE
  void devx_ring_rq_doorbell(IbvRxQueue& q);
  void devx_advance_producer(IbvRxQueue& q);  // poller-owned: refill freed regions
  void devx_destroy(IbvRxQueue& q);

  // ---- GPU reorder ----
  Status init_reorder(IbvRxQueue& q, const InterfaceConfig& intf, const RxQueueConfig& qcfg);
  Status reorder_get_rx(IbvRxQueue& q, BurstParams** burst);  // reorder path of get_rx_burst
  void reorder_poll_events(IbvRxQueue& q,
                           IbvReorderPlan& plan);             // free sources of finished batches
  void reorder_process_raw(IbvRxQueue& q, BurstParams* raw);  // route + accumulate + flush
  Status reorder_flush_batch(IbvRxQueue& q, IbvReorderPlan& plan, bool timeout_flush,
                             BurstParams** out);
  void reorder_release_output(BurstParams* burst);  // free a delivered reordered burst
  void reorder_cleanup(IbvRxQueue& q);

  // ---- first-DMA hardware reorder ----
  Status init_direct_reorder(IbvRxQueue& q, const InterfaceConfig& intf, const RxQueueConfig& qcfg);
  Status create_direct_reorder_resources(IbvRxQueue& q, IbvDirectReorderPlan& plan);
  Status create_direct_destination(IbvRxQueue& q, IbvDirectReorderPlan& plan, uint32_t destination);
  Status install_direct_reorder_flows(IbvRxQueue& q, const InterfaceConfig& intf,
                                      PortSteering& steering);
  struct mlx5dv_devx_obj* create_direct_reorder_parser(struct ibv_context* ctx,
                                                       uint16_t udp_dst_port,
                                                       std::vector<IbvDirectFlexSample>* samples);
  void direct_poll_queue(IbvRxQueue* q);
  void direct_publish_ready(IbvRxQueue& q, IbvDirectReorderPlan& plan);
  bool direct_set_batch_rq_state(IbvRxQueue& q, IbvDirectBatchSlot& batch, uint8_t current_state,
                                 uint8_t new_state);
  bool direct_rearm_reset_batch(IbvRxQueue& q, IbvDirectBatchSlot& batch);
  void direct_release_output(BurstParams* burst);
  void direct_cleanup(IbvRxQueue& q);

  // ---- RX hot path ----
  // One poller thread services a group of RX queues that share a cpu_core,
  // round-robin. rx_poll_queue does one bounded pass over a single queue's CQ.
  void rx_worker(std::vector<IbvRxQueue*> group);
  Status rx_poll_queue(IbvRxQueue* q, BurstParams** direct_burst = nullptr);
  bool rx_alloc_burst(IbvRxQueue* q);  // grab a metadata burst into q->cur_burst
  BurstParams* rx_finish_burst(IbvRxQueue* q);
  void rx_flush_burst(IbvRxQueue* q);  // enqueue q->cur_burst to the app ring
  // Release `strd` strides belonging to `wqe_idx`; repost the region if fully
  // released. This is the per-burst free hot path.
  void release_strides(IbvRxQueue& q, uint32_t wqe_idx, uint32_t strd, bool tracked_packet = true);
  // Releases a burst's packets, coalescing consecutive packets from the same WQE
  // into one atomic update.
  void release_stride_runs(IbvRxQueue& q, const uint16_t* wqe_arr, const uint16_t* strd_arr,
                           size_t num);

  // ---- TX path ----
  bool initialize_burst_pools();
  Status validate_shared_tx_burst(const IbvTxQueue& q, const BurstParams* burst) const;
  Status clone_shared_tx_burst(IbvTxQueue& q, const BurstParams* source, uint32_t mask,
                               BurstParams** clone);
  bool shared_mr_conflict(const std::vector<std::string>& names, bool shared) const;
  Status setup_tx_queue(IbvTxQueue& q, const InterfaceConfig& intf, const TxQueueConfig& qcfg);
  Status create_tx_raw_qp(IbvTxQueue& q);  // IBV_QPT_RAW_PACKET, RESET->RTS
  Status configure_tx_pacing(IbvTxQueue& q, uint64_t pacing_mbps);
  void post_tx_burst(IbvTxQueue& q, BurstParams* burst);  // build send WQEs + ring doorbell
  void post_endpoint_inline_burst(IbvTxQueue& q, BurstParams* burst);
  Status prepare_endpoint_tx_burst(const IbvTxQueue& q, const EndpointFastPath& endpoint,
                                   BurstParams* burst);
  void post_tx_burst_empw(IbvTxQueue& q, BurstParams* burst, uint16_t first_packet = 0);
  // Build a WAIT-on-time WQE (ctrl + wseg = 1 WQEBB, no slot) at q.sq_pi that
  // holds the following send(s) until the NIC real-time clock reaches when_ns,
  // advance sq_pi, and return its ctrl segment (for the BlueFlame doorbell).
  void* emit_wait_wqe(IbvTxQueue& q, uint64_t when_ns);
  uint64_t tx_burst_wqebbs(const IbvTxQueue& q, const BurstParams* burst) const;
  bool tx_sq_has_space(IbvTxQueue& q, uint64_t needed_wqebbs);
  bool direct_tx_has_capacity(IbvTxQueue& q, uint64_t needed_wqebbs);
  bool emit_direct_drain_nop(IbvTxQueue& q);
  void poll_tx_completions(IbvTxQueue& q);  // drain TX CQ, reclaim slot-runs
  bool owns_direct_tx_queue(IbvTxQueue& q);
  // One worker services a group of TX queues sharing a cpu_core, round-robin:
  // drains each send_ring (post) + reclaims completions.
  void tx_worker(std::vector<IbvTxQueue*> group);
  IbvTxQueue* find_tx_queue(int port, int q);
  IbvTxQueue* find_tx_queue_any(int port, int q);
  IbvTxQueue* acquire_tx_queue(int port, int q, bool allow_draining = false);

  // ---- helpers ----
  static int mr_access_to_ibv(uint32_t access);
  // Register a configured MR (host/huge via ibv_reg_mr, device via dmabuf) and
  // return its base pointer + lkey.
  Status register_mr(struct ibv_pd* pd, const std::string& mr_name, uint8_t** out_base,
                     uint32_t* out_lkey, struct ibv_mr** out_mr);
  void deregister_queue_mrs(std::vector<struct ibv_mr*>& registrations);
  IbvRxQueue* find_rx_queue(int port, int q);
  IbvRxQueue* find_rx_queue_any(int port, int q);
  IbvRxQueue* acquire_rx_queue(int port, int q, bool allow_draining = false);
  // Resolve a port's kernel netdev name via sysfs (ibv device -> .../device/net).
  std::string port_netdev(int port) const;
  // Raise each port's netdev MTU to cover the largest configured frame. Unlike
  // DPDK, the ibverbs path uses the kernel netdev directly and does not own the
  // port MTU, so jumbo frames are silently dropped on RX and TX egress
  // (post-encap) if the MTU is too low.
  void ensure_port_mtus();

  struct RssDestination {
    std::vector<uint16_t> queue_ids;
    bool inner = false;
    struct mlx5dv_devx_obj* rqt_obj = nullptr;
    struct mlx5dv_devx_obj* tir_obj = nullptr;
    struct mlx5dv_dr_action* action = nullptr;
  };
  using RssDestinationPtr = std::shared_ptr<RssDestination>;

  struct FlowTransforms {
    explicit FlowTransforms(const detail::RawVerbsApi* api) : verbs(api) {}
    ~FlowTransforms();

    const detail::RawVerbsApi* verbs;
    std::vector<struct mlx5dv_dr_action*> actions;
    struct mlx5dv_dr_table* table = nullptr;
    struct mlx5dv_dr_matcher* matcher = nullptr;
    struct mlx5dv_dr_rule* rule = nullptr;
    struct mlx5dv_dr_action* jump = nullptr;
    struct mlx5dv_dr_action* tag = nullptr;
  };

  Status prepare_flow_transforms(int port, const char* name, struct mlx5dv_dr_domain* domain,
                                 const std::vector<FlowAction>& actions, FlowId flow_id,
                                 struct mlx5dv_dr_action* destination,
                                 std::unique_ptr<FlowTransforms>& transforms);

  // ---- dynamic RX flow lifecycle ----
  enum class DynamicFlowState { ACTIVE, DELETING };
  struct DynamicFlowEntry {
    FlowId flow_id = 0;
    int port = 0;
    uint16_t queue = 0;
    struct mlx5dv_dr_matcher* matcher = nullptr;
    struct mlx5dv_dr_rule* rule = nullptr;
    struct mlx5dv_dr_action* tag_action = nullptr;
    RssDestinationPtr rss_destination;
    std::unique_ptr<FlowTransforms> transforms;
    DynamicFlowState state = DynamicFlowState::ACTIVE;
  };
  const InterfaceConfig* find_interface_config(int port) const;
  bool reserve_static_flow_ids();
  FlowOpId allocate_flow_op_id_locked();
  bool has_dynamic_flow_id_capacity_locked(size_t count) const;
  FlowId allocate_dynamic_flow_id_locked();
  void release_dynamic_flow_id_locked(FlowId flow_id);
  bool validate_dynamic_rx_flow_locked(int port, const FlowRuleConfig& flow);
  Status create_dynamic_flow_locked(int port, const FlowRuleConfig& flow, FlowId flow_id);
  void destroy_dynamic_flow_entry_locked(DynamicFlowEntry& entry);
  void cleanup_dynamic_flows_locked();
  void enqueue_flow_completion_locked(const FlowOpResult& result);

  // ---- state ----
  std::atomic<bool> force_quit_{false};
  std::atomic<bool> rx_paused_{false};
  std::mutex rx_pause_mutex_;
  std::condition_variable rx_pause_cv_;

  // One ibv_context + PD per opened device, keyed by device name.
  std::unordered_map<std::string, struct ibv_context*> ctx_map_;
  std::unordered_map<struct ibv_context*, struct ibv_pd*> pd_map_;
  struct HwLoopbackActivation {
    struct ibv_cq* cq = nullptr;
    struct ibv_qp* qp = nullptr;
  };
  std::unordered_map<struct ibv_context*, HwLoopbackActivation> hw_loopback_activations_;
  std::unordered_map<struct ibv_context*, bool> flex_parser_caps_;
  // Registrations may be shared by queue setup only through their backing
  // allocation, so retain every verbs object and deregister it before its PD.
  std::vector<struct ibv_mr*> registered_mrs_;
  std::unordered_map<std::string, std::vector<struct ibv_mr*>> registered_mrs_by_name_;

  // Converts the CQE's free-running HW timestamp to nanoseconds
  // (mlx5dv_ts_to_ns) using a per-thread clock-info cache.
  uint64_t ts_to_ns(struct ibv_context* ctx, uint64_t raw_ts);

  // RX/TX queues, owned here. Pointers handed to worker threads are stable.
  std::vector<std::unique_ptr<IbvRxQueue>> rx_queues_;
  std::vector<std::unique_ptr<IbvTxQueue>> tx_queues_;

  // Lock-free [port][queue] lookup used by acquire_rx_queue/acquire_tx_queue so
  // the data-path API does not serialize on resource_lock_. Entries are set when
  // a queue becomes ACTIVE and cleared when it is destroyed; removed queue
  // objects are kept in retired_*_queues_ until shutdown because a reader may
  // still hold a pointer it loaded just before the entry was cleared.
  std::array<std::array<std::atomic<IbvRxQueue*>, MAX_NUM_RX_QUEUES>, MAX_INTERFACES>
      rx_queue_table_{};
  std::array<std::array<std::atomic<IbvTxQueue*>, MAX_NUM_TX_QUEUES>, MAX_INTERFACES>
      tx_queue_table_{};
  std::vector<std::unique_ptr<IbvRxQueue>> retired_rx_queues_;
  std::vector<std::unique_ptr<IbvTxQueue>> retired_tx_queues_;

  // When both lifecycle locks are needed, acquire flow_lock_ before
  // resource_lock_. Control-path lookups run under resource_lock_; data-path
  // queue-use references are taken lock-free from the queue tables, and
  // DRAINING/REMOVED transitions pair with active_users via seq_cst ordering.
  mutable std::recursive_mutex resource_lock_;
  std::mutex resource_operation_lock_;
  ResourceOpId next_resource_op_id_ = 1;
  std::queue<ResourceOpResult> ready_resource_ops_;
  std::vector<ResourceOpResult> draining_resource_ops_;

  ResourceOpId allocate_resource_op_id_locked();
  void enqueue_resource_result_locked(ResourceOpResult result);
  Status allocate_runtime_mr(MemoryRegionConfig config, const ExternalMemoryRegion* binding);
  Status free_runtime_mr(const std::string& name);
  bool memory_region_in_use_locked(const std::string& name) const;
  bool rx_queue_has_flow_dependency(int port, int queue_id) const;
  void stop_workers();
  void destroy_rx_queue(IbvRxQueue& q);
  void destroy_tx_queue(IbvTxQueue& q);
  void drain_tx_queue(IbvTxQueue& q);

  // Per-port mlx5dv_dr flow steering: one domain + table shared by all RX
  // queues on the port; one matcher+rule per flow (or a catch-all). Torn down
  // before the queues' TIRs in shutdown (rules reference the queue dr_actions).
  struct PortSteering {
    struct mlx5dv_dr_domain* domain = nullptr;
    struct mlx5dv_dr_table* table = nullptr;
    std::vector<struct mlx5dv_dr_matcher*> matchers;
    std::vector<struct mlx5dv_dr_rule*> rules;
    std::vector<struct mlx5dv_dr_action*> tag_actions;  // per-flow MARK tag actions
    std::vector<std::unique_ptr<FlowTransforms>> transforms;
    // Non-root tables used by first-DMA reorder plans and the actions that
    // jump/drop within them.  Rules and matchers still live in the common
    // vectors above so drop/allow and teardown preserve dependency ordering.
    std::vector<struct mlx5dv_dr_table*> child_tables;
    std::vector<struct mlx5dv_dr_action*> table_actions;
    std::vector<struct mlx5dv_dr_action*> drop_actions;
    // Enough to recreate each rule for allow_all_traffic after a drop_all.
    struct RuleSpec {
      struct mlx5dv_dr_matcher* matcher;
      // Terminal action: a queue TIR for ordinary flows or a child-table jump
      // for a hardware-reorder virtual queue.
      struct mlx5dv_dr_action* action;
      struct mlx5dv_dr_action* tag = nullptr;  // optional MARK tag action
      std::vector<struct mlx5dv_dr_action*> reformats;
      RssDestinationPtr rss_destination;
      size_t value_sz = 0;  // bytes of `value` in use
      uint64_t value[64];   // up to full fte_match_param (512 B)
      struct mlx5dv_dr_action* child_destination = nullptr;
    };
    std::vector<RuleSpec> rule_specs;
    std::unordered_map<std::string, std::weak_ptr<RssDestination>> rss_destinations;
    // Hardware-reorder placement/drop rules remain installed across
    // drop_all_traffic; only root outer-classifier rules after these indices
    // are removed.
    size_t persistent_rule_count = 0;
    size_t persistent_rule_spec_count = 0;
    // Flex-parser (parse-graph) nodes for arbitrary-offset / ipv4_len matching,
    // keyed by the config flex-item id. The DevX object must outlive any matcher
    // that references its sample_field_id, so these are torn down after rules.
    struct FlexNode {
      struct mlx5dv_devx_obj* obj = nullptr;
      uint32_t sample_field_id = 0;
    };
    std::map<uint16_t, FlexNode> flex_nodes;
    // Shared parse-graph node sampling the IPv4 header's total_length, created
    // lazily when the first ipv4_len flow is installed (anchored at L2 on the
    // IPv4 ethertype). Torn down with the flex_nodes after rules.
    FlexNode ipv4_len_node;
    // Shared parse-graph node for eCPRI-over-Ethernet matching (anchored at L2
    // on the eCPRI EtherType), created lazily when the first eCPRI flow that
    // matches a message type or identifier is installed. Carries two sample
    // registers: type_sample_id (common header, offset 0) and id_sample_id
    // (message body, offset 4). Torn down with the flex_nodes after rules.
    struct EcpriNode {
      struct mlx5dv_devx_obj* obj = nullptr;
      uint32_t type_sample_id = 0;
      uint32_t id_sample_id = 0;
    };
    EcpriNode ecpri_node;
    bool dropped = false;
    // All dynamic matchers share one level directly after static rules. Their
    // relative order is intentionally undefined until the public API exposes
    // explicit flow priorities.
    int dynamic_priority = 0;
  };
  std::map<int, PortSteering> port_steering_;  // port_id -> steering

  Status initialize_port_steering_locked(int port, const InterfaceConfig& intf,
                                         struct ibv_context* ctx, bool initialize_flex,
                                         PortSteering** steering);

  Status create_dr_rule_locked(int port, PortSteering& st, uint16_t criteria,
                               struct mlx5dv_flow_match_parameters* mask,
                               struct mlx5dv_flow_match_parameters* value,
                               struct mlx5dv_dr_action* destination_action, uint16_t primary_queue,
                               const RssDestinationPtr& rss_destination, int priority,
                               FlowId flow_id, const char* desc, DynamicFlowEntry* dynamic_entry,
                               const std::vector<FlowAction>& transforms = {},
                               struct mlx5dv_dr_action* terminal_action = nullptr);
  Status resolve_rx_destination(int port, PortSteering& st, const FlowAction& queue_action,
                                bool inner, struct mlx5dv_dr_action** action,
                                uint16_t* primary_queue, RssDestinationPtr* rss_destination);
  Status install_flow_rule_locked(int port, PortSteering& st, const InterfaceConfig& intf,
                                  const FlowRuleConfig& flow, FlowId flow_id, int priority,
                                  DynamicFlowEntry* dynamic_entry,
                                  struct mlx5dv_dr_action* terminal_action = nullptr);
  // Fill an eCPRI flow's match mask/value (always pinning the eCPRI EtherType in
  // outer_headers, and the message type / identifier in misc_parameters_4 when
  // requested), lazily creating the port's shared eCPRI parse-graph node.
  // Accumulates the match criteria bits. Shared by the static and dynamic flow
  // installers.
  Status build_ecpri_match_locked(struct ibv_context* ctx, PortSteering& st, const EcpriMatch& em,
                                  uint8_t* mask_buf, uint8_t* value_buf, uint16_t* criteria);

  std::mutex flow_lock_;
  FlowId next_dynamic_flow_id_ = 1;
  FlowOpId next_flow_op_id_ = 1;
  std::unordered_set<FlowId> static_flow_ids_;
  std::queue<FlowId> free_dynamic_flow_ids_;
  std::unordered_map<FlowId, DynamicFlowEntry> dynamic_flows_;
  std::queue<FlowOpResult> ready_flow_ops_;

  struct TxPortSteering {
    struct mlx5dv_dr_domain* domain = nullptr;
    struct mlx5dv_dr_table* table = nullptr;
    std::vector<struct mlx5dv_dr_matcher*> matchers;
    std::vector<struct mlx5dv_dr_rule*> rules;
    std::vector<std::unique_ptr<FlowTransforms>> transforms;
  };
  std::map<int, TxPortSteering> tx_port_steering_;

  // Burst metadata pools. Each element is a BurstParams + inline pointer/length
  // /stride arrays; see the .cpp for the layout.
  daqiri::ObjectPool* rx_meta_pool_ = nullptr;
  daqiri::ObjectPool* tx_meta_pool_ = nullptr;
  std::vector<BurstParams*> tx_metadata_objects_;
  size_t rx_meta_pool_size_ = 0;
  uint32_t max_batch_ = 0;  // largest batch_size across RX+TX queues
  static constexpr uint32_t kDirectPollMaxBatch = 256;

  // Tag every burst metadata block so free paths can find the owning queue.
  // Stored in the burst's BurstHeader.
};

};  // namespace daqiri
