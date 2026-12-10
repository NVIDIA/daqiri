/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
 * All rights reserved. SPDX-License-Identifier: Apache-2.0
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
#include <daqiri/logging.hpp>
#include <daqiri/types.h>
#include <charconv>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <stdint.h>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <vector>
#include <yaml-cpp/yaml.h>

namespace daqiri {

// this part is purely optional, just a helper for the user
BurstParams *create_burst_params();
BurstParams *create_tx_burst_params();

enum class ErrorGlobalStats {
  OUT_OF_RX_BUFFERS = 0,
  RX_QUEUE_FULL = 1,
  METADATA_BUF_DEPLETED = 2,

  SENTINEL = 3,
};

struct FileWriteHandle;

struct FileWriteStatus {
  uint32_t completed_packets = 0;
  uint32_t failed_packets = 0;
  uint64_t bytes_written = 0;
};

struct S3Writer;
struct S3WriteHandle;

struct S3WriterConfig {
  std::string bucket;
  std::string region;
  std::string endpoint_override;
  bool path_style = false;
  bool aws_sdk_already_initialized = false;
  uint32_t max_inflight_uploads = 8;
  uint64_t max_staged_bytes = 1ULL << 30;
};

struct S3WriteStatus {
  uint32_t completed_objects = 0;
  uint32_t failed_objects = 0;
  uint64_t bytes_uploaded = 0;
};

static constexpr uint32_t DEFAULT_TX_META_BUFFERS = 1UL << 8;
static constexpr uint32_t DEFAULT_RX_META_BUFFERS = 1UL << 8;
namespace detail {
inline bool validate_yaml_mapping_keys(const YAML::Node& node,
                                       std::initializer_list<const char*> allowed_keys,
                                       std::string_view context) {
  if (!node.IsMap()) {
    DAQIRI_LOG_ERROR("{} must be a mapping", context);
    return false;
  }
  for (const auto& entry : node) {
    if (!entry.first.IsScalar()) {
      DAQIRI_LOG_ERROR("{} contains a non-scalar key", context);
      return false;
    }
    const std::string key = entry.first.as<std::string>();
    bool known = false;
    for (const char* allowed : allowed_keys) {
      if (key == allowed) {
        known = true;
        break;
      }
    }
    if (!known) {
      DAQIRI_LOG_ERROR("Unknown key '{}.{}'", context, key);
      return false;
    }
  }
  return true;
}

template <typename T>
inline bool parse_optional_yaml_scalar(const YAML::Node& node, const char* key, T default_value,
                                       T& value, std::string_view context) {
  if (!node[key].IsDefined()) {
    value = default_value;
    return true;
  }
  const YAML::Node value_node = node[key];
  if (!value_node.IsScalar()) {
    DAQIRI_LOG_ERROR("Invalid value for '{}.{}': expected a scalar", context, key);
    return false;
  }
  if constexpr (std::is_same_v<T, bool>) {
    // yaml-cpp deliberately accepts a quoted string such as "false" as a
    // boolean. Configuration booleans must retain their YAML scalar type so a
    // typo cannot silently turn a string into a flag.
    if (value_node.Tag() == "!" || value_node.Tag() == "tag:yaml.org,2002:str") {
      DAQIRI_LOG_ERROR("Invalid boolean for '{}.{}': quoted strings are not booleans", context,
                       key);
      return false;
    }
  }
  try {
    value = value_node.as<T>();
    return true;
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Invalid value for '{}.{}': {}", context, key, e.what());
    return false;
  }
}

template <typename T>
inline bool parse_yaml_integer(const YAML::Node& node, T& value) {
  static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
  static_assert(sizeof(T) <= sizeof(unsigned long long));
  if (!node.IsScalar() || (node.Tag() != "?" && node.Tag() != "tag:yaml.org,2002:int")) {
    return false;
  }
  try {
    const std::string text = node.as<std::string>();
    if (text.empty()) {
      return false;
    }

    size_t offset = 0;
    bool negative = false;
    if (text[offset] == '+' || text[offset] == '-') {
      negative = text[offset] == '-';
      if (++offset == text.size()) {
        return false;
      }
    }
    if constexpr (std::is_unsigned_v<T>) {
      if (negative) {
        return false;
      }
    }

    int base = 10;
    if (text.compare(offset, 2, "0o") == 0) {
      base = 8;
      offset += 2;
    } else if (text.compare(offset, 2, "0x") == 0) {
      base = 16;
      offset += 2;
    } else if (text[offset] == '0' && offset + 1 != text.size()) {
      // YAML 1.2 requires 0o for octal. Reject ambiguous legacy YAML 1.1
      // spellings instead of letting C's base-0 conversion reinterpret them.
      return false;
    }
    if (offset == text.size()) {
      return false;
    }

    unsigned long long magnitude = 0;
    const char* begin = text.data() + offset;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(begin, end, magnitude, base);
    if (result.ec != std::errc{} || result.ptr != end) {
      return false;
    }

    if constexpr (std::is_signed_v<T>) {
      using U = std::make_unsigned_t<T>;
      const auto positive_limit =
          static_cast<unsigned long long>(static_cast<U>(std::numeric_limits<T>::max()));
      const auto negative_limit = positive_limit + 1;
      if (negative) {
        if (magnitude > negative_limit) {
          return false;
        }
        value = magnitude == negative_limit ? std::numeric_limits<T>::min()
                                            : static_cast<T>(-static_cast<long long>(magnitude));
      } else {
        if (magnitude > positive_limit) {
          return false;
        }
        value = static_cast<T>(magnitude);
      }
    } else {
      if (magnitude > static_cast<unsigned long long>(std::numeric_limits<T>::max())) {
        return false;
      }
      value = static_cast<T>(magnitude);
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

template <typename T>
inline bool parse_optional_yaml_integer(const YAML::Node& node, const char* key, T default_value,
                                        T& value, std::string_view context) {
  if (!node[key].IsDefined()) {
    value = default_value;
    return true;
  }
  if (!parse_yaml_integer(node[key], value)) {
    DAQIRI_LOG_ERROR("Invalid integer for '{}.{}'", context, key);
    return false;
  }
  return true;
}

inline Direction DirectionStringToType(const std::string &dir) {
  if (dir == "rx") {
    return Direction::RX;
  } else if (dir == "tx") {
    return Direction::TX;
  }

  return Direction::TX_RX;
}
}; // namespace detail

/**
 * @brief Determine which directions are enabled
 *
 * @param dir Direction from config. Either "rx", "tx", or "tx/rx"
 * @return int Number of directions enabled
 */
inline int EnabledDirections(const std::string &dir) {
  if (dir == "rx" || dir == "tx") {
    return 1;
  }

  return 0;
}

/**
 * @brief Initialize the engine and any other resources needed
 *
 * @param config YML Configuration structure (e.g. AdvNetConfigYaml)
 * @return AdvNetStatus indicating status. Valid values are:
 *    SUCCESS: Initialization successful
 *    INVALID_CONFIG: Invalid configuration
 *    INTERNAL_ERROR: Internal error
 */
Status daqiri_init(NetworkConfig &config);
Status daqiri_init(NetworkConfig &config, const MemoryRegionBindings &bindings);
Status daqiri_init(const std::string &yaml_string_or_path);
Status daqiri_init(const std::string &yaml_string_or_path,
                   const MemoryRegionBindings &bindings);
Status daqiri_init_from_yaml_string(const std::string &yaml_string);
Status daqiri_init_from_yaml_string(const std::string &yaml_string,
                                    const MemoryRegionBindings &bindings);
Status daqiri_init_from_yaml_file(const std::string &yaml_path);
Status daqiri_init_from_yaml_file(const std::string &yaml_path,
                                  const MemoryRegionBindings &bindings);
// Copy a host byte prefix into each slot of the specified DAQIRI-owned device
// regions during allocation. Bytes after the prefix retain the configured
// initialization policy.
Status daqiri_init_from_yaml_file(const std::string& yaml_path,
                                  const MemoryRegionBindings& bindings,
                                  const DeviceMemoryPrefixes& prefixes);

Status get_memory_region_requirements(const NetworkConfig &config,
                                      MemoryRegionRequirements &requirements);

Status parse_network_config(const std::string &yaml_string_or_path,
                            NetworkConfig &config);
Status parse_network_config_from_yaml_string(const std::string &yaml_string,
                                             NetworkConfig &config);
Status parse_network_config_from_yaml_file(const std::string &yaml_path,
                                           NetworkConfig &config);

/**
 * @brief Returns an engine type
 *
 * @return Engine type
 */
EngineType get_engine_type();

/**
 * @brief Returns the active stream type.
 *
 * Use this function to distinguish the experimental PCIe stream from raw or
 * socket streams.
 *
 * @return Active stream type, or StreamType::INVALID when DAQIRI is not
 * initialized.
 */
StreamType get_stream_type();

/**
 * @brief Returns an engine type
 *
 * @param config YML Configuration structure (e.g. NetworkConfig)
 * @return Engine type
 */
template <typename Config> EngineType get_engine_type(const Config &config);

namespace detail {

// Shared by YAML decoding and daqiri_init(NetworkConfig&) so PCIe constraints
// are identical for parsed and programmatically constructed configurations.
bool validate_pcie_config(const NetworkConfig& config);

}  // namespace detail

/**
 * @brief Returns a raw packet pointer from a pointer in BurstParams
 *
 * The BurstParams structure contains pointers to opaque packets which are not
 * accessible directly by the user. This function fetches the CPU packet pointer
 * at index idx from the burst.
 *
 * @param burst Burst structure containing packets
 * @param seg Segment of packet
 * @param idx Index of packet
 * @return Pointer to packet data
 */
// Raw ibverbs null-MR segments return nullptr; their length counts discarded bytes.
void *get_segment_packet_ptr(BurstParams *burst, int seg, int idx);

/**
 * @brief Returns a raw packet pointer from a pointer in BurstParams
 *
 * The BurstParams structure contains pointers to opaque packets which are not
 * accessible directly by the user. This function fetches the GPU packet pointer
 * at index idx from the burst.
 *
 * @param burst Burst structure containing packets
 * @param idx Index of packet
 * @return Pointer to packet data
 */
void *get_packet_ptr(BurstParams *burst, int idx);

/**
 * @brief Get packet length of a segment of a packet
 *
 * @param burst Burst structure containing packets
 * @param seg Segment of packet
 * @param idx Index of packet
 * @return uint16_t Length of packet
 */
uint32_t get_segment_packet_length(BurstParams *burst, int seg, int idx);

/**
 * @brief Get packet length of an entire packet
 *
 * @param burst Burst structure containing packets
 * @param idx Index of packet
 * @return uint32_t Length of packet
 */
uint32_t get_packet_length(BurstParams *burst, int idx);

/**
 * @brief Get flow ID of a packet
 *
 * Retrieves the flow ID of a packet, or 0 if no flow was matched. The flow ID
 * should match the flow ID in the flow rule for the daqiri config.
 *
 * @param burst Burst structure containing packets
 * @param idx Index of packet
 * @return FlowId Flow ID, or 0 when no flow matched
 */
FlowId get_packet_flow_id(BurstParams* burst, int idx);

/**
 * @brief Enqueue creation of a dynamic RX flow rule.
 *
 * The flow ID is allocated by DAQIRI and returned in the completion result from
 * poll_flow_op(). Packets matching the dynamic rule are marked with the same
 * ID, so get_packet_flow_id() can be used to identify and later delete the rule.
 *
 * @param port Port ID of interface
 * @param flow Rule match and queue action to install
 * @param op_id Output operation ID used to track completion
 * @return Status indicating whether the operation was accepted
 */
Status add_rx_flow_async(int port, const FlowRuleConfig &flow, FlowOpId *op_id);

/**
 * @brief Enqueue creation of multiple dynamic RX flow rules.
 *
 * The batch add completion is delivered as a single FlowOpResult. On success,
 * FlowOpResult::flow_ids_ contains one FlowId per input rule, in input order.
 * If the batch completion fails, nonzero entries in flow_ids_ were installed
 * and can be deleted with delete_flow_async(); zero entries were not installed.
 *
 * @param port Port ID of interface
 * @param flows Rule matches and queue actions to install
 * @param op_id Output operation ID used to track completion
 * @return Status indicating whether the operation was accepted
 */
Status add_rx_flows_async(int port, const std::vector<FlowRuleConfig> &flows, FlowOpId *op_id);

/**
 * @brief Enqueue deletion of a dynamic flow rule.
 *
 * Only flows created by add_rx_flow_async() or add_rx_flows_async() are
 * deletable through this API. The add operation must have completed
 * successfully before the flow can be deleted.
 *
 * @param flow_id Dynamic flow ID returned by an add completion
 * @param op_id Output operation ID used to track completion
 * @return Status indicating whether the operation was accepted
 */
Status delete_flow_async(FlowId flow_id, FlowOpId *op_id);

/**
 * @brief Poll one dynamic flow operation completion.
 *
 * @param result Output completion details
 * @return SUCCESS when a completion was returned, NOT_READY when none are ready
 */
Status poll_flow_op(FlowOpResult *result);

/**
 * @brief Add a DAQIRI-owned memory region while the engine is running.
 *
 * @param config Memory layout and ownership configuration
 * @param op_id Output operation ID used to track completion
 * @return Status indicating whether the operation was accepted
 */
Status add_memory_region_async(const MemoryRegionConfig& config, ResourceOpId* op_id);

/**
 * @brief Register application-owned storage as a runtime memory region.
 *
 * DAQIRI unregisters but never frees the supplied storage. The caller must keep
 * it alive until deletion completes through poll_resource_op().
 *
 * @param config Memory layout configuration; owned_ must be false
 * @param binding Storage address and capacity
 * @param op_id Output operation ID used to track completion
 * @return Status indicating whether the operation was accepted
 */
Status add_memory_region_async(const MemoryRegionConfig& config,
                               const ExternalMemoryRegion& binding, ResourceOpId* op_id);

/** @brief Delete an unreferenced runtime memory region. */
Status delete_memory_region_async(const std::string& name, ResourceOpId* op_id);

/** @brief Add a runtime RX queue on a raw ibverbs port. */
Status add_rx_queue_async(int port, const RxQueueConfig& config, ResourceOpId* op_id);

/** @brief Begin drain-based removal of an unreferenced runtime RX queue. */
Status delete_rx_queue_async(int port, int queue_id, ResourceOpId* op_id);

/** @brief Add a runtime TX queue on a raw ibverbs port. */
Status add_tx_queue_async(int port, const TxQueueConfig& config, ResourceOpId* op_id);

/** @brief Begin drain-based removal of a runtime TX queue. */
Status delete_tx_queue_async(int port, int queue_id, ResourceOpId* op_id);

/**
 * @brief Poll one runtime resource operation completion.
 *
 * @param result Output completion details
 * @return SUCCESS when a completion was returned, NOT_READY when none are ready
 */
Status poll_resource_op(ResourceOpResult* result);

/**
 * @brief Get the hardware RX timestamp of a packet in nanoseconds
 *
 * Retrieves the 64-bit receive timestamp for a packet when DAQIRI is configured
 * with rx.hardware_timestamps enabled and the NIC and driver provide hardware
 * timestamps. DAQIRI returns PTP epoch nanoseconds; engines that receive raw
 * device-clock ticks convert them before returning. DAQIRI assumes that the NIC
 * clock and CLOCK_REALTIME are PTP-synchronized and does not validate
 * synchronization. The result is invalid without working PTP.
 *
 * @param burst Burst structure containing packets
 * @param idx Index of packet
 * @param timestamp_ns Output pointer for the RX timestamp in nanoseconds
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Timestamp retrieved
 *    NULL_PTR: Burst or output pointer is null
 *    INVALID_PARAMETER: Packet index is out of range
 *    NOT_SUPPORTED: Timestamp is unavailable for this packet/engine
 */
Status get_packet_rx_timestamp(BurstParams* burst, int idx, uint64_t* timestamp_ns);

/**
 * @brief Request a NIC TX completion timestamp before submitting a packet.
 *
 * Supported by raw ibverbs and RDMA/RoCE with direct/indirect TX. No YAML option
 * is required. Call after allocating packet buffers and before send_tx_burst.
 * RDMA idx identifies one SEND, READ, WRITE, or WRITE_IMM work request, which may
 * span multiple wire packets. Each requested operation gets its own signaled
 * WQE. Raw bursts with requests bypass multi-packet WQEs; clones need separate
 * requests. IDs remain valid after burst recycling or freeing an RDMA completion.
 *
 * @return SUCCESS, NULL_PTR, INVALID_PARAMETER, ALREADY_EXISTS (packet already
 * has a request), NOT_SUPPORTED (engine/clock unavailable), or NO_SPACE_AVAILABLE
 * (4096 unreleased requests per engine), or NOT_READY (engine stopped).
 * On failure *id is zero.
 */
Status request_packet_tx_timestamp(BurstParams* burst, int idx, TxTimestampId* id);

/**
 * @brief Read a requested packet's hardware TX completion time in nanoseconds.
 *
 * Returns the timestamp sampled by the NIC for the requested TX CQE, converted
 * to PTP epoch nanoseconds, rather than its requested send time or a CPU clock
 * sample. The NIC defines the completion measurement point; this is not a
 * calibrated wire-departure timestamp. The NIC clock must be PTP-synchronized
 * to compare against CLOCK_REALTIME or other devices.
 *
 * Nonblocking: NOT_READY until completion; SUCCESS once available; GENERIC_FAILURE
 * on a CQE/clock error, cancelled burst, or removed queue; INVALID_PARAMETER for
 * an unknown/released ID; NULL_PTR for a null output; NOT_SUPPORTED on other
 * engines. Output is zero on failure.
 * Reading does not release the request. For direct TX, call from the queue's
 * owner thread to drive completion polling, even if no more packets are sent.
 * RDMA's normal get_rx_burst/free_tx_burst completion ownership still applies;
 * the timestamp getter preserves those completions. READ timestamps describe
 * completion of the READ, including response arrival, rather than request issuance.
 */
Status get_packet_tx_timestamp(TxTimestampId id, uint64_t* timestamp_ns);

/**
 * @brief Release a pending or completed TX timestamp request.
 *
 * Does not cancel transmission. Late completions for released IDs are ignored.
 * Returns SUCCESS, INVALID_PARAMETER for an unknown/released ID, or NOT_SUPPORTED.
 * Release every successful request; shutdown invalidates all outstanding IDs.
 */
Status release_tx_timestamp(TxTimestampId id);

/**
 * @brief Populate a TX packet burst buffer
 *
 * Populates a transmit packet burst buffer with allocated packets. The user can
 * take these allocated packets and fill with the desired data/headers.
 *
 * @param burst Burst structure to populate
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packets allocated
 *    NULL_PTR: Burst or packet pools uninitialized
 *    NO_FREE_BURST_BUFFERS: No burst buffers to allocate
 *    NO_FREE_PACKET_BUFFERS: Not enough packet buffers or transmit capacity available
 *    NOT_READY: A direct queue already has a pending packet or rejected the caller
 *    INVALID_PARAMETER: Invalid queue or non-single-packet direct request
 */
Status get_tx_packet_burst(BurstParams *burst);

/**
 * @brief Set IPv4 header in packet
 *
 * @param burst Burst structure to populate
 * @param idx Index of packet
 * @param dst_addr Ethernet destination address
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet populated successfully
 */
Status set_eth_header(BurstParams *burst, int idx, char *dst_addr);

/**
 * @brief Set IPv4 header in packet
 *
 * @param burst Burst structure to populate
 * @param idx Index of packet
 * @param ip_len Length of packet after IPv4 header
 * @param proto L4 protocol
 * @param src_host Source host in host byte order
 * @param dst_host Destination host in host byte order
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet populated successfully
 */
Status set_ipv4_header(BurstParams *burst, int idx, int ip_len, uint8_t proto,
                       unsigned int src_host, unsigned int dst_host);

/**
 * @brief Set UDP header in packet
 *
 * @param burst Burst structure to populate
 * @param idx Index of packet
 * @param udp_len Length of packet after UDP header
 * @param src_port Source port
 * @param dst_port Destination port
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet populated successfully
 */
Status set_udp_header(BurstParams *burst, int idx, int udp_len,
                      uint16_t src_port, uint16_t dst_port);

/**
 * @brief Set UDP payload in packet
 *
 * @param burst Burst structure to populate
 * @param idx Index of packet
 * @param data Payload data after UDP header
 * @param len Length of payload
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet populated successfully
 */
Status set_udp_payload(BurstParams *burst, int idx, void *data, int len);

/**
 * @brief Test if a TX burst is available
 *
 * Checks whether a TX burst for a given size can be allocated. This is useful
 * for an application to throttle its transmissions if the NIC is not keeping up
 * with the desired rate. Rather than returning an error, the user can use this
 * function to loop or return later to try again.
 *
 * @param burst Info about burst of packets
 * @return true Burst is available
 * @return false Burst is not available
 */
bool is_tx_burst_available(BurstParams *burst);

/**
 * @brief Free all packets and burst from one segment
 *
 * Frees every allocated packets in the burst and the burst metadata for one
 * segment. After this call completes the segment's pointers are no longer
 * valid.
 *
 * @param burst Burst to free
 */
void free_segment_packets_and_burst(BurstParams *burst, int seg);

/**
 * @brief Free all packets and an RX burst
 *
 * Frees all packets in a burst of packets and the associated burst buffer
 *
 * @param burst Burst structure containing packet lists
 */
void free_all_packets_and_burst_rx(BurstParams *burst);

/**
 * @brief Free an unsent TX burst and all of its packet buffers
 *
 * Releases all packet storage and TX burst metadata without submitting any
 * packets for transmission.
 *
 * @param burst Unsubmitted TX burst containing packet lists
 */
void free_all_packets_and_burst_tx(BurstParams *burst);

/**
 * @brief Set packet lengths in metadata
 *
 * Sets metadata packet lengths. This is needed in addition to L3+L4 lengths for
 * hardware
 *
 * @param burst Burst structure containing packet lists
 * @param idx Index of packet
 * @param lens Lengths of each segment
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet populated successfully
 */
Status set_packet_lengths(BurstParams *burst, int idx,
                          const std::initializer_list<int> &lens);

/**
 * @brief Set the same packet lengths for every packet in a burst
 *
 * Sets metadata packet lengths for all packets in a burst. This is useful for
 * benchmarks and fixed-size packet streams where all packets have the same
 * segment lengths.
 *
 * @param burst Burst structure containing packet lists
 * @param lens Lengths of each segment
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Packet lengths populated successfully
 */
Status set_all_packet_lengths(BurstParams *burst,
                              const std::initializer_list<int> &lens);

/**
 * @brief Set packet TX time
 *
 * Sets the transmit time, as PTP epoch nanoseconds, to transmit the packet.
 * DAQIRI assumes that the NIC clock and CLOCK_REALTIME are PTP-synchronized
 * and does not validate synchronization. Scheduled transmission is invalid
 * without working PTP. Every packet
 * transmitted after this one in the same queue will be transmitted no earlier
 * than the time listed in the function call. This feature is only available on
 * ConnectX-7 or BlueField 3 and higher cards.
 * RDMA SEND, READ, WRITE, and WRITE_IMM support this API with tx.accurate_send
 * enabled, in either TX
 * polling mode. Set the RDMA header and acquire buffers before scheduling;
 * rdma_set_header clears old timestamps, and time=0 clears one timestamp.
 * RDMA targets must be strictly less than four seconds from CLOCK_REALTIME at
 * assignment and posting. Submit ahead of the target time. RC backpressure and
 * retries can delay transmission further. READ schedules request issuance,
 * not response arrival. Zero-byte WRITE_IMM notifications can be scheduled.
 *
 * @param burst Burst structure containing packet lists
 * @param idx Index of packet
 * @param time PTP time to transmit
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Time set successfully
 *    NOT_SUPPORTED: Scheduling is disabled or unsupported
 *    INVALID_PARAMETER: Invalid burst, index, or RDMA operation
 */
Status set_packet_tx_time(BurstParams *burst, int idx, uint64_t time);

uint64_t get_burst_tot_byte(BurstParams *burst);

/**
 * @brief Write each packet in a burst to a separate raw binary file.
 *
 * The output files are named absolute_path/file_prefix_<packet_index>. Existing
 * files are truncated. packet_data_offset skips bytes from the logical packet
 * data before writing, walking across all packet segments in order. Host-backed
 * packet segments are written with POSIX file APIs. CUDA device-backed segments
 * require DAQIRI_ENABLE_GDS=ON and cuFile support. Null-MR spans are zero-filled,
 * preserving logical packet offsets.
 *
 * @param burst Burst structure containing packets
 * @param absolute_path Existing absolute directory path to write into
 * @param file_prefix Prefix used for each output file
 * @param packet_data_offset Bytes to skip from the start of each logical packet
 * @return Status indicating success or failure
 */
Status daqiri_write_raw_to_file(BurstParams *burst,
                                const std::string &absolute_path,
                                const std::string &file_prefix,
                                uint64_t packet_data_offset);

/**
 * @brief Asynchronously write each packet in a burst to a separate raw binary
 * file.
 *
 * The caller must keep the burst and packet buffers alive until
 * daqiri_file_write_wait() reports completion or daqiri_file_write_destroy()
 * has completed cleanup. Host-backed segments may complete during submission;
 * CUDA device-backed segments are submitted through cuFile batch I/O.
 *
 * @param burst Burst structure containing packets
 * @param absolute_path Existing absolute directory path to write into
 * @param file_prefix Prefix used for each output file
 * @param packet_data_offset Bytes to skip from the start of each logical packet
 * @param handle Output handle for polling, waiting, and cleanup
 * @return Status indicating whether submission succeeded
 */
Status daqiri_write_raw_to_file_async(BurstParams *burst,
                                      const std::string &absolute_path,
                                      const std::string &file_prefix,
                                      uint64_t packet_data_offset,
                                      FileWriteHandle **handle);

/**
 * @brief Append a burst to a classic pcap file.
 *
 * The output file is named absolute_path/file_prefix.pcap. If the file does not
 * exist or is empty, a classic pcap v2.4 global header is written first. If the
 * file exists, it must already contain a compatible Ethernet,
 * microsecond-resolution pcap header. PCAP writes always include full logical
 * packets across all segments; no packet-data offset is applied. Null-MR spans
 * are zero-filled and included in both captured and original packet lengths.
 *
 * @param burst Burst structure containing packets
 * @param absolute_path Existing absolute directory path to write into
 * @param file_prefix Prefix used for the pcap output file
 * @return Status indicating success or failure
 */
Status daqiri_write_pcap_to_file(BurstParams *burst,
                                 const std::string &absolute_path,
                                 const std::string &file_prefix);

/**
 * @brief Asynchronously append a burst to a classic pcap file.
 *
 * The caller must keep the burst and packet buffers alive until
 * daqiri_file_write_wait() reports completion or daqiri_file_write_destroy()
 * has completed cleanup.
 *
 * @param burst Burst structure containing packets
 * @param absolute_path Existing absolute directory path to write into
 * @param file_prefix Prefix used for the pcap output file
 * @param handle Output handle for polling, waiting, and cleanup
 * @return Status indicating whether submission succeeded
 */
Status daqiri_write_pcap_to_file_async(BurstParams *burst,
                                       const std::string &absolute_path,
                                       const std::string &file_prefix,
                                       FileWriteHandle **handle);

/**
 * @brief Poll an asynchronous burst file write.
 *
 * @param handle Handle returned by a daqiri_write_*_to_file_async() call
 * @param status Optional output status summary
 * @return SUCCESS when all packet writes are complete, NOT_READY while pending,
 * or an error status
 */
Status daqiri_file_write_poll(FileWriteHandle *handle, FileWriteStatus *status);

/**
 * @brief Wait for an asynchronous burst file write to complete.
 *
 * @param handle Handle returned by a daqiri_write_*_to_file_async() call
 * @param status Optional output status summary
 * @return SUCCESS when all packet writes are complete or an error status
 */
Status daqiri_file_write_wait(FileWriteHandle *handle, FileWriteStatus *status);

/**
 * @brief Destroy an asynchronous file write handle and release file write
 * resources.
 *
 * If I/O is still pending, this call waits for completion before releasing file
 * handles.
 *
 * @param handle Handle returned by a daqiri_write_*_to_file_async() call
 * @return SUCCESS when resources are released or an error status
 */
Status daqiri_file_write_destroy(FileWriteHandle *handle);

/**
 * @brief Create an S3 raw object writer.
 *
 * Credentials are resolved by the AWS SDK provider chain. endpoint_override and
 * path_style are only needed for S3-compatible services that require them.
 * Returns NOT_SUPPORTED when DAQIRI was built without DAQIRI_ENABLE_S3=ON.
 *
 * @param config S3 writer configuration
 * @param writer Output writer handle
 * @return Status indicating success or failure
 */
Status daqiri_s3_writer_create(const S3WriterConfig &config,
                               S3Writer **writer);

/**
 * @brief Asynchronously write each packet in a burst to a separate S3 object.
 *
 * Object keys are object_prefix_<packet_index>. The write path stages each
 * packet's logical bytes into DAQIRI-owned host memory before returning, so the
 * caller may free the burst after successful submission. No multipart upload is
 * performed; objects larger than the S3 single-PUT limit are not supported.
 * Null-MR spans are zero-filled; packet_data_offset counts their logical bytes.
 *
 * @param writer Writer returned by daqiri_s3_writer_create()
 * @param burst Burst structure containing packets
 * @param object_prefix Prefix used for each S3 object key
 * @param packet_data_offset Bytes to skip from the start of each logical packet
 * @param handle Output handle for polling, waiting, and cleanup
 * @return Status indicating whether submission succeeded
 */
Status daqiri_write_raw_to_s3_objects_async(S3Writer *writer,
                                            BurstParams *burst,
                                            const std::string &object_prefix,
                                            uint64_t packet_data_offset,
                                            S3WriteHandle **handle);

/**
 * @brief Poll an asynchronous S3 write.
 *
 * @param handle Handle returned by daqiri_write_raw_to_s3_objects_async()
 * @param status Optional output status summary
 * @return SUCCESS when all uploads are complete, NOT_READY while pending, or an
 * error status
 */
Status daqiri_s3_write_poll(S3WriteHandle *handle, S3WriteStatus *status);

/**
 * @brief Wait for asynchronous S3 writes to complete.
 *
 * @param handle Handle returned by daqiri_write_raw_to_s3_objects_async()
 * @param status Optional output status summary
 * @return SUCCESS when all uploads are complete or an error status
 */
Status daqiri_s3_write_wait(S3WriteHandle *handle, S3WriteStatus *status);

/**
 * @brief Destroy an asynchronous S3 write handle.
 *
 * If uploads are still pending, this call waits for completion before
 * releasing staging buffers and request resources.
 *
 * @param handle Handle returned by daqiri_write_raw_to_s3_objects_async()
 * @return SUCCESS when resources are released or an error status
 */
Status daqiri_s3_write_destroy(S3WriteHandle *handle);

/**
 * @brief Destroy an S3 raw object writer.
 *
 * The caller must not use the writer after this call. S3WriteHandle instances
 * keep their own client references, so destroying a writer does not invalidate
 * already submitted asynchronous writes.
 *
 * @param writer Writer returned by daqiri_s3_writer_create()
 * @return SUCCESS when resources are released
 */
Status daqiri_s3_writer_destroy(S3Writer *writer);

/**
 * @brief Frees all segments of a single packet
 *
 * @param burst Burst structure containing packet lists
 * @param idx Index of packet
 */
void free_packet(BurstParams *burst, int idx);

/**
 * @brief Frees a single segment from a single packet
 *
 * @param burst Burst structure containing packet lists
 * @param seg Segment of packet in scatter list
 * @param idx Index of packet
 */
void free_packet_segment(BurstParams *burst, int seg, int idx);

/**
 * @brief Free all packets for a single segment in a burst
 *
 * Frees all packets in a single segment in a burst of packets.
 *
 * @param burst Burst structure containing packet lists
 */
void free_all_segment_packets(BurstParams *burst, int seg);

/**
 * @brief Free a receive burst
 *
 * Frees the buffer containing a receive burst buffer. This function does not
 * free packets; packets must be freed prior to calling this.
 *
 * @param burst
 */
void free_rx_burst(BurstParams *burst);

/**
 * @brief Free a transmit burst buffer
 *
 * Frees the buffer containing a transmit burst buffer. This function does not
 * free packets; packets must be freed prior to calling this.
 *
 * @param burst Burst structure to free
 */
void free_tx_burst(BurstParams *burst);

/**
 * @brief Free a receive TX meta buffer
 *
 * Frees the buffer containing a receive TX meta buffer. This function does not
 * free packets; packets must be freed prior to calling this.
 *
 * @param burst Burst structure to free
 */
void free_tx_metadata(BurstParams *burst);

/**
 * @brief Free a receive RX meta buffer
 *
 * Frees the buffer containing a receive RX meta buffer. This function does not
 * free packets; packets must be freed prior to calling this.
 *
 * @param burst Burst structure to free
 */
void free_rx_metadata(BurstParams *burst);

/**
 * @brief Get the number of packets in a burst
 *
 * @param burst Burst structure with packets
 */
int64_t get_num_packets(BurstParams *burst);

/**
 * @brief Get the queue ID of a burst
 *
 * @param burst Burst structure with packets
 */
int64_t get_q_id(BurstParams *burst);

/**
 * @brief Get the transport connection ID associated with a burst
 *
 * @param burst Burst structure with transport metadata
 */
uintptr_t get_connection_id(const BurstParams *burst);

/**
 * @brief Set the transport connection ID associated with a burst
 *
 * @param burst Burst structure with transport metadata
 * @param conn_id Connection ID representing a unique client/server connection
 */
void set_connection_id(BurstParams *burst, uintptr_t conn_id);

/**
 * @brief Get mac address of an interface
 *
 * @param port Port number of interface
 * @param mac MAC address of interface
 *
 * @returns Status::SUCCESS on success
 */
Status get_mac_addr(int port, char *mac);

/**
 * @brief Resolve an IPv4 destination's next-hop MAC through Linux
 *
 * This operation is supported by the raw ibverbs engine. The selected port's
 * kernel netdev supplies routing and ARP. Other engines return NOT_SUPPORTED.
 *
 * @param port Port number of interface
 * @param dst_host IPv4 destination in host byte order
 * @param mac Output buffer of at least six bytes
 * @param timeout_ms Maximum time to wait for ARP resolution
 * @return SUCCESS on resolution; NULL_PTR for a missing output buffer;
 * INVALID_PARAMETER for an invalid port, destination, or timeout;
 * NOT_READY when the neighbor fails or remains unresolved at the deadline;
 * CONNECT_FAILURE for netdev, route, permission, or netlink failures; and
 * NOT_SUPPORTED for engines other than raw ibverbs
 */
Status resolve_ipv4_mac(int port, uint32_t dst_host, char* mac, uint32_t timeout_ms);

/**
 * @brief Resolve an IPv4 destination's next-hop MAC from dotted-decimal text
 *
 * This overload has the same behavior as the host-order overload and returns
 * INVALID_PARAMETER when @p dst_addr is not a valid IPv4 address.
 *
 * @param port Port number of interface
 * @param dst_addr IPv4 destination in dotted-decimal notation
 * @param mac Output buffer of at least six bytes
 * @param timeout_ms Maximum time to wait for ARP resolution
 * @return See the host-order resolve_ipv4_mac overload
 */
Status resolve_ipv4_mac(int port, const std::string& dst_addr, char* mac, uint32_t timeout_ms);

/**
 * @brief Drop all traffic on a port
 *
 * Creates a high-priority flow rule that drops all incoming traffic on the
 * specified port. This acts as a "kill switch" for traffic. Use
 * allow_all_traffic() to remove the drop rule.
 *
 * @param port Port number of interface
 *
 * @returns Status::SUCCESS on success, error status on failure
 */
Status drop_all_traffic(int port);

/**
 * @brief Allow all traffic on a port
 *
 * Removes a previously installed drop rule created by drop_all_traffic(),
 * restoring normal traffic flow on the port.
 *
 * @param port Port number of interface
 *
 * @returns Status::SUCCESS on success, error status on failure
 */
Status allow_all_traffic(int port);

/**
 * @brief Get port number from interface name
 *
 * @param key PCIe address or config name of the interface to look up
 *
 * @returns Port number or -1 for not found
 */
int get_port_id(const std::string &key);

/**
 * @brief Set the number of packets in a burst
 *
 * @param burst Burst structure
 * @param num Number of packets
 */
void set_num_packets(BurstParams *burst, int64_t num);

/**
 * @brief Send a TX burst.
 *
 * Takes ownership of @p burst on SUCCESS. Indirect mode hands it to a TX
 * worker; direct mode posts it synchronously. The caller must not access the
 * submitted burst until RDMA returns it as a completion (raw TX reclaims it
 * internally). A returned RDMA completion may be reused or freed.
 *
 * Raw/socket/PCIe TX and an indirect RDMA work-ring overflow also consume and
 * free the burst on NO_SPACE_AVAILABLE. Fully direct RDMA instead retains caller
 * ownership on queue-credit exhaustion: poll completions before retrying.
 * Failed direct RDMA posts retain caller ownership on every error status.
 *
 * @param burst Burst structure
 * @return Status indicating result. Valid values are:
 *    SUCCESS: burst enqueued or directly posted (ownership transferred)
 *    NO_SPACE_AVAILABLE: No transmit capacity; see the ownership rules above
 *    INVALID_PARAMETER: bad port/queue or invalid direct request; burst not consumed
 *    NOT_READY: direct queue stopped or called by a non-owner thread; burst not consumed
 *    GENERIC_FAILURE: direct RDMA posting failed; burst not consumed
 */
Status send_tx_burst(BurstParams* burst);

/**
 * Clone an application-owned raw ibverbs shared-mode TX burst. Bit s shares
 * segment s; other segments receive private CPU copies. Clone before submission.
 * Shared bytes must remain immutable until all owners complete or cancel.
 * Failure leaves source unchanged and sets *clone to nullptr. Scheduling and
 * custom application metadata are not copied. Other engines return NOT_SUPPORTED.
 */
Status clone_tx_burst(const BurstParams* source, uint32_t shared_segment_mask, BurstParams** clone);

/**
 * @brief Send a TX burst through a named endpoint on an explicitly selected queue.
 *
 * The burst must have been allocated from @p queue_id on the endpoint's
 * interface. Named endpoints support one to four TX segments, gathered in order
 * as the UDP payload. Application header and payload segments do not include
 * Ethernet/IP/UDP header bytes.
 * DAQIRI copies the cached endpoint template into an inline mlx5 SEND WQE and patches its
 * IPv4 and UDP lengths from the sum of all segment lengths. Checksum fields
 * remain zero for NIC offload. Each segment must fit its TX region's slot, and
 * the aggregate frame must fit the endpoint MTU and IPv4/UDP length limits.
 * Validation failures do not consume the burst.
 */
Status send_tx_burst(EndpointId endpoint_id, uint16_t queue_id, BurstParams* burst);

/** Add a named raw IPv4/UDP endpoint to the active ibverbs engine. */
Status add_endpoint(const RawUdpEndpointConfig& config, EndpointId* endpoint_id);

/** Resolve a runtime endpoint name to its process-local ID. */
Status get_endpoint_id(const std::string& name, EndpointId* endpoint_id);

/** Delete a runtime endpoint by ID. */
Status delete_endpoint(EndpointId endpoint_id);

/** Delete a runtime endpoint by name. */
Status delete_endpoint(const std::string& name);

/**
 * @brief Wait until all previously submitted TX packets have completed.
 *
 * This is a synchronization boundary for applications that must keep a peer
 * receiver alive until asynchronous TX workers and the NIC have drained.
 *
 * @param timeout_ms Maximum time to wait in milliseconds.
 * @return SUCCESS when idle, NOT_READY on timeout, or NOT_SUPPORTED when the
 *         selected engine does not implement completion draining.
 */
Status wait_for_tx_idle(uint32_t timeout_ms);

/**
 * @brief Get a RX burst
 *
 * @param burst Burst structure
 * @param port Port ID of interface
 * @param q Queue ID of interface
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Burst received successfully
 *    NULL_PTR or NOT_READY: No bursts ready to receive
 */
Status get_rx_burst(BurstParams **burst, int port, int q);

/**
 * @brief Get a RX burst from any queue on a specific port
 *
 * @param burst Burst structure
 * @param port Port ID of interface
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Burst received successfully
 *    NULL_PTR or NOT_READY: No bursts ready to receive on any queue for this port
 */
Status get_rx_burst(BurstParams **burst, int port);

/**
 * @brief Get a RX burst from any queue on any port
 *
 * @param burst Burst structure
 * @return Status indicating status. Valid values are:
 *    SUCCESS: Burst received successfully
 *    NULL_PTR or NOT_READY: No bursts ready to receive on any queue on any port
 */
Status get_rx_burst(BurstParams **burst);

/**
 * @brief Get a RX burst
 *
 * @param burst Burst structure
 * @param conn_id Connection ID representing a unique ID for a client/server
 * connection
 * @param server True if server, false if client. Used to determine which ring
 * to dequeue from.
 * @return Runtime TCP returns END_OF_STREAM with a null burst after the peer
 * closes its send side and queued data has been delivered. The connection can
 * still transmit until it is closed with socket_close().
 */
Status get_rx_burst(BurstParams **burst, uintptr_t conn_id, bool server);

// Direct RC connections can poll up to 32 receive completions at once.
// A returned burst is caller-owned, including a burst with a failed CQE.
Status rdma_poll_receive_batch(uintptr_t conn_id, BurstParams** bursts, size_t capacity,
                               size_t* received);

// Repost receive buffers returned by rdma_poll_receive_batch. Ownership of the
// first *posted buffers transfers to the QP, even when a later post fails.
// Call only after the application is finished reading the buffers.
Status rdma_repost_receive_batch(uintptr_t conn_id, BurstParams* const* bursts, size_t count,
                                 size_t* posted);

/**
 * @brief Set CUDA stream for a configured GPU reorder plan
 *
 * @param interface_name Interface name from config
 * @param reorder_name Reorder config name from
 * interfaces[].rx.reorder_configs[]
 * @param stream CUDA stream used for this plan. CPU reorder plans do not
 * require a stream.
 * @return Status indicating success or failure
 */
Status set_reorder_cuda_stream(const std::string &interface_name,
                               const std::string &reorder_name,
                               cudaStream_t stream);

/**
 * @brief Get metadata for a reordered RX burst
 *
 * @param burst Reordered burst returned by get_rx_burst()
 * @param info Output reorder metadata. For GPU reorder, this is valid after
 * burst->event completes.
 * @return Status indicating success or failure
 */
Status get_reorder_burst_info(BurstParams *burst, ReorderBurstInfo *info);

/** Get burst-owned missing-slot metadata. Bit i is one when slot i is missing. */
Status get_reorder_missing_info(BurstParams* burst, ReorderMissingInfo* info);

/**
 * @brief Set the header fields in a burst
 *
 * @param burst Burst structure
 * @param port Port ID of interface
 * @param q Queue ID of interface
 * @param num Number of packets
 * @param segs Number of segments
 */
void set_header(BurstParams *burst, uint16_t port, uint16_t q, int64_t num,
                int segs);

/**
 * @brief Format MAC address string to char buffer
 *
 * @param dst Destination buffer of at least six bytes. Invalid input zeroes
 * the six-byte destination.
 * @param addr MAC address as string in format xx:xx:xx:xx:xx:xx, with exactly
 * two hexadecimal digits per octet.
 */
void format_eth_addr(char *dst, std::string addr);

/**
 * @brief Shut down DAQIRI and release the active engine and its resources.
 * A subsequent daqiri_init() creates a fresh engine instance.
 *
 */
void shutdown();

/**
 * @brief Pause dedicated RX workers during application-controlled idle intervals (raw ibverbs).
 *
 * RX polling starts enabled; pausing requires an explicit call.
 * Success requests pausing at the next polling boundary without waiting for workers
 * to pause. Steering stays active, and runtime RX flow operations are supported
 * while paused. Coordinate the sender before pausing and after resuming. Packets can
 * accumulate or drop while workers are paused. Enabled link flow control can throttle
 * the sender. Caller-driven direct polling and TX continue normally.
 * Idempotent; shutdown and runtime queue changes are supported while paused.
 * Other engines return NOT_SUPPORTED.
 */
Status pause_rx();

/**
 * @brief Resume dedicated RX workers without waiting for polling to resume.
 * Idempotent when already active. Other engines return NOT_SUPPORTED.
 */
Status resume_rx();

/**
 * @brief Print port statistics
 *
 */
void print_stats();

/**
 * @brief Get the number of RX queues. May be overridden by the engine if the
 * number of queues differs from what is defined in the config.
 *
 * @param port_id Port ID of interface
 * @return uint16_t Number of RX queues
 */
uint16_t get_num_rx_queues(int port_id);

/**
 * @brief Flush all packets from a specific port/queue
 *
 * Drains and discards all packets currently in the specified queue on the
 * specified port. This is useful for clearing stale packets from a queue before
 * starting operations.
 *
 * @param port Port number of interface
 * @param queue Queue ID on the port
 */
void flush_port_queue(int port, int queue);

// Generic socket functions
Status socket_connect_to_server(const std::string &server_addr,
                                uint16_t server_port, uintptr_t *conn_id);
Status socket_connect_to_server(const std::string &server_addr,
                                uint16_t server_port,
                                const std::string &src_addr,
                                uintptr_t *conn_id);
// For a runtime data socket, these IDs identify its profile. Poll receive
// bursts with get_rx_burst(burst, conn_id, false).
Status socket_get_port_queue(uintptr_t conn_id, uint16_t *port,
                             uint16_t *queue);
Status socket_get_server_conn_id(const std::string &server_addr,
                                 uint16_t server_port, uintptr_t *conn_id);
Status socket_setsockopt(uintptr_t conn_id, int level, int optname,
                         const void *optval, size_t optlen);

// Runtime IPv4 sockets use the deferred socket profile. An empty local address
// uses the profile address, and port 0 requests a kernel-assigned port.
Status socket_bind_udp(const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                       uint16_t* bound_port);
// Bind a runtime UDP socket and set its send destination and receive peer.
Status socket_connect_udp(const std::string& remote_addr, uint16_t remote_port,
                          const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                          uint16_t* bound_port);
Status socket_listen_tcp(const std::string& local_addr, uint16_t local_port, uintptr_t* listener_id,
                         uint16_t* bound_port);
// Poll the listener for one connection. Returns NOT_READY if none is pending.
Status socket_accept_tcp(uintptr_t listener_id, uintptr_t* conn_id);
Status socket_connect_tcp(const std::string& remote_addr, uint16_t remote_port,
                          const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                          uint16_t* bound_port);
// Close a runtime socket or listener. Accepted connections have their own handles.
Status socket_close(uintptr_t socket_id);

// RDMA functions
Status rdma_connect_to_server(const std::string &server_addr,
                              uint16_t server_port, uintptr_t *conn_id);
Status rdma_connect_to_server(const std::string &server_addr,
                              uint16_t server_port, const std::string &src_addr,
                              uintptr_t *conn_id);
Status rdma_get_port_queue(uintptr_t conn_id, uint16_t *port, uint16_t *queue);
Status rdma_get_server_conn_id(const std::string &server_addr,
                               uint16_t server_port, uintptr_t *conn_id);
Status rdma_set_header(BurstParams *burst, RDMAOpCode op_code,
                       uintptr_t conn_id, bool is_server, int num_pkts,
                       uint64_t wr_id, const std::string &local_mr_name);
/** Create an explicit RDMA_WRITE_IMM operation with a host-order 32-bit immediate value.
 * Each packet produces one peer notification; a zero-length packet is notification-only.
 */
Status rdma_set_header(BurstParams* burst, RDMAOpCode op_code, uintptr_t conn_id, bool is_server,
                       int num_pkts, uint64_t wr_id, const std::string& local_mr_name,
                       uint32_t immediate_data);
/** Read the host-order immediate value from a successful RDMA_WRITE_IMM request/completion. */
Status rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data);
/** Read a successful receiver notification's immediate and remote write byte count.
 * The byte count describes the remote target, not the receive-credit buffer.
 */
Status rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data,
                               uint32_t* write_length);
/** Return the local MR descriptor registered for this connection's protection domain. */
Status rdma_get_memory_region(uintptr_t conn_id, const std::string& mr_name,
                              RDMAMemoryRegion* region);
/** Set a contiguous remote range for RDMA_READ/WRITE/WRITE_IMM after setting packet lengths.
 * Packet p transfers at offset + sum(lengths[0..p-1]). Do not change lengths afterward.
 * Exchange the descriptor through an application control channel before calling this.
 */
Status rdma_set_remote_memory(BurstParams* burst, const RDMAMemoryRegion& region,
                              uint64_t offset = 0);
RDMAOpCode rdma_get_opcode(BurstParams *burst);

}; // namespace daqiri

template <> struct YAML::convert<daqiri::NetworkConfig> {
  static Node encode(const daqiri::NetworkConfig &input_spec) {
    Node node;
    // node["type"] = inputTypeToString(input_spec.type_);
    // node["name"] = input_spec.tensor_name_;
    // node["opacity"] = std::to_string(input_spec.opacity_);
    // node["priority"] = std::to_string(input_spec.priority_);
    // node["color"] = input_spec.color_;
    // node["line_width"] = std::to_string(input_spec.line_width_);
    // node["point_size"] = std::to_string(input_spec.point_size_);
    // node["text"] = input_spec.text_;
    // node["depth_map_render_mode"] =
    //      depthMapRenderModeToString(input_spec.depth_map_render_mode_);
    return node;
  }
  /**
   * @brief Parse flow configuration from a YAML node.
   *
   * @param flow_item The YAML node containing the flow configuration.
   * @param flow The FlowConfig object to populate.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_flow_config(const YAML::Node &flow_item,
                                daqiri::FlowConfig &flow);

  /**
   * @brief Parse flex item configuration from a YAML node.
   *
   * @param flex_item The YAML node containing the flex item configuration.
   * @param flex_item_config The FlexItemConfig object to populate.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_flex_item_config(const YAML::Node &flex_item,
                                     daqiri::FlexItemConfig &flex_item_config);

  /**
   * @brief Parse reorder configuration from a YAML node.
   *
   * @param reorder_item The YAML node containing the reorder configuration.
   * @param reorder_config The ReorderConfig object to populate.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_reorder_config(const YAML::Node &reorder_item,
                                   daqiri::ReorderConfig &reorder_config);

  /**
   * @brief Parse memory region configuration from a YAML node.
   *
   * @param mr The YAML node containing the memory region configuration.
   * @param tmr The MemoryRegionConfig object to populate.
   * @return true if parsing was successful, false otherwise.
   */
  static bool
  parse_memory_region_config(const YAML::Node &mr,
                             daqiri::MemoryRegionConfig &memory_region);

  /**
   * @brief Parse socket endpoint configuration from a YAML node.
   *
   * @param socket_item The YAML node containing socket configuration.
   * @param socket_cfg The SocketConfig object to populate.
   * @param protocol The inferred socket/RDMA transport protocol.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_socket_config(const YAML::Node &socket_item,
                                  daqiri::SocketConfig &socket_cfg,
                                  daqiri::SocketProtocol &protocol);

  /**
   * @brief Parse RoCE transport configuration from a YAML node.
   *
   * @param roce_item The YAML node containing RoCE configuration.
   * @param roce_cfg The RoCEConfig object to populate.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_roce_config(const YAML::Node &roce_item,
                                daqiri::RoCEConfig &roce_cfg);

  /**
   * @brief Parse common RX queue configuration from a YAML node.
   *
   * @param q_item The YAML node containing the RX queue configuration.
   * @param q The RxQueueConfig object to populate.
   * @param parse_memory_regions True if memory regions should be parsed, false
   * otherwise.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_rx_queue_config(const YAML::Node &q_item,
                                    const daqiri::EngineType &engine_type,
                                    daqiri::RxQueueConfig &rx_queue_config,
                                    bool parse_memory_regions = true);

  /**
   * @brief Parse RX queue configuration from a YAML node.
   *
   * @param q_item The YAML node containing the RX queue configuration.
   * @param engine_type The engine type.
   * @param q The RxQueueConfig object to populate.
   * @param parse_memory_regions True if memory regions should be parsed, false
   * otherwise.
   * @return true if parsing was successful, false otherwise.
   */
  static bool
  parse_rx_queue_common_config(const YAML::Node &q_item,
                               daqiri::RxQueueConfig &rx_queue_config,
                               bool parse_memory_regions);

  /**
   * @brief Parse common TX queue configuration from a YAML node.
   *
   * @param q_item The YAML node containing the TX queue configuration.
   * @param q The TxQueueConfig object to populate.
   * @param parse_memory_regions True if memory regions should be parsed, false
   * otherwise.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_tx_queue_config(const YAML::Node &q_item,
                                    const daqiri::EngineType &engine_type,
                                    daqiri::TxQueueConfig &tx_queue_config,
                                    bool parse_memory_regions);

  /**
   * @brief Parse TX queue configuration from a YAML node.
   *
   * @param q_item The YAML node containing the TX queue configuration.
   * @param engine_type The engine type.
   * @param q The TxQueueConfig object to populate.
   * @param parse_memory_regions True if memory regions should be parsed, false
   * otherwise.
   * @return true if parsing was successful, false otherwise.
   */
  static bool parse_tx_queue_common_config(const YAML::Node& q_item,
                                           daqiri::TxQueueConfig& tx_queue_config,
                                           bool parse_memory_regions,
                                           bool require_worker_fields = true);

  /**
   * @brief Decode the YAML node into an NetworkConfig object.
   *
   * This function parses the provided YAML node and populates the given
   * NetworkConfig object. It handles various configurations such as version,
   * master core, engine type, debug flag, memory regions, interfaces, RX
   * queues, TX queues, and flows.
   *
   * @param node The YAML node containing the configuration.
   * @param input_spec The NetworkConfig object to populate.
   * @return true if decoding was successful, false otherwise.
   */
  static bool decode(const Node &node, daqiri::NetworkConfig &input_spec) {
    if (!node.IsMap()) {
      DAQIRI_LOG_ERROR("InputSpec: expected a map");
      return false;
    }
    if (!daqiri::detail::validate_yaml_mapping_keys(
            node,
            {"version", "stream_type", "engine", "master_core", "debug", "log_level", "loopback",
             "tx_meta_buffers", "rx_meta_buffers", "memory_regions", "interfaces", "manager",
             "protocol"},
            "daqiri.cfg")) {
      return false;
    }

    // YAML is using exceptions, catch them
    try {
      if (node["manager"].IsDefined()) {
        DAQIRI_LOG_ERROR(
            "Legacy 'manager' is no longer supported. Use 'stream_type' and "
            "'engine' instead.");
        return false;
      }

      if (!daqiri::detail::parse_yaml_integer(node["version"], input_spec.common_.version) ||
          !daqiri::detail::parse_yaml_integer(node["master_core"],
                                              input_spec.common_.master_core_)) {
        DAQIRI_LOG_ERROR("version and master_core must be 32-bit integers");
        return false;
      }
      if (input_spec.common_.version != 1) {
        DAQIRI_LOG_ERROR("Unsupported config version {}; expected 1", input_spec.common_.version);
        return false;
      }
      if (input_spec.common_.master_core_ < -1) {
        DAQIRI_LOG_ERROR("master_core must be -1 or a non-negative CPU index");
        return false;
      }

      if (!node["stream_type"].IsDefined()) {
        DAQIRI_LOG_ERROR(
            "Missing required field 'stream_type' (valid: 'raw', 'socket', or "
            "'pcie')");
        return false;
      }

      input_spec.common_.stream_type = daqiri::stream_type_from_string(
          node["stream_type"].as<std::string>());
      if (input_spec.common_.stream_type == daqiri::StreamType::INVALID) {
        DAQIRI_LOG_ERROR("Invalid stream_type '{}'. Valid values: raw, socket, pcie",
                         node["stream_type"].as<std::string>());
        return false;
      }

      const bool socket_used =
          input_spec.common_.stream_type == daqiri::StreamType::SOCKET;
      const bool pcie_used = input_spec.common_.stream_type == daqiri::StreamType::PCIE;
      if (node["engine"].IsDefined()) {
        if (pcie_used) {
          DAQIRI_LOG_ERROR(
              "'engine' is not valid for stream_type 'pcie'; PCIe selects its "
              "implementation directly");
          return false;
        }
        input_spec.common_.engine = daqiri::config_engine_from_string(
            node["engine"].as<std::string>(), input_spec.common_.stream_type);
        if (input_spec.common_.engine != daqiri::EngineType::DEFAULT &&
            !daqiri::engine_type_supports_stream_type(
                input_spec.common_.engine, input_spec.common_.stream_type)) {
          DAQIRI_LOG_ERROR("engine '{}' is not valid for stream_type '{}'",
                           node["engine"].as<std::string>(),
                           daqiri::stream_type_to_string(
                               input_spec.common_.stream_type));
          return false;
        }
      } else {
        input_spec.common_.engine = daqiri::EngineType::DEFAULT;
      }

      // 'protocol' is no longer a config field. The transport is encoded in the
      // endpoint URI scheme (udp://, tcp://, roce://) and derived per-interface
      // in parse_socket_config. Reject any leftover 'protocol' key.
      if (node["protocol"].IsDefined()) {
        DAQIRI_LOG_ERROR(
            "Legacy 'protocol' is no longer supported. Encode the transport in "
            "the endpoint URI scheme (udp://, tcp://, roce://) instead.");
        return false;
      }

      // An explicit engine: ibverbs implies RoCE; otherwise the protocol is
      // derived from the endpoint URI scheme during interface parsing.
      input_spec.common_.protocol =
          (socket_used && input_spec.common_.engine == daqiri::EngineType::RDMA)
              ? daqiri::SocketProtocol::ROCE
              : daqiri::SocketProtocol::INVALID;

      if (socket_used &&
          daqiri::is_explicit_engine_type(input_spec.common_.engine) &&
          input_spec.common_.protocol != daqiri::SocketProtocol::INVALID &&
          !daqiri::engine_type_supports_socket_protocol(
              input_spec.common_.engine, input_spec.common_.protocol)) {
        DAQIRI_LOG_ERROR("engine '{}' is not valid for transport '{}'",
                         daqiri::config_engine_to_string(input_spec.common_.engine),
                         daqiri::socket_protocol_to_string(input_spec.common_.protocol));
        return false;
      }

      auto resolve_engine_type = [&input_spec, socket_used]() -> bool {
        if (daqiri::is_explicit_engine_type(input_spec.common_.engine)) {
          input_spec.common_.engine_type = input_spec.common_.engine;
          return true;
        }

        if (socket_used &&
            input_spec.common_.protocol == daqiri::SocketProtocol::INVALID) {
          input_spec.common_.engine_type = daqiri::EngineType::UNKNOWN;
          return true;
        }

        input_spec.common_.engine_type = daqiri::engine_type_from_stream_type(
            input_spec.common_.stream_type, input_spec.common_.protocol);
        input_spec.common_.engine = input_spec.common_.engine_type;
        return input_spec.common_.engine_type != daqiri::EngineType::UNKNOWN;
      };

      if (!resolve_engine_type()) {
        DAQIRI_LOG_ERROR("Unable to infer engine for stream_type '{}'",
                         daqiri::stream_type_to_string(
                             input_spec.common_.stream_type));
        return false;
      }

      input_spec.common_.loopback_ = daqiri::LoopbackType::DISABLED;
      std::string loopback;
      if (!daqiri::detail::parse_optional_yaml_scalar(node, "loopback", std::string{}, loopback,
                                                      "daqiri.cfg")) {
        return false;
      }
      if (loopback == "sw") {
        input_spec.common_.loopback_ = daqiri::LoopbackType::LOOPBACK_TYPE_SW;
      } else if (loopback == "hw") {
        input_spec.common_.loopback_ = daqiri::LoopbackType::LOOPBACK_TYPE_HW;
      } else if (!loopback.empty()) {
        DAQIRI_LOG_ERROR("Invalid loopback type: {}. Use 'sw', 'hw', or empty string ''", loopback);
        return false;
      }
      if (input_spec.common_.loopback_ == daqiri::LoopbackType::LOOPBACK_TYPE_HW &&
          (input_spec.common_.stream_type != daqiri::StreamType::RAW ||
           input_spec.common_.engine_type != daqiri::EngineType::IBVERBS)) {
        DAQIRI_LOG_ERROR("Hardware loopback requires stream_type 'raw' with engine 'ibverbs'");
        return false;
      }

      bool debug = false;
      if (!daqiri::detail::parse_optional_yaml_scalar(node, "debug", false, debug, "daqiri.cfg")) {
        return false;
      }
      input_spec.debug_ = debug;

      std::string log_level;
      if (!daqiri::detail::parse_optional_yaml_scalar(
              node, "log_level", daqiri::LogLevel::to_string(daqiri::LogLevel::WARN), log_level,
              "daqiri.cfg")) {
        return false;
      }
      input_spec.log_level_ = daqiri::LogLevel::from_string(log_level);

      if (!daqiri::detail::parse_optional_yaml_integer(node, "tx_meta_buffers",
                                                       daqiri::DEFAULT_TX_META_BUFFERS,
                                                       input_spec.tx_meta_buffers_, "daqiri.cfg") ||
          input_spec.tx_meta_buffers_ == 0) {
        DAQIRI_LOG_ERROR("tx_meta_buffers must be greater than zero");
        return false;
      }

      if (!daqiri::detail::parse_optional_yaml_integer(node, "rx_meta_buffers",
                                                       daqiri::DEFAULT_RX_META_BUFFERS,
                                                       input_spec.rx_meta_buffers_, "daqiri.cfg") ||
          input_spec.rx_meta_buffers_ == 0) {
        DAQIRI_LOG_ERROR("rx_meta_buffers must be greater than zero");
        return false;
      }

      const auto& mrs = node["memory_regions"];
      if (!mrs.IsSequence() || mrs.size() == 0) {
        DAQIRI_LOG_ERROR("memory_regions must be a non-empty sequence");
        return false;
      }
      for (const auto& mr : mrs) {
        daqiri::MemoryRegionConfig tmr;
        if (!parse_memory_region_config(mr, tmr)) {
          DAQIRI_LOG_ERROR("Failed to parse memory region config");
          return false;
        }
        if (input_spec.mrs_.find(tmr.name_) != input_spec.mrs_.end()) {
          DAQIRI_LOG_CRITICAL("Duplicate memory region names: {}", tmr.name_);
          return false;
        }
        input_spec.mrs_[tmr.name_] = tmr;
      }

      try {
        const auto& intfs = node["interfaces"];
        if (!intfs.IsSequence() || intfs.size() == 0) {
          DAQIRI_LOG_ERROR("interfaces must be a non-empty sequence");
          return false;
        }
        for (const auto& intf : intfs) {
          daqiri::InterfaceConfig ifcfg;

          if (!daqiri::detail::validate_yaml_mapping_keys(
                  intf,
                  {"name", "address", "socket_config", "roce_config", "rx", "tx", "rdma_config"},
                  "daqiri.cfg.interfaces[]")) {
            return false;
          }

          ifcfg.name_ = intf["name"].as<std::string>();
          ifcfg.address_ = intf["address"].as<std::string>();

          if (intf["rdma_config"].IsDefined()) {
            DAQIRI_LOG_ERROR("Legacy 'rdma_config' is no longer supported. Use "
                             "'socket_config' and 'roce_config' instead.");
            return false;
          }

          bool roce_used = false;
          if (socket_used) {
            if (!intf["socket_config"].IsDefined()) {
              DAQIRI_LOG_ERROR("Missing 'socket_config' for interface '{}'",
                               ifcfg.name_);
              return false;
            }
            if (!parse_socket_config(intf["socket_config"],
                                     ifcfg.socket_,
                                     input_spec.common_.protocol)) {
              DAQIRI_LOG_ERROR(
                  "Failed to parse 'socket_config' for interface '{}'",
                  ifcfg.name_);
              return false;
            }
            if (!resolve_engine_type()) {
              DAQIRI_LOG_ERROR("Unable to infer engine for interface '{}'",
                               ifcfg.name_);
              return false;
            }
            if (daqiri::is_explicit_engine_type(input_spec.common_.engine) &&
                !daqiri::engine_type_supports_socket_protocol(
                    input_spec.common_.engine, input_spec.common_.protocol)) {
              DAQIRI_LOG_ERROR("engine '{}' is not valid for address scheme "
                               "on interface '{}'",
                               daqiri::config_engine_to_string(
                                   input_spec.common_.engine),
                               ifcfg.name_);
              return false;
            }

            roce_used =
                input_spec.common_.protocol == daqiri::SocketProtocol::ROCE;
            if (roce_used) {
              if (!intf["roce_config"].IsDefined()) {
                DAQIRI_LOG_ERROR("Missing 'roce_config' for interface '{}' "
                                 "with roce:// endpoint",
                                 ifcfg.name_);
                return false;
              }

              if (!parse_roce_config(intf["roce_config"], ifcfg.roce_)) {
                DAQIRI_LOG_ERROR(
                    "Failed to parse 'roce_config' for interface '{}'",
                    ifcfg.name_);
                return false;
              }

              ifcfg.rdma_.mode_ =
                  ifcfg.socket_.mode_ == daqiri::SocketMode::SERVER
                      ? daqiri::RDMAMode::SERVER
                      : daqiri::RDMAMode::CLIENT;
              ifcfg.rdma_.xmode_ = ifcfg.roce_.transport_mode_;
              ifcfg.rdma_.port_ = ifcfg.socket_.local_port_;
              if (ifcfg.socket_.mode_ == daqiri::SocketMode::CLIENT &&
                  ifcfg.rdma_.port_ == 0) {
                ifcfg.rdma_.port_ = ifcfg.socket_.remote_port_;
              }
            } else if (intf["roce_config"].IsDefined()) {
              DAQIRI_LOG_ERROR(
                  "'roce_config' is only valid with a roce:// endpoint "
                  "(interface '{}')",
                  ifcfg.name_);
              return false;
            }
          } else {
            if (intf["socket_config"].IsDefined() || intf["roce_config"].IsDefined()) {
              DAQIRI_LOG_ERROR(
                  "'socket_config'/'roce_config' are only valid "
                  "for stream_type 'socket' "
                  "(interface '{}')",
                  ifcfg.name_);
              return false;
            }
          }

          const bool has_rx = intf["rx"].IsDefined();
          const bool has_tx = intf["tx"].IsDefined();
          if (!has_rx && !has_tx) {
            DAQIRI_LOG_ERROR("Interface '{}' requires an rx or tx section", ifcfg.name_);
            return false;
          }

          if (has_rx) {
            const auto& rx = intf["rx"];
            if (!daqiri::detail::validate_yaml_mapping_keys(
                    rx,
                    {"flow_isolation", "dynamic_flow_capacity", "hardware_timestamps", "queues",
                     "flows", "flex_items", "reorder_configs"},
                    "daqiri.cfg.interfaces[].rx")) {
              return false;
            }
            if (!rx["queues"].IsSequence() || rx["queues"].size() == 0) {
              DAQIRI_LOG_ERROR("Interface '{}' rx.queues must be a non-empty sequence",
                               ifcfg.name_);
              return false;
            }

            daqiri::RxConfig rx_cfg;

            if (!daqiri::detail::parse_optional_yaml_scalar(rx, "flow_isolation", false,
                                                            rx_cfg.flow_isolation_,
                                                            "daqiri.cfg.interfaces[].rx")) {
              return false;
            }

            if (!daqiri::detail::parse_optional_yaml_scalar(rx, "hardware_timestamps", false,
                                                            rx_cfg.hardware_timestamps_,
                                                            "daqiri.cfg.interfaces[].rx")) {
              return false;
            }

            if (!daqiri::detail::parse_optional_yaml_integer(
                    rx, "dynamic_flow_capacity", daqiri::DEFAULT_DYNAMIC_FLOW_CAPACITY,
                    rx_cfg.dynamic_flow_capacity_, "daqiri.cfg.interfaces[].rx")) {
              return false;
            }

            for (const auto& q_item : rx["queues"]) {
              daqiri::RxQueueConfig q;
              if (!parse_rx_queue_config(q_item, input_spec.common_.engine_type, q, !roce_used)) {
                DAQIRI_LOG_ERROR("Failed to parse RxQueueConfig");
                return false;
              }

              if (!daqiri::detail::parse_optional_yaml_integer(
                      q_item, "timeout_us", uint64_t{0}, q.timeout_us_,
                      "daqiri.cfg.interfaces[].rx.queues[]")) {
                return false;
              }

              rx_cfg.queues_.emplace_back(std::move(q));
            }

            if (rx["flows"].IsDefined()) {
              if (!rx["flows"].IsSequence()) {
                DAQIRI_LOG_ERROR("'rx.flows' must be a sequence for interface '{}'",
                                 ifcfg.name_);
                return false;
              }
              for (const auto &flow_item : rx["flows"]) {
                daqiri::FlowConfig flow;
                if (!parse_flow_config(flow_item, flow)) {
                  DAQIRI_LOG_ERROR("Failed to parse FlowConfig");
                  return false;
                }
                rx_cfg.flows_.emplace_back(std::move(flow));
              }
            }

            if (rx["flex_items"].IsDefined()) {
              if (!rx["flex_items"].IsSequence()) {
                DAQIRI_LOG_ERROR("'rx.flex_items' must be a sequence for interface '{}'",
                                 ifcfg.name_);
                return false;
              }
              for (const auto &flex_item : rx["flex_items"]) {
                daqiri::FlexItemConfig flex_item_config;
                if (!parse_flex_item_config(flex_item, flex_item_config)) {
                  DAQIRI_LOG_ERROR("Failed to parse FlexItemConfig");
                  return false;
                }
                rx_cfg.flex_items_.emplace_back(std::move(flex_item_config));
              }
            }

            if (rx["reorder_configs"].IsDefined()) {
              if (!rx["reorder_configs"].IsSequence()) {
                DAQIRI_LOG_ERROR("'rx.reorder_configs' must be a sequence for interface '{}'",
                                 ifcfg.name_);
                return false;
              }
              std::unordered_set<std::string> reorder_names;
              for (const auto &reorder_item : rx["reorder_configs"]) {
                daqiri::ReorderConfig reorder_cfg;
                if (!parse_reorder_config(reorder_item, reorder_cfg)) {
                  DAQIRI_LOG_ERROR("Failed to parse ReorderConfig");
                  return false;
                }
                if (reorder_names.find(reorder_cfg.name_) !=
                    reorder_names.end()) {
                  DAQIRI_LOG_ERROR(
                      "Duplicate reorder config name '{}' in interface '{}'",
                      reorder_cfg.name_, ifcfg.name_);
                  return false;
                }
                reorder_names.insert(reorder_cfg.name_);
                rx_cfg.reorder_configs_.emplace_back(std::move(reorder_cfg));
              }
            }

            ifcfg.rx_ = rx_cfg;
          }

          if (has_tx) {
            const auto &tx = intf["tx"];
            if (!daqiri::detail::validate_yaml_mapping_keys(
                    tx, {"accurate_send", "queues", "flows"}, "daqiri.cfg.interfaces[].tx")) {
              return false;
            }
            if (!tx["queues"].IsSequence() || tx["queues"].size() == 0) {
              DAQIRI_LOG_ERROR("Interface '{}' tx.queues must be a non-empty sequence",
                               ifcfg.name_);
              return false;
            }

            daqiri::TxConfig tx_cfg;

            if (!daqiri::detail::parse_optional_yaml_scalar(tx, "accurate_send", false,
                                                            tx_cfg.accurate_send_,
                                                            "daqiri.cfg.interfaces[].tx")) {
              return false;
            }

            for (const auto &q_item : tx["queues"]) {
              daqiri::TxQueueConfig q;
              if (!parse_tx_queue_config(
                      q_item, input_spec.common_.engine_type, q, !roce_used)) {
                DAQIRI_LOG_ERROR("Failed to parse TxQueueConfig");
                return false;
              }
              tx_cfg.queues_.emplace_back(std::move(q));
            }

            if (tx["flows"].IsDefined()) {
              if (!tx["flows"].IsSequence()) {
                DAQIRI_LOG_ERROR("'tx.flows' must be a sequence for interface '{}'", ifcfg.name_);
                return false;
              }
              for (const auto& flow_item : tx["flows"]) {
                daqiri::FlowConfig flow;
                if (!parse_flow_config(flow_item, flow)) {
                  DAQIRI_LOG_ERROR("Failed to parse TX FlowConfig");
                  return false;
                }
                tx_cfg.flows_.emplace_back(std::move(flow));
              }
            }

            ifcfg.tx_ = tx_cfg;
          }

          input_spec.ifs_.push_back(ifcfg);
        }
      } catch (const std::exception &e) {
        DAQIRI_LOG_ERROR(e.what());
        return false;
      }

      if (socket_used &&
          input_spec.common_.protocol == daqiri::SocketProtocol::INVALID) {
        DAQIRI_LOG_ERROR(
            "Missing socket protocol. Use local_addr/remote_addr URI schemes.");
        return false;
      }

      if (socket_used &&
          (input_spec.common_.protocol == daqiri::SocketProtocol::TCP ||
           input_spec.common_.protocol == daqiri::SocketProtocol::UDP)) {
        std::unordered_set<std::string> gpu_mrs;
        for (const auto &intf : input_spec.ifs_) {
          for (const auto &q : intf.rx_.queues_) {
            for (const auto &mr_name : q.common_.mrs_) {
              const auto it = input_spec.mrs_.find(mr_name);
              if (it != input_spec.mrs_.end() &&
                  it->second.kind_ == daqiri::MemoryKind::DEVICE) {
                gpu_mrs.insert(mr_name);
              }
            }
          }
          for (const auto &q : intf.tx_.queues_) {
            for (const auto &mr_name : q.common_.mrs_) {
              const auto it = input_spec.mrs_.find(mr_name);
              if (it != input_spec.mrs_.end() &&
                  it->second.kind_ == daqiri::MemoryKind::DEVICE) {
                gpu_mrs.insert(mr_name);
              }
            }
          }
        }

        if (!gpu_mrs.empty()) {
          std::string joined;
          for (const auto &mr_name : gpu_mrs) {
            if (!joined.empty()) {
              joined += ", ";
            }
            joined += mr_name;
          }
          DAQIRI_LOG_ERROR(
              "GPU memory regions are not supported for protocol '{}'. "
              "Offending "
              "memory_regions: {}",
              daqiri::socket_protocol_to_string(input_spec.common_.protocol),
              joined);
          return false;
        }
      }

      if (pcie_used && !daqiri::detail::validate_pcie_config(input_spec)) {
        return false;
      }

      DAQIRI_LOG_INFO("Finished reading DAQIRI configuration");

      return true;
    } catch (const std::exception &e) {
      DAQIRI_LOG_ERROR(e.what());
      return false;
    }
  }
};
