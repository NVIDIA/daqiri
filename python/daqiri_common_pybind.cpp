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

#include <daqiri/daqiri.h>

#include <cuda_runtime.h>
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <yaml-cpp/yaml.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;
using pybind11::literals::operator""_a;

namespace daqiri {
namespace {

constexpr int kIpProtoUdp = 17;

size_t buffer_nbytes(const py::buffer_info &info) {
  if (info.size < 0 || info.itemsize < 0) {
    throw py::value_error("buffer has invalid size metadata");
  }
  return static_cast<size_t>(info.size) * static_cast<size_t>(info.itemsize);
}

bool is_cuda_device_pointer(const void *ptr) {
  if (ptr == nullptr) {
    return false;
  }

  cudaPointerAttributes attr{};
  const cudaError_t err = cudaPointerGetAttributes(&attr, ptr);
  if (err != cudaSuccess) {
    // cudaPointerGetAttributes sets the per-thread last error for non-CUDA
    // pointers.
    cudaGetLastError();
    return false;
  }

#if CUDART_VERSION >= 10000
  return attr.type == cudaMemoryTypeDevice ||
         attr.type == cudaMemoryTypeManaged;
#else
  return attr.memoryType == cudaMemoryTypeDevice;
#endif
}

Status copy_host_to_pointer(void *dst, const void *src, size_t nbytes) {
  if (dst == nullptr || src == nullptr) {
    return Status::NULL_PTR;
  }
  if (nbytes == 0) {
    return Status::SUCCESS;
  }

  if (is_cuda_device_pointer(dst)) {
    const cudaError_t err =
        cudaMemcpy(dst, src, nbytes, cudaMemcpyHostToDevice);
    if (err != cudaSuccess) {
      DAQIRI_LOG_ERROR("cudaMemcpy host-to-device failed: {}",
                       cudaGetErrorString(err));
      return Status::GENERIC_FAILURE;
    }
  } else {
    std::memcpy(dst, src, nbytes);
  }

  return Status::SUCCESS;
}

Status copy_pointer_to_host(const void *src, void *dst, size_t nbytes) {
  if (dst == nullptr || src == nullptr) {
    return Status::NULL_PTR;
  }
  if (nbytes == 0) {
    return Status::SUCCESS;
  }

  if (is_cuda_device_pointer(src)) {
    const cudaError_t err =
        cudaMemcpy(dst, src, nbytes, cudaMemcpyDeviceToHost);
    if (err != cudaSuccess) {
      DAQIRI_LOG_ERROR("cudaMemcpy device-to-host failed: {}",
                       cudaGetErrorString(err));
      return Status::GENERIC_FAILURE;
    }
  } else {
    std::memcpy(dst, src, nbytes);
  }

  return Status::SUCCESS;
}

Status validate_lengths(BurstParams *burst, const std::vector<int> &lens) {
  if (burst == nullptr) {
    return Status::NULL_PTR;
  }
  if (lens.empty() || lens.size() > MAX_NUM_SEGS) {
    return Status::INVALID_PARAMETER;
  }
  if (burst->hdr.hdr.num_segs > 0 &&
      lens.size() != static_cast<size_t>(burst->hdr.hdr.num_segs)) {
    return Status::INVALID_PARAMETER;
  }
  return Status::SUCCESS;
}

Status set_packet_lengths_from_vector(BurstParams *burst, int idx,
                                      const std::vector<int> &lens) {
  const Status validation = validate_lengths(burst, lens);
  if (validation != Status::SUCCESS) {
    return validation;
  }

  switch (lens.size()) {
  case 1:
    return set_packet_lengths(burst, idx, {lens[0]});
  case 2:
    return set_packet_lengths(burst, idx, {lens[0], lens[1]});
  case 3:
    return set_packet_lengths(burst, idx, {lens[0], lens[1], lens[2]});
  case 4:
    return set_packet_lengths(burst, idx, {lens[0], lens[1], lens[2], lens[3]});
  default:
    return Status::INVALID_PARAMETER;
  }
}

Status set_all_packet_lengths_from_vector(BurstParams *burst,
                                          const std::vector<int> &lens) {
  const Status validation = validate_lengths(burst, lens);
  if (validation != Status::SUCCESS) {
    return validation;
  }

  switch (lens.size()) {
  case 1:
    return set_all_packet_lengths(burst, {lens[0]});
  case 2:
    return set_all_packet_lengths(burst, {lens[0], lens[1]});
  case 3:
    return set_all_packet_lengths(burst, {lens[0], lens[1], lens[2]});
  case 4:
    return set_all_packet_lengths(burst, {lens[0], lens[1], lens[2], lens[3]});
  default:
    return Status::INVALID_PARAMETER;
  }
}

Status copy_buffer_to_segment_packet_impl(BurstParams *burst, int seg, int idx,
                                          py::buffer data,
                                          py::object nbytes_obj,
                                          size_t src_offset,
                                          size_t dst_offset) {
  py::buffer_info info = data.request();
  const size_t total = buffer_nbytes(info);
  if (src_offset > total) {
    return Status::INVALID_PARAMETER;
  }

  const size_t available = total - src_offset;
  const size_t nbytes =
      nbytes_obj.is_none() ? available : py::cast<size_t>(nbytes_obj);
  if (nbytes > available) {
    return Status::INVALID_PARAMETER;
  }

  auto *dst = static_cast<uint8_t *>(get_segment_packet_ptr(burst, seg, idx));
  if (dst == nullptr) {
    return Status::NULL_PTR;
  }
  auto *src = static_cast<const uint8_t *>(info.ptr);

  py::gil_scoped_release release;
  return copy_host_to_pointer(dst + dst_offset, src + src_offset, nbytes);
}

py::tuple segment_packet_bytes_impl(BurstParams *burst, int seg, int idx,
                                    py::object nbytes_obj, size_t src_offset) {
  size_t nbytes = 0;
  if (nbytes_obj.is_none()) {
    const uint32_t len = get_segment_packet_length(burst, seg, idx);
    if (src_offset > len) {
      return py::make_tuple(Status::INVALID_PARAMETER, py::bytes(""));
    }
    nbytes = static_cast<size_t>(len) - src_offset;
  } else {
    nbytes = py::cast<size_t>(nbytes_obj);
  }

  auto *src =
      static_cast<const uint8_t *>(get_segment_packet_ptr(burst, seg, idx));
  if (src == nullptr) {
    return py::make_tuple(Status::NULL_PTR, py::bytes(""));
  }

  std::string out(nbytes, '\0');
  Status status = Status::SUCCESS;
  {
    py::gil_scoped_release release;
    status = copy_pointer_to_host(src + src_offset, out.data(), nbytes);
  }
  if (status != Status::SUCCESS) {
    out.clear();
  }
  return py::make_tuple(status, py::bytes(out));
}

Status daqiri_init_from_python(py::object config_obj, const MemoryRegionBindings& bindings) {
  try {
    if (py::isinstance<py::str>(config_obj) ||
        py::isinstance<py::bytes>(config_obj)) {
      const auto yaml_string_or_path = py::cast<std::string>(config_obj);
      py::gil_scoped_release release;
      return daqiri_init(yaml_string_or_path, bindings);
    }

    if (py::isinstance<py::dict>(config_obj)) {
      py::object yaml_module = py::module_::import("yaml");
      py::object py_yaml_str = yaml_module.attr("dump")(
          config_obj, py::arg("default_flow_style") = false);
      const auto yaml_str = py::cast<std::string>(py_yaml_str);
      py::gil_scoped_release release;
      return daqiri_init_from_yaml_string(yaml_str, bindings);
    }

    if (py::isinstance<NetworkConfig>(config_obj)) {
      auto &config = config_obj.cast<NetworkConfig &>();
      py::gil_scoped_release release;
      return daqiri_init(config, bindings);
    }

    if (py::hasattr(config_obj, "value")) {
      const auto yaml_string_or_path_obj = py::str(config_obj.attr("value"));
      const auto yaml_string_or_path =
          py::cast<std::string>(yaml_string_or_path_obj);
      py::gil_scoped_release release;
      return daqiri_init(yaml_string_or_path, bindings);
    }

    if (py::hasattr(config_obj, "as_dict")) {
      py::object yaml_module = py::module_::import("yaml");
      py::object py_yaml_str = yaml_module.attr("dump")(
          config_obj.attr("as_dict")(), py::arg("default_flow_style") = false);
      const auto yaml_str = py::cast<std::string>(py_yaml_str);
      py::gil_scoped_release release;
      return daqiri_init_from_yaml_string(yaml_str, bindings);
    }

    const auto yaml_string_or_path_obj = py::str(config_obj);
    const auto yaml_string_or_path =
        py::cast<std::string>(yaml_string_or_path_obj);
    py::gil_scoped_release release;
    return daqiri_init(yaml_string_or_path, bindings);
  } catch (const py::error_already_set &e) {
    DAQIRI_LOG_ERROR("Python config conversion failed: {}", e.what());
    return Status::INTERNAL_ERROR;
  } catch (const YAML::Exception &e) {
    DAQIRI_LOG_ERROR("YAML parsing error in Python config: {}", e.what());
    return Status::INVALID_PARAMETER;
  } catch (const std::exception &e) {
    DAQIRI_LOG_ERROR("Failed to initialize DAQIRI from Python config: {}",
                     e.what());
    return Status::INTERNAL_ERROR;
  }
}

const char *status_to_string(Status status) {
  switch (status) {
  case Status::SUCCESS:
    return "SUCCESS";
  case Status::NULL_PTR:
    return "NULL_PTR";
  case Status::NO_FREE_BURST_BUFFERS:
    return "NO_FREE_BURST_BUFFERS";
  case Status::NO_FREE_PACKET_BUFFERS:
    return "NO_FREE_PACKET_BUFFERS";
  case Status::NOT_READY:
    return "NOT_READY";
  case Status::INVALID_PARAMETER:
    return "INVALID_PARAMETER";
  case Status::NO_SPACE_AVAILABLE:
    return "NO_SPACE_AVAILABLE";
  case Status::NOT_SUPPORTED:
    return "NOT_SUPPORTED";
  case Status::GENERIC_FAILURE:
    return "GENERIC_FAILURE";
  case Status::CONNECT_FAILURE:
    return "CONNECT_FAILURE";
  case Status::INTERNAL_ERROR:
    return "INTERNAL_ERROR";
  case Status::RESOURCE_IN_USE:
    return "RESOURCE_IN_USE";
  case Status::ALREADY_EXISTS:
    return "ALREADY_EXISTS";
  case Status::END_OF_STREAM:
    return "END_OF_STREAM";
  }
  return "UNKNOWN";
}

void throw_if_error(Status status, const char *operation) {
  if (status == Status::SUCCESS) {
    return;
  }
  throw std::runtime_error(std::string(operation) +
                           " failed with DAQIRI status " +
                           status_to_string(status));
}

struct PyS3WriteHandle {
  S3WriteHandle *handle = nullptr;

