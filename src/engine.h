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

#include "src/daqiri_ring.h"
#include <cuda.h>
#include <daqiri/types.h>
#include <optional>
#include <vector>

// Forward declarations of the DPDK types used only by the DPDK engine. Keeping
// them as forward declarations (the members are a pointer-returning helper and a
// shared_ptr to an incomplete type) means engine.h pulls in no libdpdk headers,
// so daqiri_common and the rdma/ibverbs/socket engines build without DPDK. The
// definitions of the methods that use them live in engine_dpdk.cpp, compiled
// into daqiri_common only when the dpdk engine is selected.
struct rte_mempool;
struct rte_pktmbuf_extmem;

namespace daqiri {

namespace detail {
// Shared across engine instances so shutdown/reinitialization cannot reuse IDs.
TxTimestampId next_tx_timestamp_id();
}  // namespace detail

// Apply the common semantic checks used before engine initialization. This path
// does not allocate packet memory, initialize an engine, or access a NIC.
bool validate_network_config(const NetworkConfig& config);
bool validate_rx_flow_actions(const std::vector<FlowAction>& actions, const FlowMatch& match,
                              const std::string& flow_name);
bool validate_queue_memory_regions(const NetworkConfig& config, const CommonQueueConfig& queue,
                                   bool rx);

class Engine;
Engine* get_active_engine();

struct PcapReplayOptions;
struct PcapReplayTarget {
  uint16_t port_id;
  size_t max_frame_bytes;
  size_t max_batch;
};

struct AllocRegion {
  enum class Deallocator {
    NONE,
    FREE,
    CUDA_HOST,
    CUDA_DEVICE,
    MUNMAP,
    EAL,
  };

  std::string mr_name_;
  void* ptr_ = nullptr;
  size_t size_ = 0;
  size_t mapped_size_ = 0;
  int affinity_ = -1;
  CUcontext cuda_context_ = nullptr;
  int cuda_device_ = -1;
  Deallocator deallocator_ = Deallocator::NONE;
  bool external_ = false;
};

struct DpdkMemoryRegionSizing {
  size_t floor;
  size_t target;
};

inline DpdkMemoryRegionSizing dpdk_memory_region_sizing(size_t ring_size, size_t batch_size) {
  return {
      std::max(ring_size * 3 / 2, ring_size + 2 * batch_size),
      std::max(ring_size * 3, ring_size + 4 * batch_size),
  };
}

struct ResolvedExternalMemoryRegion {
  void* data = nullptr;
  size_t capacity = 0;
  CUcontext cuda_context = nullptr;
  int cuda_device = -1;
};

class CudaContextGuard {
 public:
  explicit CudaContextGuard(CUcontext context) : active_(context != nullptr) {
    if (active_ && cuCtxPushCurrent(context) != CUDA_SUCCESS) {
      active_ = false;
    }
  }
  ~CudaContextGuard() {
    if (active_) {
      CUcontext popped = nullptr;
      (void)cuCtxPopCurrent(&popped);
    }
  }
  CudaContextGuard(const CudaContextGuard&) = delete;
  CudaContextGuard& operator=(const CudaContextGuard&) = delete;
  bool valid() const {
    return active_;
  }

 private:
  bool active_ = false;
};

class CudaContextRestoreGuard {
 public:
  CudaContextRestoreGuard() : valid_(cuCtxGetCurrent(&previous_) == CUDA_SUCCESS) {}
  ~CudaContextRestoreGuard() {
    if (!valid_) {
      return;
    }
    CUcontext current = nullptr;
    if (cuCtxGetCurrent(&current) == CUDA_SUCCESS && current != previous_) {
      (void)cuCtxSetCurrent(previous_);
    }
  }
  CudaContextRestoreGuard(const CudaContextRestoreGuard&) = delete;
  CudaContextRestoreGuard& operator=(const CudaContextRestoreGuard&) = delete;
  bool valid() const {
    return valid_;
  }

