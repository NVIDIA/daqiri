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

#include "tcp_devmem_pool.h"

#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <cstdio>
#include <limits>

#include "src/engine.h"
#include "tcp_devmem_netlink.h"

namespace daqiri::tcp_devmem {
namespace {

void check_cuda(CUresult result, const char* operation) {
  if (result != CUDA_SUCCESS) {
    const char* error = nullptr;
    cuGetErrorString(result, &error);
    throw std::runtime_error(std::string(operation) + ": " +
                             (error ? error : std::to_string(result)));
  }
}

unsigned int check_netdev(const std::string& name) {
  const unsigned int ifindex = if_nametoindex(name.c_str());
  if (ifindex == 0 || name.size() >= IFNAMSIZ) {
    throw std::runtime_error("Device Memory TCP requires the name of an existing mlx5 netdev: " +
                             name);
  }
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "Device Memory TCP ethtool socket");
  }
  ethtool_drvinfo info{};
  info.cmd = ETHTOOL_GDRVINFO;
  ifreq request{};
  std::memcpy(request.ifr_name, name.c_str(), name.size() + 1);
  request.ifr_data = reinterpret_cast<char*>(&info);
  const int result = ioctl(fd, SIOCETHTOOL, &request);
  const auto error = errno;
  close(fd);
  if (result < 0) {
    throw std::system_error(error, std::generic_category(), "query mlx5 driver for " + name);
  }
  if (std::strcmp(reinterpret_cast<const char*>(info.driver), "mlx5_core") != 0) {
    throw std::runtime_error("Device Memory TCP requires a ConnectX netdev using mlx5_core: " +
                             name);
  }
  return ifindex;
}

}  // namespace

std::shared_ptr<Pool> Pool::create(const std::string& netdev, uint16_t queue,
                                   const MemoryRegionConfig& region) {
  auto pool = std::shared_ptr<Pool>(new Pool(netdev));
  pool->initialize(queue, region);
  return pool;
}

std::shared_ptr<Pool> Pool::create_tx(const std::string& netdev, const MemoryRegionConfig& region) {
  auto pool = std::shared_ptr<Pool>(new Pool(netdev));
  pool->initialize(std::nullopt, region);
  return pool;
}