  PyS3WriteHandle() = default;
  explicit PyS3WriteHandle(S3WriteHandle *raw_handle) : handle(raw_handle) {}
  PyS3WriteHandle(const PyS3WriteHandle &) = delete;
  PyS3WriteHandle &operator=(const PyS3WriteHandle &) = delete;

  ~PyS3WriteHandle() {
    if (handle != nullptr) {
      daqiri_s3_write_destroy(handle);
      handle = nullptr;
    }
  }

  py::tuple poll() {
    if (handle == nullptr) {
      throw std::runtime_error("S3 write handle has already been destroyed");
    }
    S3WriteStatus status{};
    const Status rc = daqiri_s3_write_poll(handle, &status);
    return py::make_tuple(rc, status);
  }

  S3WriteStatus wait() {
    if (handle == nullptr) {
      throw std::runtime_error("S3 write handle has already been destroyed");
    }
    S3WriteStatus status{};
    Status rc = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      rc = daqiri_s3_write_wait(handle, &status);
    }
    throw_if_error(rc, "daqiri_s3_write_wait");
    return status;
  }

  Status destroy() {
    if (handle == nullptr) {
      return Status::SUCCESS;
    }
    Status rc = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      rc = daqiri_s3_write_destroy(handle);
    }
    handle = nullptr;
    return rc;
  }
};

struct PyS3Writer {
  S3Writer *writer = nullptr;

  explicit PyS3Writer(const S3WriterConfig &config) {
    Status rc = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      rc = daqiri_s3_writer_create(config, &writer);
    }
    throw_if_error(rc, "daqiri_s3_writer_create");
  }

  PyS3Writer(const PyS3Writer &) = delete;
  PyS3Writer &operator=(const PyS3Writer &) = delete;

  ~PyS3Writer() {
    if (writer != nullptr) {
      daqiri_s3_writer_destroy(writer);
      writer = nullptr;
    }
  }

  std::unique_ptr<PyS3WriteHandle>
  write_raw_objects_async(BurstParams *burst, const std::string &object_prefix,
                          uint64_t packet_data_offset) {
    if (writer == nullptr) {
      throw std::runtime_error("S3 writer has already been destroyed");
    }
    S3WriteHandle *handle = nullptr;
    Status rc = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      rc = daqiri_write_raw_to_s3_objects_async(
          writer, burst, object_prefix, packet_data_offset, &handle);
    }
    throw_if_error(rc, "daqiri_write_raw_to_s3_objects_async");
    return std::make_unique<PyS3WriteHandle>(handle);
  }

  S3WriteStatus write_raw_objects(BurstParams *burst,
                                  const std::string &object_prefix,
                                  uint64_t packet_data_offset) {
    auto handle =
        write_raw_objects_async(burst, object_prefix, packet_data_offset);
    S3WriteStatus status = handle->wait();
    const Status destroy_status = handle->destroy();
    throw_if_error(destroy_status, "daqiri_s3_write_destroy");
    return status;
  }

  Status destroy() {
    if (writer == nullptr) {
      return Status::SUCCESS;
    }
    Status rc = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      rc = daqiri_s3_writer_destroy(writer);
    }
    writer = nullptr;
    return rc;
  }
};

Status socket_setsockopt_from_python(uintptr_t conn_id,
                                     int level,
                                     int optname,
                                     py::object value) {
  if (PyBool_Check(value.ptr())) {
    const int opt_value = value.cast<bool>() ? 1 : 0;
    py::gil_scoped_release release;
    return socket_setsockopt(conn_id, level, optname, &opt_value, sizeof(opt_value));
  }

  if (py::isinstance<py::int_>(value)) {
    const int opt_value = value.cast<int>();
    py::gil_scoped_release release;
    return socket_setsockopt(conn_id, level, optname, &opt_value, sizeof(opt_value));
  }

  if (py::isinstance<py::str>(value)) {
    const std::string opt_value = value.cast<std::string>();
    py::gil_scoped_release release;
    return socket_setsockopt(
        conn_id, level, optname, opt_value.data(), opt_value.size());
  }

  if (py::isinstance<py::bytes>(value)) {
    const std::string opt_value = value.cast<std::string>();
    py::gil_scoped_release release;
    return socket_setsockopt(
        conn_id, level, optname, opt_value.data(), opt_value.size());
  }

  if (PyObject_CheckBuffer(value.ptr())) {
    py::buffer buffer = value.cast<py::buffer>();
    py::buffer_info info = buffer.request();
    const size_t nbytes = buffer_nbytes(info);
    py::gil_scoped_release release;
    return socket_setsockopt(conn_id, level, optname, info.ptr, nbytes);
  }

  throw py::type_error("setsockopt value must be bool, int, str, bytes, or a buffer");
}