 private:
  CUcontext previous_ = nullptr;
  bool valid_ = false;
};

/**
 * @brief (Almost) ABC representing an interface into a daqiri engine implementation
 *
 */
class Engine {
 public:
  static constexpr size_t MAX_RX_Q_PER_CORE = 16;

  virtual void initialize() = 0;
  virtual bool is_initialized() const { return initialized_; }
  virtual bool set_config_and_initialize(const NetworkConfig& cfg) = 0;
  Status set_external_memory_regions(const NetworkConfig& cfg,
                                     const MemoryRegionBindings& bindings);
  Status set_device_memory_prefixes(const NetworkConfig& cfg, const DeviceMemoryPrefixes& prefixes);
  virtual void run() = 0;

  // Common free functions to override
  virtual void* get_packet_ptr(BurstParams* burst, int idx) = 0;
  virtual uint32_t get_packet_length(BurstParams* burst, int idx) = 0;
  virtual void* get_segment_packet_ptr(BurstParams* burst, int seg, int idx) = 0;
  virtual uint32_t get_segment_packet_length(BurstParams* burst, int seg, int idx) = 0;
  virtual FlowId get_packet_flow_id(BurstParams* burst, int idx) = 0;
  virtual Status get_packet_rx_timestamp(BurstParams* burst, int idx, uint64_t* timestamp_ns) = 0;
  virtual Status request_packet_tx_timestamp(BurstParams* burst, int, TxTimestampId* id) {
    if (id == nullptr) return Status::NULL_PTR;
    *id = INVALID_TX_TIMESTAMP_ID;
    if (burst == nullptr) return Status::NULL_PTR;
    return Status::NOT_SUPPORTED;
  }
  virtual Status get_packet_tx_timestamp(TxTimestampId, uint64_t* timestamp_ns) {
    if (timestamp_ns == nullptr) return Status::NULL_PTR;
    *timestamp_ns = 0;
    return Status::NOT_SUPPORTED;
  }
  virtual Status release_tx_timestamp(TxTimestampId) {
    return Status::NOT_SUPPORTED;
  }
  virtual void* get_packet_extra_info(BurstParams* burst, int idx) = 0;
  virtual Status get_tx_packet_burst(BurstParams* burst) = 0;
  // Engines with richer availability states can override this checked entrypoint.
  virtual Status get_tx_packet_burst_checked(BurstParams* burst);
  virtual Status resolve_pcap_replay_target(const PcapReplayOptions& options,
                                            PcapReplayTarget& target, std::string& error);
  virtual Status set_eth_header(BurstParams* burst, int idx, char* dst_addr) = 0;
  virtual Status set_ipv4_header(BurstParams* burst, int idx, int ip_len, uint8_t proto,
                                 unsigned int src_host, unsigned int dst_host) = 0;
  virtual Status set_udp_header(BurstParams* burst, int idx, int udp_len, uint16_t src_port,
                                uint16_t dst_port) = 0;
  virtual Status set_udp_payload(BurstParams* burst, int idx, void* data, int len) = 0;
  virtual bool is_tx_burst_available(BurstParams* burst) = 0;

