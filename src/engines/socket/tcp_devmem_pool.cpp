// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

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
    throw std::runtime_error("TCP device RX requires the name of an existing mlx5 netdev: " + name);
  }
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "TCP device RX ethtool socket");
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
    throw std::runtime_error("TCP device RX requires a ConnectX netdev using mlx5_core: " + name);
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

void Pool::initialize(uint16_t queue, const MemoryRegionConfig& region) {
  utsname kernel{};
  unsigned major = 0;
  unsigned minor = 0;
  if (uname(&kernel) != 0 || std::sscanf(kernel.release, "%u.%u", &major, &minor) != 2 ||
      major < 6 || (major == 6 && minor < 12)) {
    throw std::runtime_error(std::string("TCP device RX requires Linux 6.12+ with Device Memory TCP. Kernel: ") +
                             kernel.release);
  }
  const auto ifindex = check_netdev(netdev_);
  const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0 || region.buf_size_ == 0 ||
      region.num_bufs_ > (std::numeric_limits<size_t>::max() - page_size + 1) / region.buf_size_) {
    throw std::runtime_error("Invalid TCP device RX pool size");
  }
  const size_t bytes = region.buf_size_ * region.num_bufs_;
  size_ = (bytes + page_size - 1) / page_size * page_size;

  check_cuda(cuInit(0), "initialize CUDA");
  check_cuda(cuDeviceGet(&device_, region.affinity_), "resolve TCP RX CUDA device");
  int supported = 0;
  check_cuda(cuDeviceGetAttribute(&supported, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED, device_),
             "query CUDA DMA-BUF support");
  if (!supported) {
    throw std::runtime_error("TCP device RX requires a CUDA GPU with DMA-BUF export support");
  }
  int ordering = CU_GPU_DIRECT_RDMA_WRITES_ORDERING_NONE;
  check_cuda(cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING,
                                  device_), "query GPU write ordering");
  needs_flush_ = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
  if (needs_flush_) {
    int options = 0;
    check_cuda(cuDeviceGetAttribute(&options,
                                    CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS,
                                    device_), "query GPU write flush support");
    if (!(options & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST)) {
      throw std::runtime_error("TCP device RX requires GPU owner ordering or host write flush");
    }
  }
  check_cuda(cuDevicePrimaryCtxRetain(&context_, device_), "retain TCP RX CUDA context");
  const CudaContextGuard context(context_);
  if (!context.valid()) {
    throw std::runtime_error("Could not select TCP RX CUDA context");
  }
  check_cuda(cuMemAlloc(&data_, size_), "allocate TCP device RX pool");
  if (region.access_ & MEM_INIT_ZERO) {
    check_cuda(cuMemsetD8(data_, 0, size_), "zero TCP device RX pool");
  }
  const unsigned int sync = 1;
  check_cuda(cuPointerSetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, data_),
             "enable synchronous GPU memory operations");
  check_cuda(cuMemGetHandleForAddressRange(&dma_fd_, data_, size_,
                                            CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0),
             "export TCP RX CUDA DMA-BUF");
  if (fcntl(dma_fd_, F_SETFD, FD_CLOEXEC) < 0) {
    throw std::system_error(errno, std::generic_category(), "set TCP RX DMA-BUF FD_CLOEXEC");
  }
  netlink_fd_ = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
  if (netlink_fd_ < 0) {
    throw_netlink_error("open TCP device RX netlink socket");
  }
  try {
    id_ = bind_rx_queue(netlink_fd_, ifindex, queue, dma_fd_);
  } catch (const std::exception& e) {
    throw std::runtime_error("Device Memory TCP bind on " + netdev_ + " RX queue " +
                             std::to_string(queue) + " failed: " + e.what() +
                             ". Check kernel support, CAP_NET_ADMIN, TCP header split and RX queue setup");
  }
}

Pool::~Pool() {
  if (netlink_fd_ >= 0) {
    close(netlink_fd_);
  }
  if (dma_fd_ >= 0) {
    close(dma_fd_);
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