void bind_enums(py::module_ &m) {
  py::enum_<Status>(m, "Status")
      .value("SUCCESS", Status::SUCCESS)
      .value("NULL_PTR", Status::NULL_PTR)
      .value("NO_FREE_BURST_BUFFERS", Status::NO_FREE_BURST_BUFFERS)
      .value("NO_FREE_PACKET_BUFFERS", Status::NO_FREE_PACKET_BUFFERS)
      .value("NOT_READY", Status::NOT_READY)
      .value("INVALID_PARAMETER", Status::INVALID_PARAMETER)
      .value("NO_SPACE_AVAILABLE", Status::NO_SPACE_AVAILABLE)
      .value("NOT_SUPPORTED", Status::NOT_SUPPORTED)
      .value("GENERIC_FAILURE", Status::GENERIC_FAILURE)
      .value("CONNECT_FAILURE", Status::CONNECT_FAILURE)
      .value("INTERNAL_ERROR", Status::INTERNAL_ERROR)
      .value("RESOURCE_IN_USE", Status::RESOURCE_IN_USE)
      .value("ALREADY_EXISTS", Status::ALREADY_EXISTS)
      .value("END_OF_STREAM", Status::END_OF_STREAM);

  py::enum_<RDMAOpCode>(m, "RDMAOpCode")
      .value("CONNECT", RDMAOpCode::CONNECT)
      .value("SEND", RDMAOpCode::SEND)
      .value("RECEIVE", RDMAOpCode::RECEIVE)
      .value("RDMA_WRITE", RDMAOpCode::RDMA_WRITE)
      .value("RDMA_WRITE_IMM", RDMAOpCode::RDMA_WRITE_IMM)
      .value("RDMA_READ", RDMAOpCode::RDMA_READ)
      .value("RDMA_READ_IMM", RDMAOpCode::RDMA_READ_IMM)
      .value("INVALID", RDMAOpCode::INVALID);

  py::enum_<RDMACompletionType>(m, "RDMACompletionType")
      .value("RX", RDMACompletionType::RX)
      .value("TX", RDMACompletionType::TX)
      .value("INVALID", RDMACompletionType::INVALID);

  py::enum_<EngineType>(m, "EngineType")
      .value("UNKNOWN", EngineType::UNKNOWN)
      .value("DEFAULT", EngineType::DEFAULT)
      .value("DPDK", EngineType::DPDK)
      .value("SOCKET", EngineType::SOCKET)
      .value("RDMA", EngineType::RDMA)
      .value("IBVERBS", EngineType::IBVERBS);

  py::enum_<Direction>(m, "Direction")
      .value("RX", Direction::RX)
      .value("TX", Direction::TX)
      .value("TX_RX", Direction::TX_RX);

  py::enum_<BufferLocation>(m, "BufferLocation")
      .value("CPU", BufferLocation::CPU)
      .value("GPU", BufferLocation::GPU)
      .value("CPU_GPU_SPLIT", BufferLocation::CPU_GPU_SPLIT);

  py::enum_<MemoryKind>(m, "MemoryKind")
      .value("HOST", MemoryKind::HOST)
      .value("HOST_PINNED", MemoryKind::HOST_PINNED)
      .value("HUGE", MemoryKind::HUGE)
      .value("DEVICE", MemoryKind::DEVICE)
      .value("NULL_MR", MemoryKind::NULL_MR)
      .value("INVALID", MemoryKind::INVALID);

  py::enum_<StreamType>(m, "StreamType")
      .value("RAW", StreamType::RAW)
      .value("SOCKET", StreamType::SOCKET)
      .value("PCIE", StreamType::PCIE)
      .value("INVALID", StreamType::INVALID);

  py::enum_<QueuePollMode>(m, "QueuePollMode")
      .value("INDIRECT", QueuePollMode::INDIRECT)
      .value("DIRECT", QueuePollMode::DIRECT)
      .value("INVALID", QueuePollMode::INVALID);

  py::enum_<SocketProtocol>(m, "SocketProtocol")
      .value("TCP", SocketProtocol::TCP)
      .value("UDP", SocketProtocol::UDP)
      .value("ROCE", SocketProtocol::ROCE)
      .value("INVALID", SocketProtocol::INVALID);

  py::enum_<LoopbackType>(m, "LoopbackType")
      .value("DISABLED", LoopbackType::DISABLED)
      .value("LOOPBACK_TYPE_SW", LoopbackType::LOOPBACK_TYPE_SW)
      .value("LOOPBACK_TYPE_HW", LoopbackType::LOOPBACK_TYPE_HW);

  py::enum_<RDMAMode>(m, "RDMAMode")
      .value("CLIENT", RDMAMode::CLIENT)
      .value("SERVER", RDMAMode::SERVER)
      .value("INVALID", RDMAMode::INVALID);

  py::enum_<RDMATransportMode>(m, "RDMATransportMode")
      .value("RC", RDMATransportMode::RC)
      .value("UC", RDMATransportMode::UC)
      .value("UD", RDMATransportMode::UD)
      .value("INVALID", RDMATransportMode::INVALID);

  py::enum_<SocketMode>(m, "SocketMode")
      .value("CLIENT", SocketMode::CLIENT)
      .value("SERVER", SocketMode::SERVER)
      .value("DEFERRED", SocketMode::DEFERRED)
      .value("INVALID", SocketMode::INVALID);

  py::enum_<FlowType>(m, "FlowType")
      .value("QUEUE", FlowType::QUEUE)
      .value("VLAN_PUSH", FlowType::VLAN_PUSH)
      .value("VLAN_POP", FlowType::VLAN_POP)
      .value("TUNNEL_ENCAP", FlowType::TUNNEL_ENCAP)
      .value("TUNNEL_DECAP", FlowType::TUNNEL_DECAP)
      .value("DROP", FlowType::DROP);

  py::enum_<TunnelType>(m, "TunnelType")
      .value("NONE", TunnelType::NONE)
      .value("VXLAN", TunnelType::VXLAN)
      .value("GRE", TunnelType::GRE)
      .value("NVGRE", TunnelType::NVGRE);

  py::enum_<FlowMatchType>(m, "FlowMatchType")
      .value("IPV4_UDP", FlowMatchType::IPV4_UDP)
      .value("FLEX_ITEM", FlowMatchType::FLEX_ITEM)
      .value("ECPRI", FlowMatchType::ECPRI)
      .value("ETHERNET", FlowMatchType::ETHERNET);

  py::enum_<FlowOpType>(m, "FlowOpType")
      .value("ADD_RX", FlowOpType::ADD_RX)
      .value("ADD_RX_BATCH", FlowOpType::ADD_RX_BATCH)
      .value("DELETE", FlowOpType::DELETE);

  py::enum_<ResourceOpType>(m, "ResourceOpType")
      .value("ADD_MEMORY_REGION", ResourceOpType::ADD_MEMORY_REGION)
      .value("DELETE_MEMORY_REGION", ResourceOpType::DELETE_MEMORY_REGION)
      .value("ADD_RX_QUEUE", ResourceOpType::ADD_RX_QUEUE)
      .value("DELETE_RX_QUEUE", ResourceOpType::DELETE_RX_QUEUE)
      .value("ADD_TX_QUEUE", ResourceOpType::ADD_TX_QUEUE)
      .value("DELETE_TX_QUEUE", ResourceOpType::DELETE_TX_QUEUE);

  py::enum_<ResourceState>(m, "ResourceState")
      .value("CREATING", ResourceState::CREATING)
      .value("ACTIVE", ResourceState::ACTIVE)
      .value("DRAINING", ResourceState::DRAINING)
      .value("REMOVED", ResourceState::REMOVED)
      .value("FAILED", ResourceState::FAILED);

  py::enum_<ReorderMethod>(m, "ReorderMethod")
      .value("INVALID", ReorderMethod::INVALID)
      .value("SEQ_BATCH_NUMBER", ReorderMethod::SEQ_BATCH_NUMBER)
      .value("SEQ_PACKETS_PER_BATCH", ReorderMethod::SEQ_PACKETS_PER_BATCH);

  py::enum_<ReorderMissingAction>(m, "ReorderMissingAction")
      .value("DROP", ReorderMissingAction::DROP)
      .value("PASSTHROUGH", ReorderMissingAction::PASSTHROUGH)
      .value("INVALID", ReorderMissingAction::INVALID);

  py::enum_<ReorderDataType>(m, "ReorderDataType")
      .value("SAME", ReorderDataType::SAME)
      .value("INT4", ReorderDataType::INT4)
      .value("INT8", ReorderDataType::INT8)
      .value("INT16", ReorderDataType::INT16)
      .value("INT32", ReorderDataType::INT32)
      .value("FP16", ReorderDataType::FP16)
      .value("BF16", ReorderDataType::BF16)
      .value("FP32", ReorderDataType::FP32)
      .value("FP64", ReorderDataType::FP64)
      .value("INVALID", ReorderDataType::INVALID);

  py::enum_<ReorderEndianness>(m, "ReorderEndianness")
      .value("HOST", ReorderEndianness::HOST)
      .value("NETWORK", ReorderEndianness::NETWORK)
      .value("INVALID", ReorderEndianness::INVALID);

  py::enum_<LogLevel::Level>(m, "LogLevel")
      .value("TRACE", LogLevel::TRACE)
      .value("DEBUG", LogLevel::DEBUG)
      .value("INFO", LogLevel::INFO)
      .value("WARN", LogLevel::WARN)
      .value("ERROR", LogLevel::ERROR)
      .value("CRITICAL", LogLevel::CRITICAL)
      .value("OFF", LogLevel::OFF);

  py::enum_<ErrorGlobalStats>(m, "ErrorGlobalStats")
      .value("OUT_OF_RX_BUFFERS", ErrorGlobalStats::OUT_OF_RX_BUFFERS)
      .value("RX_QUEUE_FULL", ErrorGlobalStats::RX_QUEUE_FULL)
      .value("METADATA_BUF_DEPLETED", ErrorGlobalStats::METADATA_BUF_DEPLETED)
      .value("SENTINEL", ErrorGlobalStats::SENTINEL);
}