  virtual Status set_packet_lengths(BurstParams* burst, int idx,
                                    const std::initializer_list<int>& lens) = 0;
  virtual Status set_all_packet_lengths(BurstParams* burst,
                                        const std::initializer_list<int>& lens);
  virtual void free_all_segment_packets(BurstParams* burst, int seg) = 0;
  virtual void free_all_packets(BurstParams* burst) = 0;
  virtual void free_packet_segment(BurstParams* burst, int seg, int pkt) = 0;
  virtual void free_packet(BurstParams* burst, int pkt) = 0;
  virtual void free_rx_burst(BurstParams* burst) = 0;
  virtual void free_tx_burst(BurstParams* burst) = 0;
  virtual Status set_packet_tx_time(BurstParams* burst, int idx, uint64_t time) = 0;
  virtual void shutdown() = 0;
  virtual Status pause_rx() {
    return Status::NOT_SUPPORTED;
  }
  virtual Status resume_rx() {
    return Status::NOT_SUPPORTED;
  }
  virtual void print_stats() = 0;
  virtual uint64_t get_burst_tot_byte(BurstParams* burst) = 0;
  virtual BurstParams* create_tx_burst_params() = 0;
  virtual Status get_rx_burst(BurstParams** burst, uintptr_t conn_id, bool server);
  virtual Status rdma_poll_receive_batch(uintptr_t, BurstParams**, size_t, size_t* received) {
    if (received) *received = 0;
    return Status::NOT_SUPPORTED;
  }
  virtual Status rdma_repost_receive_batch(uintptr_t, BurstParams* const*, size_t, size_t* posted) {
    if (posted) *posted = 0;
    return Status::NOT_SUPPORTED;
  }
  virtual Status get_rx_burst(BurstParams** burst, int port, int q) = 0;
  virtual Status get_rx_burst(BurstParams** burst, int port_id);
  virtual Status get_rx_burst(BurstParams** burst);
  virtual Status set_reorder_cuda_stream(const std::string& interface_name,
                                         const std::string& reorder_name,
                                         cudaStream_t stream);
  virtual Status get_reorder_burst_info(BurstParams* burst, ReorderBurstInfo* info);
  virtual Status get_reorder_missing_info(BurstParams* burst, ReorderMissingInfo* info);
  virtual void free_rx_metadata(BurstParams* burst) = 0;
  virtual void free_tx_metadata(BurstParams* burst) = 0;
  virtual Status clone_tx_burst(const BurstParams* source, uint32_t shared_segment_mask,
                                BurstParams** clone);
  virtual Status send_tx_burst(BurstParams* burst) = 0;
  virtual Status send_tx_burst(EndpointId endpoint_id, uint16_t queue_id, BurstParams* burst);
  virtual Status add_endpoint(const RawUdpEndpointConfig& config, EndpointId* endpoint_id);
  virtual Status get_endpoint_id(const std::string& name, EndpointId* endpoint_id);
  virtual Status delete_endpoint(EndpointId endpoint_id);
  virtual Status delete_endpoint(const std::string& name);
  virtual Status wait_for_tx_idle(uint32_t timeout_ms);
  virtual Status get_mac_addr(int port, char* mac) = 0;
  virtual Status resolve_ipv4_mac(int port, uint32_t dst_host, char* mac, uint32_t timeout_ms);
  virtual Status drop_all_traffic(int port);
  virtual Status allow_all_traffic(int port);
  virtual Status add_rx_flow_async(int port, const FlowRuleConfig& flow, FlowOpId* op_id);
  virtual Status add_rx_flows_async(int port,
                                    const std::vector<FlowRuleConfig>& flows,
                                    FlowOpId* op_id);
  virtual Status delete_flow_async(FlowId flow_id, FlowOpId* op_id);
  virtual Status poll_flow_op(FlowOpResult* result);
  virtual Status add_memory_region_async(const MemoryRegionConfig& config,
                                         const ExternalMemoryRegion* binding, ResourceOpId* op_id);
  virtual Status delete_memory_region_async(const std::string& name, ResourceOpId* op_id);
  virtual Status add_rx_queue_async(int port, const RxQueueConfig& config, ResourceOpId* op_id);
  virtual Status delete_rx_queue_async(int port, int queue_id, ResourceOpId* op_id);
  virtual Status add_tx_queue_async(int port, const TxQueueConfig& config, ResourceOpId* op_id);
  virtual Status delete_tx_queue_async(int port, int queue_id, ResourceOpId* op_id);
  virtual Status poll_resource_op(ResourceOpResult* result);
  virtual int get_port_id(const std::string& key) final;  // NOLINT(readability/inheritance)
  virtual bool validate_config() const;
  virtual uint16_t get_num_rx_queues(int port_id) const;
  virtual void flush_port_queue(int port, int queue);