void Pool::initialize(std::optional<uint16_t> rx_queue, const MemoryRegionConfig& region) {
  utsname kernel{};
  unsigned major = 0;
  unsigned minor = 0;
  const unsigned required_minor = rx_queue ? 12 : 16;
  if (uname(&kernel) != 0 || std::sscanf(kernel.release, "%u.%u", &major, &minor) != 2 ||
      major < 6 || (major == 6 && minor < required_minor)) {
    throw std::runtime_error(std::string(rx_queue ? "TCP device RX" : "TCP device TX") +
                             " requires Device Memory TCP on Linux 6." +
                             std::to_string(required_minor) + "+. Kernel: " + kernel.release);
  }
  const auto ifindex = check_netdev(netdev_);
  const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0 || region.buf_size_ == 0 || region.num_bufs_ == 0 ||
      region.num_bufs_ > (std::numeric_limits<size_t>::max() - page_size + 1) / region.buf_size_) {
    throw std::runtime_error("Invalid Device Memory TCP pool size");
  }
  const size_t bytes = region.buf_size_ * region.num_bufs_;
  size_ = (bytes + page_size - 1) / page_size * page_size;

  check_cuda(cuInit(0), "initialize CUDA");
  check_cuda(cuDeviceGet(&device_, region.affinity_), "resolve Device Memory TCP CUDA device");
  int supported = 0;
  check_cuda(cuDeviceGetAttribute(&supported, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED, device_),
             "query CUDA DMA-BUF support");
  if (!supported) {
    throw std::runtime_error("Device Memory TCP requires a CUDA GPU with DMA-BUF export support");
  }
  if (rx_queue) {
    int ordering = CU_GPU_DIRECT_RDMA_WRITES_ORDERING_NONE;
    check_cuda(cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING,
                                    device_),
               "query GPU write ordering");
    needs_flush_ = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
    if (needs_flush_) {
      int options = 0;
      check_cuda(cuDeviceGetAttribute(
                     &options, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS, device_),
                 "query GPU write flush support");
      if (!(options & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST)) {
        throw std::runtime_error("TCP device RX requires GPU owner ordering or host write flush");
      }
    }
  }
  check_cuda(cuDevicePrimaryCtxRetain(&context_, device_), "retain Device Memory TCP CUDA context");
  const CudaContextGuard context(context_);
  if (!context.valid()) {
    throw std::runtime_error("Could not select Device Memory TCP CUDA context");
  }
  check_cuda(cuMemAlloc(&data_, size_), "allocate Device Memory TCP pool");
  if (region.access_ & MEM_INIT_ZERO) {
    check_cuda(cuMemsetD8(data_, 0, size_), "zero Device Memory TCP pool");
  }
  const unsigned int sync = 1;
  check_cuda(cuPointerSetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, data_),
             "enable synchronous GPU memory operations");
  check_cuda(
      cuMemGetHandleForAddressRange(&dma_fd_, data_, size_, CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0),
      "export Device Memory TCP CUDA DMA-BUF");
  if (fcntl(dma_fd_, F_SETFD, FD_CLOEXEC) < 0) {
    throw std::system_error(errno, std::generic_category(), "set TCP DMA-BUF FD_CLOEXEC");
  }
  netlink_fd_ = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
  if (netlink_fd_ < 0) {
    throw_netlink_error("open Device Memory TCP netlink socket");
  }
  try {
    id_ = rx_queue ? bind_rx_queue(netlink_fd_, ifindex, *rx_queue, dma_fd_)
                   : bind_tx_device(netlink_fd_, ifindex, dma_fd_);
  } catch (const std::exception& e) {
    const auto target = rx_queue ? " RX queue " + std::to_string(*rx_queue) : " TX";
    const char* requirements =
        rx_queue ? "CAP_NET_ADMIN, TCP header split and RX queue setup" : "mlx5 netmem TX support";
    throw std::runtime_error("Device Memory TCP bind on " + netdev_ + target +
                             " failed: " + e.what() + ". Check kernel support and " + requirements);
  }
}

Pool::~Pool() {
  if (netlink_fd_ >= 0) {
    close(netlink_fd_);
  }
  if (dma_fd_ >= 0) {
    close(dma_fd_);
  }
  if (preserve_allocation_) {
    // Missing zero-copy completion leaves DMA ownership unconfirmed. Keep the CUDA
    // allocation and its context alive until process exit.
    return;
  }
  if (data_) {
    const CudaContextGuard context(context_);
    if (context.valid()) {
      (void)cuMemFree(data_);
    }
  }
  if (context_) {
    (void)cuDevicePrimaryCtxRelease(device_);
  }
}

void Pool::bind_socket(int fd) const {
  if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, netdev_.c_str(), netdev_.size() + 1) != 0) {
    throw std::system_error(errno, std::generic_category(), "bind TCP socket to " + netdev_);
  }
}

void Pool::copy(void* destination, const void* source, size_t length) const {
  const CudaContextGuard context(context_);
  if (!context.valid()) {
    throw std::runtime_error("Could not select TCP TX CUDA context");
  }
  check_cuda(cuMemcpy(reinterpret_cast<CUdeviceptr>(destination),
                      reinterpret_cast<CUdeviceptr>(source), length),
             "copy TCP TX payload");
}

void Pool::flush_writes() const {
  if (needs_flush_) {
    const CudaContextGuard context(context_);
    if (!context.valid()) {
      throw std::runtime_error("Could not select TCP RX CUDA context for GPU write flush");
    }
    check_cuda(cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
                                          CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER),
               "flush TCP RX GPUDirect writes");
  }
}

}  // namespace daqiri::tcp_devmem