void bind_config_types(py::module_ &m) {
  py::class_<ReorderBurstInfo>(m, "ReorderBurstInfo")
      .def(py::init<>())
      .def_readwrite("batch_id", &ReorderBurstInfo::batch_id)
      .def_readwrite("source_packet_count",
                     &ReorderBurstInfo::source_packet_count)
      .def_readwrite("packets_per_batch", &ReorderBurstInfo::packets_per_batch)
      .def_readwrite("payload_len", &ReorderBurstInfo::payload_len)
      .def_readwrite("aggregate_len", &ReorderBurstInfo::aggregate_len)
      .def_readwrite("burst_flags", &ReorderBurstInfo::burst_flags);

  py::class_<RDMAMemoryRegion>(m, "RDMAMemoryRegion")
      .def(py::init<>())
      .def_readwrite("address", &RDMAMemoryRegion::address)
      .def_readwrite("length", &RDMAMemoryRegion::length)
      .def_readwrite("rkey", &RDMAMemoryRegion::rkey)
      .def_readwrite("access", &RDMAMemoryRegion::access);

  py::class_<BurstHeaderParams>(m, "BurstHeaderParams")
      .def(py::init<>())
      .def_readwrite("num_pkts", &BurstHeaderParams::num_pkts)
      .def_readwrite("port_id", &BurstHeaderParams::port_id)
      .def_readwrite("q_id", &BurstHeaderParams::q_id)
      .def_readwrite("num_segs", &BurstHeaderParams::num_segs)
      .def_readwrite("nbytes", &BurstHeaderParams::nbytes)
      .def_readwrite("first_pkt_addr", &BurstHeaderParams::first_pkt_addr)
      .def_readwrite("max_pkt", &BurstHeaderParams::max_pkt)
      .def_readwrite("max_pkt_size", &BurstHeaderParams::max_pkt_size)
      .def_readwrite("gpu_pkt0_idx", &BurstHeaderParams::gpu_pkt0_idx)
      .def_readwrite("gpu_pkt0_addr", &BurstHeaderParams::gpu_pkt0_addr)
      .def_readwrite("burst_flags", &BurstHeaderParams::burst_flags);

  py::class_<BurstHeader>(m, "BurstHeader")
      .def(py::init<>())
      .def_readwrite("hdr", &BurstHeader::hdr);

  py::class_<BurstParams>(m, "BurstParams")
      .def(py::init<>())
      .def_readwrite("hdr", &BurstParams::hdr)
      .def_property(
          "connection_id", [](const BurstParams& burst) { return get_connection_id(&burst); },
          [](BurstParams& burst, uintptr_t conn_id) { set_connection_id(&burst, conn_id); })
      .def_property_readonly("rdma_status",
                             [](const BurstParams& burst) { return burst.transport_hdr.status; })
      .def_property_readonly("rdma_is_tx",
                             [](const BurstParams& burst) { return burst.transport_hdr.tx; })
      .def_property(
          "rdma_wr_id", [](const BurstParams& burst) { return burst.transport_hdr.wr_id; },
          [](BurstParams& burst, uint64_t wr_id) { burst.transport_hdr.wr_id = wr_id; });

  py::class_<S3WriterConfig>(m, "S3WriterConfig")
      .def(py::init<>())
      .def_readwrite("bucket", &S3WriterConfig::bucket)
      .def_readwrite("region", &S3WriterConfig::region)
      .def_readwrite("endpoint_override", &S3WriterConfig::endpoint_override)
      .def_readwrite("path_style", &S3WriterConfig::path_style)
      .def_readwrite("aws_sdk_already_initialized",
                     &S3WriterConfig::aws_sdk_already_initialized)
      .def_readwrite("max_inflight_uploads",
                     &S3WriterConfig::max_inflight_uploads)
      .def_readwrite("max_staged_bytes", &S3WriterConfig::max_staged_bytes);

  py::class_<S3WriteStatus>(m, "S3WriteStatus")
      .def(py::init<>())
      .def_readwrite("completed_objects", &S3WriteStatus::completed_objects)
      .def_readwrite("failed_objects", &S3WriteStatus::failed_objects)
      .def_readwrite("bytes_uploaded", &S3WriteStatus::bytes_uploaded);

  py::class_<PyS3WriteHandle>(m, "S3WriteHandle")
      .def("poll", &PyS3WriteHandle::poll,
           "Return (Status, S3WriteStatus) for an asynchronous S3 write")
      .def("wait", &PyS3WriteHandle::wait,
           "Wait for asynchronous S3 writes and return S3WriteStatus")
      .def("destroy", &PyS3WriteHandle::destroy,
           "Release asynchronous S3 write resources");

  py::class_<PyS3Writer>(m, "S3Writer")
      .def(py::init<const S3WriterConfig &>(), "config"_a)
      .def("write_raw_objects_async", &PyS3Writer::write_raw_objects_async,
           "burst"_a, "object_prefix"_a, "packet_data_offset"_a = 0)
      .def("write_raw_objects", &PyS3Writer::write_raw_objects, "burst"_a,
           "object_prefix"_a, "packet_data_offset"_a = 0)
      .def("destroy", &PyS3Writer::destroy,
           "Release S3 writer resources");

  py::class_<RDMAConfig>(m, "RDMAConfig")
      .def(py::init<>())
      .def_readwrite("mode", &RDMAConfig::mode_)
      .def_readwrite("transport_mode", &RDMAConfig::xmode_)
      .def_readwrite("port", &RDMAConfig::port_);

  py::class_<CommonQueueConfig>(m, "CommonQueueConfig")
      .def(py::init<>())
      .def_readwrite("name", &CommonQueueConfig::name_)
      .def_readwrite("id", &CommonQueueConfig::id_)
      .def_readwrite("batch_size", &CommonQueueConfig::batch_size_)
      .def_readwrite("split_boundary", &CommonQueueConfig::split_boundary_)
      .def_readwrite("cpu_core", &CommonQueueConfig::cpu_core_)
      .def_readwrite("memory_regions", &CommonQueueConfig::mrs_)
      .def_readwrite("offloads", &CommonQueueConfig::offloads_);

  py::class_<MemoryRegionConfig>(m, "MemoryRegionConfig")
      .def(py::init<>())
      .def_readwrite("name", &MemoryRegionConfig::name_)
      .def_readwrite("kind", &MemoryRegionConfig::kind_)
      .def_readwrite("affinity", &MemoryRegionConfig::affinity_)
      .def_readwrite("access", &MemoryRegionConfig::access_)
      .def_readwrite("buf_size", &MemoryRegionConfig::buf_size_)
      .def_readwrite("adj_size", &MemoryRegionConfig::adj_size_)
      .def_readwrite("ttl_size", &MemoryRegionConfig::ttl_size_)
      .def_readwrite("num_bufs", &MemoryRegionConfig::num_bufs_)
      .def_readwrite("owned", &MemoryRegionConfig::owned_);

  py::class_<ExternalMemoryRegion>(m, "ExternalMemoryRegion")
      .def(py::init([](uintptr_t address, size_t capacity) {
             return ExternalMemoryRegion{reinterpret_cast<void*>(address), capacity};
           }),
           "address"_a, "capacity"_a)
      .def_property(
          "address",
          [](const ExternalMemoryRegion& region) {
            return reinterpret_cast<uintptr_t>(region.data);
          },
          [](ExternalMemoryRegion& region, uintptr_t address) {
            region.data = reinterpret_cast<void*>(address);
          })
      .def_readwrite("capacity", &ExternalMemoryRegion::capacity);

  py::class_<MemoryRegionRequirement>(m, "MemoryRegionRequirement")
      .def(py::init<>())
      .def_readonly("kind", &MemoryRegionRequirement::kind)
      .def_readonly("slot_size", &MemoryRegionRequirement::slot_size)
      .def_readonly("num_bufs", &MemoryRegionRequirement::num_bufs)
      .def_readonly("capacity", &MemoryRegionRequirement::capacity)
      .def_readonly("alignment", &MemoryRegionRequirement::alignment);

  py::class_<RxQueueConfig>(m, "RxQueueConfig")
      .def(py::init<>())
      .def_readwrite("common", &RxQueueConfig::common_)
      .def_readwrite("timeout_us", &RxQueueConfig::timeout_us_)
      .def_readwrite("poll_mode", &RxQueueConfig::poll_mode_)
      .def_readwrite("cqe_compression", &RxQueueConfig::cqe_compression_);

  py::enum_<TxBufferMode>(m, "TxBufferMode")
      .value("CYCLIC", TxBufferMode::CYCLIC)
      .value("SHARED", TxBufferMode::SHARED);

  py::class_<TxQueueConfig>(m, "TxQueueConfig")
      .def(py::init<>())
      .def_readwrite("common", &TxQueueConfig::common_)
      .def_readwrite("poll_mode", &TxQueueConfig::poll_mode_)
      .def_readwrite("buffer_mode", &TxQueueConfig::buffer_mode_)
      .def_readwrite("max_inflight_sends", &TxQueueConfig::max_inflight_sends_);

  py::class_<VlanActionConfig>(m, "VlanActionConfig")
      .def(py::init<>())
      .def_readwrite("vlan_id", &VlanActionConfig::vlan_id_)
      .def_readwrite("pcp", &VlanActionConfig::pcp_)
      .def_readwrite("dei", &VlanActionConfig::dei_)
      .def_readwrite("ethertype", &VlanActionConfig::ethertype_);

  py::class_<TunnelConfig>(m, "TunnelConfig")
      .def(py::init<>())
      .def_readwrite("type", &TunnelConfig::type_)
      .def_readwrite("outer_eth_src", &TunnelConfig::outer_eth_src_)
      .def_readwrite("outer_eth_dst", &TunnelConfig::outer_eth_dst_)
      .def_readwrite("outer_ipv4_src", &TunnelConfig::outer_ipv4_src_)
      .def_readwrite("outer_ipv4_dst", &TunnelConfig::outer_ipv4_dst_)
      .def_readwrite("outer_ipv4_ttl", &TunnelConfig::outer_ipv4_ttl_)
      .def_readwrite("outer_ipv4_tos", &TunnelConfig::outer_ipv4_tos_)
      .def_readwrite("outer_udp_src", &TunnelConfig::outer_udp_src_)
      .def_readwrite("outer_udp_dst", &TunnelConfig::outer_udp_dst_)
      .def_readwrite("vni", &TunnelConfig::vni_)
      .def_readwrite("gre_protocol", &TunnelConfig::gre_protocol_)
      .def_readwrite("tni", &TunnelConfig::tni_)
      .def_readwrite("flow_id", &TunnelConfig::flow_id_);

  py::class_<FlowAction>(m, "FlowAction")
      .def(py::init<>())
      .def_readwrite("type", &FlowAction::type_)
      .def_readwrite("id", &FlowAction::id_)
      .def_readwrite("ids", &FlowAction::ids_)
      .def_readwrite("vlan", &FlowAction::vlan_)
      .def_readwrite("tunnel", &FlowAction::tunnel_);

  py::class_<EthernetMatch>(m, "EthernetMatch")
      .def(py::init<>())
      .def_readwrite("match_src", &EthernetMatch::match_src_)
      .def_readwrite("src", &EthernetMatch::src_)
      .def_readwrite("match_dst", &EthernetMatch::match_dst_)
      .def_readwrite("dst", &EthernetMatch::dst_);

  py::class_<FlexItemMatch>(m, "FlexItemMatch")
      .def(py::init<>())
      .def_readwrite("flex_item_id", &FlexItemMatch::flex_item_id_)
      .def_readwrite("val", &FlexItemMatch::val_)
      .def_readwrite("mask", &FlexItemMatch::mask_);

  py::class_<FlowMatch>(m, "FlowMatch")
      .def(py::init<>())
      .def_readwrite("type", &FlowMatch::type_)
      .def_readwrite("udp_src", &FlowMatch::udp_src_)
      .def_readwrite("udp_dst", &FlowMatch::udp_dst_)
      .def_readwrite("ipv4_len", &FlowMatch::ipv4_len_)
      .def_readwrite("ipv4_src", &FlowMatch::ipv4_src_)
      .def_readwrite("ipv4_dst", &FlowMatch::ipv4_dst_)
      .def_readwrite("flex_item_match", &FlowMatch::flex_item_match_)
      .def_readwrite("ethernet_match", &FlowMatch::ethernet_match_);

  py::class_<FlowConfig>(m, "FlowConfig")
      .def(py::init<>())
      .def_readwrite("name", &FlowConfig::name_)
      .def_readwrite("id", &FlowConfig::id_)
      .def_readwrite("action", &FlowConfig::action_)
      .def_readwrite("actions", &FlowConfig::actions_)
      .def_readwrite("match", &FlowConfig::match_);

  py::class_<FlowRuleConfig>(m, "FlowRuleConfig")
      .def(py::init<>())
      .def_readwrite("name", &FlowRuleConfig::name_)
      .def_readwrite("action", &FlowRuleConfig::action_)
      .def_readwrite("actions", &FlowRuleConfig::actions_)
      .def_readwrite("match", &FlowRuleConfig::match_);

  py::class_<FlowOpResult>(m, "FlowOpResult")
      .def(py::init<>())
      .def_readwrite("op_id", &FlowOpResult::op_id_)
      .def_readwrite("type", &FlowOpResult::type_)
      .def_readwrite("status", &FlowOpResult::status_)
      .def_readwrite("flow_id", &FlowOpResult::flow_id_)
      .def_readwrite("flow_ids", &FlowOpResult::flow_ids_);

  py::class_<ResourceOpResult>(m, "ResourceOpResult")
      .def(py::init<>())
      .def_readwrite("op_id", &ResourceOpResult::op_id_)
      .def_readwrite("type", &ResourceOpResult::type_)
      .def_readwrite("state", &ResourceOpResult::state_)
      .def_readwrite("status", &ResourceOpResult::status_)
      .def_readwrite("memory_region", &ResourceOpResult::memory_region_)
      .def_readwrite("port_id", &ResourceOpResult::port_id_)
      .def_readwrite("queue_id", &ResourceOpResult::queue_id_);

  py::class_<CommonConfig>(m, "CommonConfig")
      .def(py::init<>())
      .def_readwrite("version", &CommonConfig::version)
      .def_readwrite("master_core", &CommonConfig::master_core_)
      .def_readwrite("direction", &CommonConfig::dir)
      .def_readwrite("stream_type", &CommonConfig::stream_type)
      .def_readwrite("protocol", &CommonConfig::protocol)
      .def_readwrite("engine", &CommonConfig::engine)
      .def_readwrite("engine_type", &CommonConfig::engine_type)
      .def_readwrite("loopback", &CommonConfig::loopback_);

  py::class_<SocketConfig>(m, "SocketConfig")
      .def(py::init<>())
      .def_readwrite("mode", &SocketConfig::mode_)
      .def_readwrite("local_addr", &SocketConfig::local_addr_)
      .def_readwrite("remote_addr", &SocketConfig::remote_addr_)
      .def_readwrite("local_ip", &SocketConfig::local_ip_)
      .def_readwrite("remote_ip", &SocketConfig::remote_ip_)
      .def_readwrite("local_port", &SocketConfig::local_port_)
      .def_readwrite("remote_port", &SocketConfig::remote_port_)
      .def_readwrite("max_payload_size", &SocketConfig::max_payload_size_)
      .def_readwrite("max_burst_interval_ms",
                     &SocketConfig::max_burst_interval_ms_)
      .def_readwrite("min_ipg_ns", &SocketConfig::min_ipg_ns_)
      .def_readwrite("retry_connect_s", &SocketConfig::retry_connect_s_);

  py::class_<RoCEConfig>(m, "RoCEConfig")
      .def(py::init<>())
      .def_readwrite("transport_mode", &RoCEConfig::transport_mode_);

  py::class_<FlexItemConfig>(m, "FlexItemConfig")
      .def(py::init<>())
      .def_readwrite("name", &FlexItemConfig::name_)
      .def_readwrite("id", &FlexItemConfig::id_)
      .def_readwrite("udp_dst_port", &FlexItemConfig::udp_dst_port_)
      .def_readwrite("offset", &FlexItemConfig::offset_);

  py::class_<ReorderBitFieldConfig>(m, "ReorderBitFieldConfig")
      .def(py::init<>())
      .def_readwrite("bit_offset", &ReorderBitFieldConfig::bit_offset_)
      .def_readwrite("bit_width", &ReorderBitFieldConfig::bit_width_);

  py::class_<ReorderSeqBatchNumberConfig>(m, "ReorderSeqBatchNumberConfig")
      .def(py::init<>())
      .def_readwrite("sequence_number",
                     &ReorderSeqBatchNumberConfig::sequence_number_)
      .def_readwrite("batch_number",
                     &ReorderSeqBatchNumberConfig::batch_number_)
      .def_readwrite("packets_per_batch",
                     &ReorderSeqBatchNumberConfig::packets_per_batch_);

  py::class_<ReorderSeqPacketsPerBatchConfig>(m,
                                              "ReorderSeqPacketsPerBatchConfig")
      .def(py::init<>())
      .def_readwrite("sequence_number",
                     &ReorderSeqPacketsPerBatchConfig::sequence_number_)
      .def_readwrite("packets_per_batch",
                     &ReorderSeqPacketsPerBatchConfig::packets_per_batch_);

  py::class_<ReorderDataTypesConfig>(m, "ReorderDataTypesConfig")
      .def(py::init<>())
      .def_readwrite("enabled", &ReorderDataTypesConfig::enabled_)
      .def_readwrite("input_type", &ReorderDataTypesConfig::input_type_)
      .def_readwrite("output_type", &ReorderDataTypesConfig::output_type_)
      .def_readwrite("input_endianness",
                     &ReorderDataTypesConfig::input_endianness_);

  py::class_<ReorderConfig>(m, "ReorderConfig")
      .def(py::init<>())
      .def_readwrite("name", &ReorderConfig::name_)
      .def_readwrite("reorder_engine", &ReorderConfig::reorder_engine_)
      .def_readwrite("cyclic_sequence", &ReorderConfig::cyclic_sequence_)
      .def_readwrite("reorder_type", &ReorderConfig::reorder_type_)
      .def_readwrite("memory_region", &ReorderConfig::memory_region_)
      .def_readwrite("payload_byte_offset", &ReorderConfig::payload_byte_offset_)
      .def_readwrite("packet_size", &ReorderConfig::packet_size_)
      .def_readwrite("flow_ids", &ReorderConfig::flow_ids_)
      .def_readwrite("method", &ReorderConfig::method_)
      .def_readwrite("missing_action", &ReorderConfig::missing_action_)
      .def_readwrite("seq_batch_number", &ReorderConfig::seq_batch_number_)
      .def_readwrite("seq_packets_per_batch", &ReorderConfig::seq_packets_per_batch_)
      .def_readwrite("data_types", &ReorderConfig::data_types_);

  py::class_<RxConfig>(m, "RxConfig")
      .def(py::init<>())
      .def_readwrite("flow_isolation", &RxConfig::flow_isolation_)
      .def_readwrite("hardware_timestamps", &RxConfig::hardware_timestamps_)
      .def_readwrite("dynamic_flow_capacity",
                     &RxConfig::dynamic_flow_capacity_)
      .def_readwrite("queues", &RxConfig::queues_)
      .def_readwrite("flows", &RxConfig::flows_)
      .def_readwrite("flex_items", &RxConfig::flex_items_)
      .def_readwrite("reorder_configs", &RxConfig::reorder_configs_);

  py::class_<TxConfig>(m, "TxConfig")
      .def(py::init<>())
      .def_readwrite("accurate_send", &TxConfig::accurate_send_)
      .def_readwrite("queues", &TxConfig::queues_)
      .def_readwrite("flows", &TxConfig::flows_);

  py::class_<InterfaceConfig>(m, "InterfaceConfig")
      .def(py::init<>())
      .def_readwrite("name", &InterfaceConfig::name_)
      .def_readwrite("address", &InterfaceConfig::address_)
      .def_readwrite("port_id", &InterfaceConfig::port_id_)
      .def_readwrite("socket", &InterfaceConfig::socket_)
      .def_readwrite("roce", &InterfaceConfig::roce_)
      .def_readwrite("rdma", &InterfaceConfig::rdma_)
      .def_readwrite("rx", &InterfaceConfig::rx_)
      .def_readwrite("tx", &InterfaceConfig::tx_);

  py::class_<NetworkConfig>(m, "NetworkConfig")
      .def(py::init<>())
      .def_readwrite("common", &NetworkConfig::common_)
      .def_readwrite("memory_regions", &NetworkConfig::mrs_)
      .def_readwrite("interfaces", &NetworkConfig::ifs_)
      .def_readwrite("debug", &NetworkConfig::debug_)
      .def_readwrite("tx_meta_buffers", &NetworkConfig::tx_meta_buffers_)
      .def_readwrite("rx_meta_buffers", &NetworkConfig::rx_meta_buffers_)
      .def_readwrite("log_level", &NetworkConfig::log_level_);
}

} // namespace