  virtual Status socket_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                          uintptr_t* conn_id);
  virtual Status socket_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                          const std::string& src_addr, uintptr_t* conn_id);
  virtual Status socket_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue);
  virtual Status socket_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                                           uintptr_t* conn_id);
  virtual Status socket_setsockopt(uintptr_t conn_id, int level, int optname, const void* optval,
                                   size_t optlen);

  virtual Status rdma_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                        uintptr_t* conn_id);
  virtual Status rdma_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                        const std::string& src_addr, uintptr_t* conn_id);
  virtual Status rdma_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue);
  virtual Status rdma_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                                         uintptr_t* conn_id);
  virtual Status rdma_set_header(BurstParams* burst, RDMAOpCode op_code, uintptr_t conn_id,
                                 bool is_server, int num_pkts, uint64_t wr_id,
                                 const std::string& local_mr_name, uint32_t immediate_data = 0);
  virtual Status rdma_get_memory_region(uintptr_t conn_id, const std::string& mr_name,
                                        RDMAMemoryRegion* region);
  virtual Status rdma_set_remote_memory(BurstParams* burst, const RDMAMemoryRegion& region,
                                        uint64_t offset);
  virtual Status rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data,
                                         uint32_t* write_length = nullptr);
  virtual RDMAOpCode rdma_get_opcode(BurstParams* burst);
  int numa_from_mem(const MemoryRegionConfig& mr) const;
  // mbuf/extmem-based helpers used only by the DPDK engine. Their definitions
  // live in engine_dpdk.cpp, compiled into daqiri_common only when the dpdk
  // engine is selected; in non-DPDK builds they are declared-but-undefined and
  // never referenced (they are only called from DpdkEngine), so they link fine.
  Status register_memory_regions();
  Status map_memory_regions();
  struct rte_mempool* create_pktmbuf_pool(const std::string& name, const MemoryRegionConfig& mr);
  struct rte_mempool* create_generic_pool(const std::string& name, const MemoryRegionConfig& mr);

  virtual ~Engine();

 protected:
  enum class CudaDeviceClass { UNKNOWN, INTEGRATED, DISCRETE };

  struct CudaDeviceInfo {
    int ordinal = -1;
    std::string name = "unknown";
    CudaDeviceClass classification = CudaDeviceClass::UNKNOWN;
  };

  static constexpr int MAX_IFS = 4;
  static constexpr int MAX_GPUS = 8;
  static constexpr uint32_t GPU_PAGE_SHIFT = 16;
  static constexpr uint32_t GPU_PAGE_SIZE = (1UL << GPU_PAGE_SHIFT);
  static constexpr uint32_t JUMBO_FRAME_MAX_SIZE = 0x2600;
  static constexpr uint32_t NON_JUMBO_FRAME_MAX_SIZE = 1518;

  // DPDK hugepage-accounting constants used only by the DPDK engine's preflight
  // (engine_dpdk.cpp). Harmless to keep in the shared base; they pull in no
  // libdpdk types.
  static constexpr size_t DPDK_PER_POOL_HUGEPAGE_OVERHEAD = 32UL * 1024 * 1024;
  static constexpr size_t DPDK_EAL_FIXED_OVERHEAD = 64UL * 1024 * 1024;

  bool initialized_ = false;
  NetworkConfig cfg_;
  std::unordered_map<std::string, AllocRegion> ar_;
  // Engines that opt into pooled HUGE allocation share one hugetlb arena per
  // NUMA node. Each configured memory region remains a separate logical slice,
  // while the arena owns the rounded hugepage mapping exactly once.
  struct HugepageArena {
    void* ptr_ = nullptr;
    size_t mapped_size_ = 0;
    size_t used_size_ = 0;
    size_t page_size_ = 0;
    size_t next_offset_ = 0;
    int affinity_ = -1;
  };
  std::vector<HugepageArena> hugepage_arenas_;
  std::unordered_map<std::string, ResolvedExternalMemoryRegion> external_mrs_;
  DeviceMemoryPrefixes device_memory_prefixes_;
  // shared_ptr to an incomplete type -- only populated by the DPDK engine
  // (engine_dpdk.cpp). Layout is identical in every build.
  std::unordered_map<std::string, std::shared_ptr<struct rte_pktmbuf_extmem>> ext_pktmbufs_;
  // rte_extmem_register_dmabuf() retains the caller's numeric fd for deferred
  // driver mapping. Keep successful exports open until EAL teardown completes.
  std::vector<int> ext_dmabuf_fds_;
  std::unordered_map<uint32_t, std::vector<std::pair<uint16_t, uint16_t>>> rx_core_q_map;

  // EAL lifecycle state, used only by the DPDK engine. Mirrors the
  // --file-prefix= value passed to EAL so cleanup targets only this process's
  // hugepage files.
  bool eal_initialized_ = false;
  std::string eal_file_prefix_;

  // State for round-robin burst retrieval
  size_t next_port_index_ = 0;                            // For get_rx_burst next port check
  std::unordered_map<int, size_t> next_queue_index_map_;  // For get_rx_burst next queue check

  virtual Status allocate_memory_regions();
  virtual bool use_hugepage_arenas() const {
    return false;
  }
  static bool select_cuda_device(int ordinal, const std::string& operation);
  static CudaDeviceInfo get_cuda_device_info(int ordinal);
  static bool get_cuda_dmabuf_support(int ordinal, bool* supported);
  static void log_cuda_dmabuf_unavailable(const MemoryRegionConfig& mr);
  virtual void adjust_memory_regions() {}
  // Allocate hugetlb-backed memory for a kind: HUGE region. The base uses
  // MAP_HUGETLB and fails rather than falling back to regular pages. DpdkEngine
  // overrides it with rte_malloc_socket so HUGE regions come from EAL
  // hugepages that are IOVA-contiguous for the NIC.
  virtual void* alloc_huge(size_t bytes, int numa, AllocRegion::Deallocator* deallocator,
                           size_t* mapped_size);
  void free_memory_regions() noexcept;
  void init_rx_core_q_map();
  static std::string generate_random_string(int len);
  size_t get_alignment(MemoryKind kind);
  Status populate_pool(daqiri::Ring* ring, const std::string& mr_name);

  // The hugepage-preflight and EAL-cleanup helpers below are defined only in
  // engine_dpdk.cpp (DPDK builds). They are declared unconditionally but, like
  // the pool helpers above, are only referenced from the DPDK engine.
  // Breakdown of the hugepage estimate (all values in bytes). Used by both
  // the preflight log line and the failure diagnostic so users can see
  // exactly which knob drives the number they're seeing.
  struct HugepageEstimate {
    size_t huge_mr_bytes = 0;        // sum of kind: HUGE memory regions
    size_t pool_overhead_bytes = 0;  // ~32 MiB per mempool (extbuf or huge)
    size_t dummy_queue_bytes = 0;    // dummy MR(s) DpdkEngine injects for empty TX/RX
    size_t eal_fixed_bytes = 0;      // EAL services / memzones / ethdev tables
    size_t total_bytes = 0;
    size_t huge_mr_count = 0;        // for diagnostic output
    size_t extbuf_pool_count = 0;
    size_t dummy_queue_count = 0;
  };

  // The hugepage/EAL preflight helpers below (estimate_required_hugepages,
  // available_hugepage_bytes, check_hugepage_availability, cleanup_eal) are,
  // like the mbuf/pool helpers above, defined only in engine_dpdk.cpp and so
  // compiled into daqiri_common only in DPDK builds. They are called solely
  // from DpdkEngine; in non-DPDK builds they are declared-but-undefined and
  // never referenced, so the library still links.

  // Estimate hugepage bytes required by the current cfg_. Heuristic;
  // intentionally errs on the high side.
  HugepageEstimate estimate_required_hugepages() const;

  // Sum of free hugepages across all pagesizes mounted on this host, in
  // bytes. Reads /sys/kernel/mm/hugepages/hugepages-*kB. Returns 0 if no
  // hugepages are configured.
  static size_t available_hugepage_bytes();

  // Preflight check run before rte_eal_init(). Logs an actionable critical
  // error and returns false if there is not enough free hugepage memory to
  // back the configured memory regions plus DPDK overhead. Returning true
  // does NOT guarantee init will succeed (DPDK has additional, version- and
  // NIC-specific allocations) but it catches the common kernel-default
  // 1024 x 2 MiB starvation case before EAL leaves files in /dev/hugepages.
  bool check_hugepage_availability() const;

  // Best-effort cleanup of EAL state and leftover hugepage files. Safe to
  // call multiple times and on partial-init failures. Resets
  // eal_initialized_ to false on the way out.
  void cleanup_eal();

 public:
  virtual Status socket_bind_udp(const std::string&, uint16_t, uintptr_t*, uint16_t*) {
    return Status::NOT_SUPPORTED;
  }
  virtual Status socket_listen_tcp(const std::string&, uint16_t, uintptr_t*, uint16_t*) {
    return Status::NOT_SUPPORTED;
  }
  virtual Status socket_accept_tcp(uintptr_t, uintptr_t*) {
    return Status::NOT_SUPPORTED;
  }
  virtual Status socket_connect_tcp(const std::string&, uint16_t, const std::string&, uint16_t,
                                    uintptr_t*, uint16_t*) {
    return Status::NOT_SUPPORTED;
  }
  virtual Status socket_close(uintptr_t) {
    return Status::NOT_SUPPORTED;
  }
  virtual Status socket_connect_udp(const std::string&, uint16_t, const std::string&, uint16_t,
                                    uintptr_t*, uint16_t*) {
    return Status::NOT_SUPPORTED;
  }
};