PYBIND11_MODULE(_daqiri, m) {
  m.doc() = "Python bindings for the DAQIRI packet I/O library";

  m.attr("ADV_NETWORK_HEADER_SIZE_BYTES") = ADV_NETWORK_HEADER_SIZE_BYTES;
  m.attr("MAX_NUM_RX_QUEUES") = MAX_NUM_RX_QUEUES;
  m.attr("MAX_NUM_TX_QUEUES") = MAX_NUM_TX_QUEUES;
  m.attr("MAX_INTERFACES") = MAX_INTERFACES;
  m.attr("MAX_NUM_SEGS") = MAX_NUM_SEGS;
  m.attr("DAQIRI_BURST_FLAG_REORDERED") = DAQIRI_BURST_FLAG_REORDERED;
  m.attr("DAQIRI_BURST_FLAG_REORDER_TIMEOUT") =
      DAQIRI_BURST_FLAG_REORDER_TIMEOUT;
  m.attr("DAQIRI_BURST_FLAG_DIRECT_PLACED") = DAQIRI_BURST_FLAG_DIRECT_PLACED;
  m.attr("__version__") = version_string();
  m.attr("__version_info__") =
      py::make_tuple(version_year(), version_month(), version_patch());
  m.attr("__abi_version__") = abi_version();
  m.attr("DAQIRI_VERSION") = DAQIRI_VERSION;
  m.attr("DAQIRI_VERSION_YEAR") = DAQIRI_VERSION_YEAR;
  m.attr("DAQIRI_VERSION_MONTH") = DAQIRI_VERSION_MONTH;
  m.attr("DAQIRI_VERSION_PATCH") = DAQIRI_VERSION_PATCH;
  m.attr("DAQIRI_ABI_VERSION") = DAQIRI_ABI_VERSION;
  m.attr("MEM_ACCESS_LOCAL") =
      py::int_(static_cast<uint32_t>(MEM_ACCESS_LOCAL));
  m.attr("MEM_ACCESS_RDMA_WRITE") =
      py::int_(static_cast<uint32_t>(MEM_ACCESS_RDMA_WRITE));
  m.attr("MEM_ACCESS_RDMA_READ") =
      py::int_(static_cast<uint32_t>(MEM_ACCESS_RDMA_READ));
  m.attr("MEM_ACCESS_RELAXED_ORDERING") =
      py::int_(static_cast<uint32_t>(MEM_ACCESS_RELAXED_ORDERING));
  m.attr("IPPROTO_UDP") = kIpProtoUdp;

  bind_enums(m);
  bind_config_types(m);

  m.def("daqiri_init", &daqiri_init_from_python, "config"_a, "bindings"_a = MemoryRegionBindings{},
        "Initialize DAQIRI from a YAML path, YAML string, dict, or config-like "
        "object");
  m.def(
      "daqiri_init_from_yaml_string",
      [](const std::string &yaml, const MemoryRegionBindings &bindings) {
        return daqiri_init_from_yaml_string(yaml, bindings);
      },
      "yaml_string"_a, "bindings"_a = MemoryRegionBindings{},
      py::call_guard<py::gil_scoped_release>());
  m.def(
      "daqiri_init_from_yaml_file",
      [](const std::string& path, const MemoryRegionBindings& bindings) {
        return daqiri_init_from_yaml_file(path, bindings);
      },
      "yaml_path"_a, "bindings"_a = MemoryRegionBindings{},
      py::call_guard<py::gil_scoped_release>());
  m.def(
      "get_memory_region_requirements",
      [](const NetworkConfig &config) {
        MemoryRegionRequirements requirements;
        const Status status = get_memory_region_requirements(config, requirements);
        return py::make_tuple(status, requirements);
      },
      "config"_a);
  m.def(
      "parse_network_config",
      [](const std::string &yaml_string_or_path) {
        NetworkConfig config;
        const Status status = parse_network_config(yaml_string_or_path, config);
        return py::make_tuple(status, config);
      },
      "yaml_string_or_path"_a);
  m.def(
      "parse_network_config_from_yaml_string",
      [](const std::string &yaml_string) {
        NetworkConfig config;
        const Status status =
            parse_network_config_from_yaml_string(yaml_string, config);
        return py::make_tuple(status, config);
      },
      "yaml_string"_a);
  m.def(
      "parse_network_config_from_yaml_file",
      [](const std::string &yaml_path) {
        NetworkConfig config;
        const Status status =
            parse_network_config_from_yaml_file(yaml_path, config);
        return py::make_tuple(status, config);
      },
      "yaml_path"_a);

  m.def("get_engine_type", static_cast<EngineType (*)()>(&get_engine_type),
        "Get the current engine type");
  m.def("get_stream_type", &get_stream_type, "Get the current stream type");
  m.def("version_string", &version_string, "Get the DAQIRI package version");
  m.def("version_year", &version_year, "Get the DAQIRI CalVer year");
  m.def("version_month", &version_month, "Get the DAQIRI CalVer month");
  m.def("version_patch", &version_patch, "Get the DAQIRI CalVer patch number");
  m.def("abi_version", &abi_version, "Get the DAQIRI shared library ABI version");
  m.def("engine_type_from_string", &engine_type_from_string, "str"_a,
        "Convert a string to an engine type");
  m.def("engine_type_to_string", &engine_type_to_string, "type"_a,
        "Convert an engine type to a string");
  m.def("stream_type_from_string", &stream_type_from_string, "str"_a);
  m.def("stream_type_to_string", &stream_type_to_string, "type"_a);
  m.def("socket_protocol_from_string", &socket_protocol_from_string, "str"_a);
  m.def("socket_protocol_to_string", &socket_protocol_to_string, "protocol"_a);
  m.def("reorder_data_type_from_string", &reorder_data_type_from_string,
        "str"_a);
  m.def("reorder_data_type_to_string", &reorder_data_type_to_string, "type"_a);
  m.def("reorder_endianness_from_string", &reorder_endianness_from_string,
        "str"_a);
  m.def("reorder_endianness_to_string", &reorder_endianness_to_string,
        "endianness"_a);
  m.def("log_level_to_string", &LogLevel::to_string, "level"_a);
  m.def("log_level_from_string", &LogLevel::from_string, "str"_a);

  m.def("create_burst_params", &create_burst_params,
        py::return_value_policy::reference);
  m.def("create_tx_burst_params", &create_tx_burst_params,
        py::return_value_policy::reference);

  m.def("set_header", &set_header, "burst"_a, "port"_a, "q"_a, "num"_a,
        "segs"_a);
  m.def("set_num_packets", &set_num_packets, "burst"_a, "num"_a);
  m.def("get_num_packets", &get_num_packets, "burst"_a);
  m.def("get_q_id", &get_q_id, "burst"_a);
  m.def("set_connection_id", &set_connection_id, "burst"_a, "conn_id"_a);
  m.def("get_connection_id", &get_connection_id, "burst"_a);

  m.def(
      "get_segment_packet_ptr",
      [](BurstParams *burst, int seg, int idx) {
        return reinterpret_cast<uintptr_t>(
            get_segment_packet_ptr(burst, seg, idx));
      },
      "burst"_a, "seg"_a, "idx"_a,
      "Return the packet segment data pointer as an integer address");
  m.def(
      "get_packet_ptr",
      [](BurstParams *burst, int idx) {
        return reinterpret_cast<uintptr_t>(get_packet_ptr(burst, idx));
      },
      "burst"_a, "idx"_a,
      "Return the packet data pointer as an integer address");
  m.def("get_segment_packet_length", &get_segment_packet_length, "burst"_a,
        "seg"_a, "idx"_a);
  m.def("get_packet_length", &get_packet_length, "burst"_a, "idx"_a);
  m.def("get_packet_flow_id", &get_packet_flow_id, "burst"_a, "idx"_a);
  m.def(
      "get_packet_rx_timestamp",
      [](BurstParams *burst, int idx) {
        uint64_t timestamp_ns = 0;
        const Status status =
            get_packet_rx_timestamp(burst, idx, &timestamp_ns);
        return py::make_tuple(status, timestamp_ns);
      },
      "burst"_a, "idx"_a,
      "Return (Status, RX timestamp nanoseconds) for a packet");

  m.def(
      "request_packet_tx_timestamp",
      [](BurstParams* burst, int idx) {
        TxTimestampId id = INVALID_TX_TIMESTAMP_ID;
        const auto status = request_packet_tx_timestamp(burst, idx, &id);
        return py::make_tuple(status, id);
      },
      "burst"_a, "idx"_a, "Return (Status, request ID) before submitting a TX packet");
  m.def(
      "get_packet_tx_timestamp",
      [](TxTimestampId id) {
        uint64_t timestamp_ns = 0;
        const auto status = get_packet_tx_timestamp(id, &timestamp_ns);
        return py::make_tuple(status, timestamp_ns);
      },
      "id"_a, "Return (Status, NIC TX completion timestamp nanoseconds)");
  m.def("release_tx_timestamp", &release_tx_timestamp, "id"_a,
        "Release a pending or completed TX timestamp request");
  m.def("get_burst_tot_byte", &get_burst_tot_byte, "burst"_a);
  m.def("daqiri_write_raw_to_file", &daqiri_write_raw_to_file, "burst"_a,
        "absolute_path"_a, "file_prefix"_a, "packet_data_offset"_a,
        py::call_guard<py::gil_scoped_release>());
  m.def("daqiri_write_pcap_to_file", &daqiri_write_pcap_to_file, "burst"_a,
        "absolute_path"_a, "file_prefix"_a,
        py::call_guard<py::gil_scoped_release>());

  m.def("copy_buffer_to_segment_packet", &copy_buffer_to_segment_packet_impl,
        "burst"_a, "seg"_a, "idx"_a, "data"_a, "nbytes"_a = py::none(),
        "src_offset"_a = 0, "dst_offset"_a = 0,
        "Copy a Python buffer into a CPU or CUDA packet segment");
  m.def(
      "copy_buffer_to_packet",
      [](BurstParams *burst, int idx, py::buffer data, py::object nbytes_obj,
         size_t src_offset, size_t dst_offset) {
        return copy_buffer_to_segment_packet_impl(
            burst, 0, idx, data, nbytes_obj, src_offset, dst_offset);
      },
      "burst"_a, "idx"_a, "data"_a, "nbytes"_a = py::none(), "src_offset"_a = 0,
      "dst_offset"_a = 0,
      "Copy a Python buffer into segment 0 of a CPU or CUDA packet");
  m.def("get_segment_packet_bytes", &segment_packet_bytes_impl, "burst"_a,
        "seg"_a, "idx"_a, "nbytes"_a = py::none(), "src_offset"_a = 0,
        "Copy a CPU or CUDA packet segment into Python bytes. Returns (Status, "
        "bytes).");
  m.def(
      "get_packet_bytes",
      [](BurstParams *burst, int idx, py::object nbytes_obj,
         size_t src_offset) {
        return segment_packet_bytes_impl(burst, 0, idx, nbytes_obj, src_offset);
      },
      "burst"_a, "idx"_a, "nbytes"_a = py::none(), "src_offset"_a = 0,
      "Copy segment 0 into Python bytes. Returns (Status, bytes).");

  m.def("is_tx_burst_available", &is_tx_burst_available, "burst"_a,
        py::call_guard<py::gil_scoped_release>());
  m.def("get_tx_packet_burst", &get_tx_packet_burst, "burst"_a,
        py::call_guard<py::gil_scoped_release>());
  m.def(
      "clone_tx_burst",
      [](const BurstParams* source, uint32_t mask) {
        BurstParams* clone = nullptr;
        Status status;
        {
          py::gil_scoped_release release;
          status = clone_tx_burst(source, mask, &clone);
        }
        return py::make_tuple(status, py::cast(clone, py::return_value_policy::reference));
      },
      "source"_a, "shared_segment_mask"_a,
      "Clone selected TX segments by reference; returns (Status, burst).");
  m.def("send_tx_burst", py::overload_cast<BurstParams*>(&send_tx_burst), "burst"_a,
        py::call_guard<py::gil_scoped_release>());
  m.def("set_packet_lengths", &set_packet_lengths_from_vector, "burst"_a,
        "idx"_a, "lens"_a);
  m.def("set_all_packet_lengths", &set_all_packet_lengths_from_vector,
        "burst"_a, "lens"_a);
  m.def("set_packet_tx_time", &set_packet_tx_time, "burst"_a, "idx"_a,
        "time"_a);

  m.def(
      "set_eth_header",
      [](BurstParams *burst, int idx, const std::string &dst_addr) {
        char mac_bytes[6] = {};
        format_eth_addr(mac_bytes, dst_addr);
        return set_eth_header(burst, idx, mac_bytes);
      },
      "burst"_a, "idx"_a, "dst_addr"_a);
  m.def("set_ipv4_header", &set_ipv4_header, "burst"_a, "idx"_a, "ip_len"_a,
        "proto"_a, "src_host"_a, "dst_host"_a);
  m.def("set_udp_header", &set_udp_header, "burst"_a, "idx"_a, "udp_len"_a,
        "src_port"_a, "dst_port"_a);
  m.def(
      "set_udp_payload",
      [](BurstParams *burst, int idx, py::buffer data) {
        py::buffer_info info = data.request();
        const size_t nbytes = buffer_nbytes(info);
        if (nbytes > static_cast<size_t>(std::numeric_limits<int>::max())) {
          return Status::INVALID_PARAMETER;
        }
        return set_udp_payload(burst, idx, info.ptr, static_cast<int>(nbytes));
      },
      "burst"_a, "idx"_a, "data"_a);

  m.def(
      "get_rx_burst",
      [](int port, int q) {
        BurstParams *burst = nullptr;
        Status status = Status::SUCCESS;
        {
          py::gil_scoped_release release;
          status = get_rx_burst(&burst, port, q);
        }
        return py::make_tuple(
            status, py::cast(burst, py::return_value_policy::reference));
      },
      "port"_a, "q"_a);
  m.def(
      "get_rx_burst",
      [](int port) {
        BurstParams *burst = nullptr;
        Status status = Status::SUCCESS;
        {
          py::gil_scoped_release release;
          status = get_rx_burst(&burst, port);
        }
        return py::make_tuple(
            status, py::cast(burst, py::return_value_policy::reference));
      },
      "port"_a);
  m.def("get_rx_burst", []() {
    BurstParams *burst = nullptr;
    Status status = Status::SUCCESS;
    {
      py::gil_scoped_release release;
      status = get_rx_burst(&burst);
    }
    return py::make_tuple(status,
                          py::cast(burst, py::return_value_policy::reference));
  });
  m.def(
      "get_rx_burst_for_connection",
      [](uintptr_t conn_id, bool server) {
        BurstParams *burst = nullptr;
        Status status = Status::SUCCESS;
        {
          py::gil_scoped_release release;
          status = get_rx_burst(&burst, conn_id, server);
        }
        return py::make_tuple(
            status, py::cast(burst, py::return_value_policy::reference));
      },
      "conn_id"_a, "server"_a);

  m.def("free_packet", &free_packet, "burst"_a, "idx"_a);
  m.def("free_packet_segment", &free_packet_segment, "burst"_a, "seg"_a,
        "idx"_a);
  m.def("free_all_segment_packets", &free_all_segment_packets, "burst"_a,
        "seg"_a);
  m.def("free_all_packets_and_burst_rx", &free_all_packets_and_burst_rx,
        "burst"_a);
  m.def("free_all_packets_and_burst_tx", &free_all_packets_and_burst_tx,
        "Release an unsubmitted TX burst and all of its packet buffers.",
        "burst"_a);
  m.def("free_segment_packets_and_burst", &free_segment_packets_and_burst,
        "burst"_a, "seg"_a);
  m.def("free_tx_burst", &free_tx_burst, "burst"_a);
  m.def("free_rx_burst", &free_rx_burst, "burst"_a);
  m.def("free_tx_metadata", &free_tx_metadata, "burst"_a);
  m.def("free_rx_metadata", &free_rx_metadata, "burst"_a);

  m.def(
      "get_mac_addr",
      [](int port) {
        char mac[6] = {};
        const Status status = get_mac_addr(port, mac);
        if (status != Status::SUCCESS) {
          return py::make_tuple(status, std::string());
        }
        char formatted[18] = {};
        std::snprintf(formatted, sizeof(formatted),
                      "%02x:%02x:%02x:%02x:%02x:%02x",
                      static_cast<unsigned char>(mac[0]),
                      static_cast<unsigned char>(mac[1]),
                      static_cast<unsigned char>(mac[2]),
                      static_cast<unsigned char>(mac[3]),
                      static_cast<unsigned char>(mac[4]),
                      static_cast<unsigned char>(mac[5]));
        return py::make_tuple(status, std::string(formatted));
      },
      "port"_a);
  m.def(
      "resolve_ipv4_mac",
      [](int port, uint32_t dst_host, uint32_t timeout_ms) {
        char mac[6] = {};
        Status status = Status::SUCCESS;
        {
          py::gil_scoped_release release;
          status = resolve_ipv4_mac(port, dst_host, mac, timeout_ms);
        }
        if (status != Status::SUCCESS) {
          return py::make_tuple(status, std::string());
        }
        char formatted[18] = {};
        std::snprintf(formatted, sizeof(formatted), "%02x:%02x:%02x:%02x:%02x:%02x",
                      static_cast<unsigned char>(mac[0]), static_cast<unsigned char>(mac[1]),
                      static_cast<unsigned char>(mac[2]), static_cast<unsigned char>(mac[3]),
                      static_cast<unsigned char>(mac[4]), static_cast<unsigned char>(mac[5]));
        return py::make_tuple(status, std::string(formatted));
      },
      "port"_a, "dst"_a, "timeout_ms"_a);
  m.def(
      "resolve_ipv4_mac",
      [](int port, const std::string& dst_addr, uint32_t timeout_ms) {
        char mac[6] = {};
        Status status = Status::SUCCESS;
        {
          py::gil_scoped_release release;
          status = resolve_ipv4_mac(port, dst_addr, mac, timeout_ms);
        }
        if (status != Status::SUCCESS) {
          return py::make_tuple(status, std::string());
        }
        char formatted[18] = {};
        std::snprintf(formatted, sizeof(formatted), "%02x:%02x:%02x:%02x:%02x:%02x",
                      static_cast<unsigned char>(mac[0]), static_cast<unsigned char>(mac[1]),
                      static_cast<unsigned char>(mac[2]), static_cast<unsigned char>(mac[3]),
                      static_cast<unsigned char>(mac[4]), static_cast<unsigned char>(mac[5]));
        return py::make_tuple(status, std::string(formatted));
      },
      "port"_a, "dst"_a, "timeout_ms"_a);
  m.def(
      "format_eth_addr",
      [](const std::string &addr) {
        char mac[6] = {};
        format_eth_addr(mac, addr);
        return py::bytes(mac, sizeof(mac));
      },
      "addr"_a);
  m.def("get_port_id", &get_port_id, "key"_a);
  m.def("drop_all_traffic", &drop_all_traffic, "port"_a);
  m.def("allow_all_traffic", &allow_all_traffic, "port"_a);
  m.def(
      "add_rx_flow_async",
      [](int port, const FlowRuleConfig &flow) {
        FlowOpId op_id = 0;
        const Status status = add_rx_flow_async(port, flow, &op_id);
        return py::make_tuple(status, op_id);
      },
      "port"_a, "flow"_a);
  m.def(
      "add_rx_flows_async",
      [](int port, const std::vector<FlowRuleConfig> &flows) {
        FlowOpId op_id = 0;
        const Status status = add_rx_flows_async(port, flows, &op_id);
        return py::make_tuple(status, op_id);
      },
      "port"_a, "flows"_a);
  m.def(
      "delete_flow_async",
      [](FlowId flow_id) {
        FlowOpId op_id = 0;
        const Status status = delete_flow_async(flow_id, &op_id);
        return py::make_tuple(status, op_id);
      },
      "flow_id"_a);
  m.def(
      "poll_flow_op",
      []() {
        FlowOpResult result;
        const Status status = poll_flow_op(&result);
        return py::make_tuple(status, result);
      });
  m.def(
      "add_memory_region_async",
      [](const MemoryRegionConfig& config) {
        ResourceOpId op_id = 0;
        return py::make_tuple(add_memory_region_async(config, &op_id), op_id);
      },
      "config"_a);
  m.def(
      "add_memory_region_async",
      [](const MemoryRegionConfig& config, const ExternalMemoryRegion& binding) {
        ResourceOpId op_id = 0;
        return py::make_tuple(add_memory_region_async(config, binding, &op_id), op_id);
      },
      "config"_a, "binding"_a);
  m.def(
      "delete_memory_region_async",
      [](const std::string& name) {
        ResourceOpId op_id = 0;
        return py::make_tuple(delete_memory_region_async(name, &op_id), op_id);
      },
      "name"_a);
  m.def(
      "add_rx_queue_async",
      [](int port, const RxQueueConfig& config) {
        ResourceOpId op_id = 0;
        return py::make_tuple(add_rx_queue_async(port, config, &op_id), op_id);
      },
      "port"_a, "config"_a);
  m.def(
      "delete_rx_queue_async",
      [](int port, int queue_id) {
        ResourceOpId op_id = 0;
        return py::make_tuple(delete_rx_queue_async(port, queue_id, &op_id), op_id);
      },
      "port"_a, "queue_id"_a);
  m.def(
      "add_tx_queue_async",
      [](int port, const TxQueueConfig& config) {
        ResourceOpId op_id = 0;
        return py::make_tuple(add_tx_queue_async(port, config, &op_id), op_id);
      },
      "port"_a, "config"_a);
  m.def(
      "delete_tx_queue_async",
      [](int port, int queue_id) {
        ResourceOpId op_id = 0;
        return py::make_tuple(delete_tx_queue_async(port, queue_id, &op_id), op_id);
      },
      "port"_a, "queue_id"_a);
  m.def("poll_resource_op", []() {
    ResourceOpResult result;
    const Status status = poll_resource_op(&result);
    return py::make_tuple(status, result);
  });
  m.def("get_num_rx_queues", &get_num_rx_queues, "port_id"_a);
  m.def("flush_port_queue", &flush_port_queue, "port"_a, "queue"_a);

  m.def(
      "set_reorder_cuda_stream",
      [](const std::string &interface_name, const std::string &reorder_name,
         uintptr_t stream) {
        return set_reorder_cuda_stream(interface_name, reorder_name,
                                       reinterpret_cast<cudaStream_t>(stream));
      },
      "interface_name"_a, "reorder_name"_a, "stream"_a = 0);
  m.def(
      "get_reorder_burst_info",
      [](BurstParams *burst) {
        ReorderBurstInfo info{};
        const Status status = get_reorder_burst_info(burst, &info);
        return py::make_tuple(status, info);
      },
      "burst"_a);
  m.def(
      "get_reorder_missing_info",
      [](BurstParams* burst) {
        ReorderMissingInfo info{};
        const Status status = get_reorder_missing_info(burst, &info);
        std::vector<uint32_t> missing;
        if (status == Status::SUCCESS) {
          missing.reserve(info.missing_packet_count);
          for (uint32_t word = 0; word < info.bitmap_word_count; ++word) {
            uint64_t bits = info.bitmap[word];
            while (bits != 0U) {
              const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
              missing.push_back(word * 64U + bit);
              bits &= bits - 1U;
            }
          }
        }
        return py::make_tuple(status, missing);
      },
      "burst"_a);
  m.def(
      "synchronize_burst_event",
      [](BurstParams *burst) {
        if (burst == nullptr) {
          return Status::NULL_PTR;
        }
        if (burst->event == nullptr) {
          return Status::SUCCESS;
        }
        const cudaError_t err = cudaEventSynchronize(burst->event);
        if (err != cudaSuccess) {
          DAQIRI_LOG_ERROR("cudaEventSynchronize failed: {}",
                           cudaGetErrorString(err));
          return Status::GENERIC_FAILURE;
        }
        return Status::SUCCESS;
      },
      "burst"_a, py::call_guard<py::gil_scoped_release>());

  m.def(
      "socket_connect_to_server",
      [](const std::string &server_addr, uint16_t server_port) {
        uintptr_t conn_id = 0;
        const Status status =
            socket_connect_to_server(server_addr, server_port, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a);
  m.def(
      "socket_connect_to_server",
      [](const std::string &server_addr, uint16_t server_port,
         const std::string &src_addr) {
        uintptr_t conn_id = 0;
        const Status status = socket_connect_to_server(server_addr, server_port,
                                                       src_addr, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a, "src_addr"_a);
  m.def(
      "socket_get_port_queue",
      [](uintptr_t conn_id) {
        uint16_t port = 0;
        uint16_t queue = 0;
        const Status status = socket_get_port_queue(conn_id, &port, &queue);
        return py::make_tuple(status, port, queue);
      },
      "conn_id"_a);
  m.def(
      "socket_get_server_conn_id",
      [](const std::string &server_addr, uint16_t server_port) {
        uintptr_t conn_id = 0;
        const Status status =
            socket_get_server_conn_id(server_addr, server_port, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a);
  m.def("socket_setsockopt", &socket_setsockopt_from_python, "conn_id"_a,
        "level"_a, "optname"_a, "value"_a);

  m.def(
      "socket_bind_udp",
      [](const std::string& local_addr, uint16_t local_port) {
        uintptr_t conn_id = 0;
        uint16_t bound_port = 0;
        const Status status = socket_bind_udp(local_addr, local_port, &conn_id, &bound_port);
        return py::make_tuple(status, conn_id, bound_port);
      },
      "local_addr"_a = "", "local_port"_a = 0);
  m.def(
      "socket_connect_udp",
      [](const std::string& remote_addr, uint16_t remote_port, const std::string& local_addr,
         uint16_t local_port) {
        uintptr_t conn_id = 0;
        uint16_t bound_port = 0;
        const Status status = socket_connect_udp(remote_addr, remote_port, local_addr, local_port,
                                                 &conn_id, &bound_port);
        return py::make_tuple(status, conn_id, bound_port);
      },
      "remote_addr"_a, "remote_port"_a, "local_addr"_a = "", "local_port"_a = 0);
  m.def(
      "socket_listen_tcp",
      [](const std::string& local_addr, uint16_t local_port) {
        uintptr_t listener_id = 0;
        uint16_t bound_port = 0;
        const Status status = socket_listen_tcp(local_addr, local_port, &listener_id, &bound_port);
        return py::make_tuple(status, listener_id, bound_port);
      },
      "local_addr"_a = "", "local_port"_a = 0);
  m.def(
      "socket_accept_tcp",
      [](uintptr_t listener_id) {
        uintptr_t conn_id = 0;
        const Status status = socket_accept_tcp(listener_id, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "listener_id"_a);
  m.def(
      "socket_connect_tcp",
      [](const std::string& remote_addr, uint16_t remote_port, const std::string& local_addr,
         uint16_t local_port) {
        uintptr_t conn_id = 0;
        uint16_t bound_port = 0;
        Status status;
        {
          py::gil_scoped_release release;
          status = socket_connect_tcp(remote_addr, remote_port, local_addr, local_port, &conn_id,
                                      &bound_port);
        }
        return py::make_tuple(status, conn_id, bound_port);
      },
      "remote_addr"_a, "remote_port"_a, "local_addr"_a = "", "local_port"_a = 0);
  m.def("socket_close", &socket_close, "socket_id"_a, py::call_guard<py::gil_scoped_release>());

  m.def(
      "rdma_connect_to_server",
      [](const std::string &server_addr, uint16_t server_port) {
        uintptr_t conn_id = 0;
        const Status status =
            rdma_connect_to_server(server_addr, server_port, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a);
  m.def(
      "rdma_connect_to_server",
      [](const std::string &server_addr, uint16_t server_port,
         const std::string &src_addr) {
        uintptr_t conn_id = 0;
        const Status status = rdma_connect_to_server(server_addr, server_port,
                                                     src_addr, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a, "src_addr"_a);
  m.def(
      "rdma_get_port_queue",
      [](uintptr_t conn_id) {
        uint16_t port = 0;
        uint16_t queue = 0;
        const Status status = rdma_get_port_queue(conn_id, &port, &queue);
        return py::make_tuple(status, port, queue);
      },
      "conn_id"_a);
  m.def(
      "rdma_get_server_conn_id",
      [](const std::string &server_addr, uint16_t server_port) {
        uintptr_t conn_id = 0;
        const Status status =
            rdma_get_server_conn_id(server_addr, server_port, &conn_id);
        return py::make_tuple(status, conn_id);
      },
      "server_addr"_a, "server_port"_a);
  m.def("rdma_set_header",
        py::overload_cast<BurstParams*, RDMAOpCode, uintptr_t, bool, int, uint64_t,
                          const std::string&>(&rdma_set_header),
        "burst"_a, "op_code"_a, "conn_id"_a, "is_server"_a, "num_pkts"_a, "wr_id"_a,
        "local_mr_name"_a);
  m.def("rdma_set_header",
        py::overload_cast<BurstParams*, RDMAOpCode, uintptr_t, bool, int, uint64_t,
                          const std::string&, uint32_t>(&rdma_set_header),
        "burst"_a, "op_code"_a, "conn_id"_a, "is_server"_a, "num_pkts"_a, "wr_id"_a,
        "local_mr_name"_a, "immediate_data"_a);
  m.def(
      "rdma_get_immediate_data",
      [](BurstParams* burst, bool with_length) -> py::tuple {
        uint32_t immediate_data = 0, write_length = 0;
        const auto status = with_length
                                ? rdma_get_immediate_data(burst, &immediate_data, &write_length)
                                : rdma_get_immediate_data(burst, &immediate_data);
        if (with_length) return py::make_tuple(status, immediate_data, write_length);
        return py::make_tuple(status, immediate_data);
      },
      "burst"_a, "with_length"_a = false);
  m.def(
      "rdma_get_memory_region",
      [](uintptr_t conn_id, const std::string& mr_name) {
        RDMAMemoryRegion region;
        const auto status = rdma_get_memory_region(conn_id, mr_name, &region);
        return py::make_tuple(status, region);
      },
      "conn_id"_a, "mr_name"_a);
  m.def("rdma_set_remote_memory", &rdma_set_remote_memory, "burst"_a, "region"_a, "offset"_a = 0);
  m.def("rdma_get_opcode", &rdma_get_opcode, "burst"_a);

  m.def("shutdown", &shutdown, "Shut down the active DAQIRI engine");
  m.def("pause_rx", &pause_rx, "Request pausing raw ibverbs RX workers");
  m.def("resume_rx", &resume_rx, "Request resuming raw ibverbs RX workers");
  m.def("print_stats", &print_stats, "Print DAQIRI engine statistics");
}

} // namespace daqiri