class EngineFactory {
 public:
  static void set_stream_type(StreamType type) {
    if (StreamType_ != StreamType::INVALID && StreamType_ != type) {
      throw std::logic_error("Stream type is already set with another stream type.");
    }
    StreamType_ = type;
  }

  static void set_engine_type(EngineType type) {
    if (EngineType_ != EngineType::UNKNOWN && EngineType_ != type) {
      throw std::logic_error("Engine type is already set with another engine type.");
    }
    if (StreamType_ == StreamType::PCIE) {
      if (type != EngineType::DEFAULT && type != EngineType::UNKNOWN) {
        throw std::logic_error("PCIe streams do not accept an engine type.");
      }
      EngineType_ = EngineType::DEFAULT;
      return;
    }
    if (type == EngineType::DEFAULT) {
      EngineType_ = get_default_engine_type();
    } else {
      EngineType_ = type;
    }
  }

  static EngineType get_engine_type() { return EngineType_; }
  static StreamType get_stream_type() {
    return StreamType_;
  }

  template <typename Config>
  static EngineType get_engine_type(const Config& config);

  static EngineType get_default_engine_type();

  static Engine& get_active_engine() {
    if (StreamType_ == StreamType::PCIE) {
      if (!EngineInstance_) {
        EngineInstance_ = create_instance(StreamType_);
      }
      return *EngineInstance_;
    }
    if (EngineType_ == EngineType::UNKNOWN) { throw std::logic_error("EngineType not set"); }
    if (!EngineInstance_) { EngineInstance_ = create_instance(EngineType_); }
    return *EngineInstance_;
  }

  static void reset() {
    EngineInstance_.reset();
    EngineType_ = EngineType::UNKNOWN;
    StreamType_ = StreamType::INVALID;
  }

 private:
  EngineFactory() = default;
  ~EngineFactory() = default;
  EngineFactory(const EngineFactory&) = delete;
  EngineFactory& operator=(const EngineFactory&) = delete;

  static std::unique_ptr<Engine> EngineInstance_;
  static EngineType EngineType_;
  static StreamType StreamType_;

  static std::unique_ptr<Engine> create_instance(EngineType type);
  static std::unique_ptr<Engine> create_instance(StreamType type);
};

};  // namespace daqiri
