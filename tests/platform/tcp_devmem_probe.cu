// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "tcp_devmem_probe_common.h"
#include "../../src/engines/socket/tcp_devmem_netlink.h"
#include "../../src/engines/socket/tcp_devmem_rx.h"

#include <cuda.h>
#include <cuda_runtime.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

using namespace daqiri::test::tcp_devmem;
using namespace daqiri::tcp_devmem;

constexpr uint64_t kMiB = 1024 * 1024;
constexpr unsigned long long kNoMismatch = std::numeric_limits<unsigned long long>::max();

void check_cuda(cudaError_t result, const char* operation) {
  if (result != cudaSuccess) {
    throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(result));
  }
}

void check_driver(CUresult result, const char* operation) {
  if (result != CUDA_SUCCESS) {
    const char* description = nullptr;
    cuGetErrorString(result, &description);
    throw std::runtime_error(std::string(operation) + ": " +
                             (description ? description : std::to_string(result)));
  }
}

template <typename T>
class DeviceBuffer {
 public:
  explicit DeviceBuffer(size_t count) {
    check_cuda(cudaMalloc(&data_, count * sizeof(T)), "cudaMalloc");
  }
  ~DeviceBuffer() {
    cudaFree(data_);
  }
  DeviceBuffer(const DeviceBuffer&) = delete;
  DeviceBuffer& operator=(const DeviceBuffer&) = delete;

  T* get() const {
    return data_;
  }

 private:
  T* data_ = nullptr;
};

void wait_readable(int fd, const char* operation) {
  pollfd descriptor{fd, POLLIN, 0};
  int ready;
  do {
    ready = poll(&descriptor, 1, kTimeoutMs);
  } while (ready < 0 && errno == EINTR);
  if (ready < 0) {
    system_error(operation);
  }
  if (ready == 0) {
    throw std::runtime_error(std::string(operation) + ": timed out");
  }
}

__global__ void verify_fragments(const uint8_t* pool, const Fragment* fragments,
                                 unsigned long long* mismatch) {
  const Fragment frag = fragments[blockIdx.x];
  for (uint32_t index = threadIdx.x; index < frag.size; index += blockDim.x) {
    const uint64_t offset = frag.stream_offset + index;
    if (pool[frag.device_offset + index] != stream_byte(offset)) {
      atomicMin(mismatch, static_cast<unsigned long long>(offset));
    }
  }
}

int release_fragments(int fd, const Batch& batch) {
  if (batch.count == 0) {
    return 0;
  }
  const int released = setsockopt(fd, SOL_SOCKET, kSoDevmemDontneed, batch.tokens.data(),
                                  static_cast<socklen_t>(batch.count * sizeof(DmabufToken)));
  if (released < 0) {
    system_error("SO_DEVMEM_DONTNEED");
  }
  return released;
}

struct StreamStats {
  uint64_t bytes = 0;
  uint64_t host_bytes = 0;
  uint64_t device_bytes = 0;
  uint64_t verified = 0;
  uint64_t tokens = 0;
  uint64_t released = 0;

  void print(double seconds) const {
    std::cout << "received_bytes=" << bytes << " host_linear_bytes=" << host_bytes
              << " dma_bytes=" << device_bytes << " verified_dma_bytes=" << verified
              << " tokens=" << tokens << " released_tokens=" << released
              << " seconds=" << seconds << " gbps=" << (seconds > 0 ? bytes * 8e-9 / seconds : 0)
              << std::endl;
  }
};

using Clock = std::chrono::steady_clock;

class GpuVerifier {
 public:
  explicit GpuVerifier(bool needs_flush) : needs_flush_(needs_flush) {
    check_cuda(cudaMemset(mismatch_.get(), 0xff, sizeof(kNoMismatch)), "initialize GPU verifier");
  }

  unsigned long long verify(const uint8_t* pool, const Batch& batch) {
    if (needs_flush_) {
      check_driver(cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
                                            CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER),
                   "flush GPUDirect writes");
    }
    check_cuda(cudaMemcpy(fragments_.get(), batch.fragments.data(), batch.count * sizeof(Fragment),
                          cudaMemcpyHostToDevice),
               "copy fragment descriptors to GPU");
    verify_fragments<<<batch.count, 256>>>(pool, fragments_.get(), mismatch_.get());
    check_cuda(cudaGetLastError(), "launch GPU verifier");
    unsigned long long first_mismatch = kNoMismatch;
    check_cuda(cudaMemcpy(&first_mismatch, mismatch_.get(), sizeof(first_mismatch),
                          cudaMemcpyDeviceToHost),
               "read GPU verification result");
    return first_mismatch;
  }

 private:
  bool needs_flush_;
  DeviceBuffer<Fragment> fragments_{kBatch};
  DeviceBuffer<unsigned long long> mismatch_{1};
};

void check_stream_size(const StreamStats& stats, uint64_t expected_bytes) {
  if (stats.bytes != expected_bytes) {
    throw std::runtime_error("peer closed before delivering the configured byte count");
  }
}

void receive_stream(int fd, const uint8_t* pool, size_t pool_size, uint32_t dmabuf_id,
                    uint64_t expected_bytes, GpuVerifier* verifier, StreamStats& stats) {
  std::array<uint8_t, kReadBytes> scratch;
  alignas(cmsghdr) std::array<uint8_t, kBatch * CMSG_SPACE(sizeof(DmabufCmsg))> control;
  while (true) {
    wait_readable(fd, "TCP receive");
    iovec iov{scratch.data(), scratch.size()};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    const ssize_t received = recvmsg(fd, &msg, kMsgSockDevmem | MSG_DONTWAIT);
    if (received < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      system_error("recvmsg(MSG_SOCK_DEVMEM)");
    }
    if (received == 0) {
      check_stream_size(stats, expected_bytes);
      return;
    }

    const Batch batch = parse_batch(msg, received, dmabuf_id, pool_size, stats.bytes);
    stats.bytes += received;
    stats.host_bytes += batch.host_bytes;
    stats.tokens += batch.count;

    const bool verify = verifier && !batch.invalid && batch.host_bytes == 0 &&
                        stats.bytes <= expected_bytes;
    unsigned long long first_mismatch = kNoMismatch;
    if (verify) {
      first_mismatch = verifier->verify(pool, batch);
    }

    const size_t released = release_fragments(fd, batch);
    stats.released += released;
    if (released != batch.count) {
      throw std::runtime_error("SO_DEVMEM_DONTNEED released fewer tokens than requested");
    }
    if (batch.invalid) {
      throw std::runtime_error("invalid or incomplete device-memory descriptors");
    }
    if (batch.host_bytes != 0) {
      throw std::runtime_error("TCP payload arrived in a kernel host buffer outside the DMA-BUF");
    }
    if (stats.bytes > expected_bytes) {
      throw std::runtime_error("peer sent more than the configured byte count");
    }
    if (first_mismatch != kNoMismatch) {
      throw std::runtime_error("GPU payload mismatch at byte " + std::to_string(first_mismatch));
    }
    stats.device_bytes += batch.device_bytes;
    if (verify) {
      stats.verified += batch.device_bytes;
    }
  }
}

void receive_host_stream(int fd, uint64_t expected_bytes, StreamStats& stats) {
  std::array<uint8_t, kReadBytes> scratch;
  while (true) {
    wait_readable(fd, "TCP receive");
    iovec iov{scratch.data(), scratch.size()};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    const ssize_t received = recvmsg(fd, &msg, MSG_DONTWAIT);
    if (received < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      system_error("recvmsg");
    }
    if (received == 0) {
      check_stream_size(stats, expected_bytes);
      return;
    }
    stats.bytes += received;
    stats.host_bytes += received;
    if (stats.bytes > expected_bytes) {
      throw std::runtime_error("peer sent more than the configured byte count");
    }
  }
}

void listen_on(int fd, const char* netdev, const sockaddr_in& address) {
  constexpr int reuse = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
    system_error("receiver SO_REUSEADDR");
  }
  if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, netdev, std::strlen(netdev) + 1) != 0) {
    system_error("receiver SO_BINDTODEVICE");
  }
  if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(fd, 1) != 0) {
    system_error("listen on configured receiver address");
  }
}

template <typename Receive>
void measure_receive(int listener, Receive receive) {
  wait_readable(listener, "accept TCP sender");
  const Fd peer(accept4(listener, nullptr, nullptr, SOCK_CLOEXEC), "accept");
  StreamStats stats;
  const auto start = Clock::now();
  try {
    receive(peer.get(), stats);
  } catch (...) {
    stats.print(std::chrono::duration<double>(Clock::now() - start).count());
    throw;
  }
  stats.print(std::chrono::duration<double>(Clock::now() - start).count());
}

bool device_memory_needs_flush(int gpu) {
  CUdevice device{};
  check_driver(cuDeviceGet(&device, gpu), "resolve CUDA device");
  int dma_buf_supported = 0;
  check_driver(
      cuDeviceGetAttribute(&dma_buf_supported, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED, device),
      "query CUDA DMA-BUF support");
  if (!dma_buf_supported) {
    throw std::runtime_error("the CUDA device lacks DMA-BUF export");
  }
  int ordering = CU_GPU_DIRECT_RDMA_WRITES_ORDERING_NONE;
  check_driver(
      cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING, device),
      "query GPUDirect write ordering");
  const bool needs_flush = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
  if (needs_flush) {
    int flush_options = 0;
    check_driver(
        cuDeviceGetAttribute(&flush_options,
                             CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS, device),
        "query GPUDirect write flush support");
    if ((flush_options & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST) == 0) {
      throw std::runtime_error("the GPU lacks native owner ordering and host GPUDirect flush");
    }
  }
  return needs_flush;
}

void run_receiver(const char* netdev, uint32_t queue, const sockaddr_in& address, int gpu,
                  size_t pool_size, uint64_t bytes, bool host_pinned, bool bandwidth) {
  const unsigned int ifindex = if_nametoindex(netdev);
  if (ifindex == 0) {
    system_error("resolve receiver network interface");
  }
  char local_ip[INET_ADDRSTRLEN];
  if (!inet_ntop(AF_INET, &address.sin_addr, local_ip, sizeof(local_ip))) {
    system_error("format receiver IPv4 address");
  }
  utsname host{};
  if (uname(&host) != 0) {
    system_error("uname");
  }
  std::cout << "kernel=" << host.release << " netdev=" << netdev << " ifindex=" << ifindex
            << " queue=" << queue << " local_ipv4=" << local_ip
            << " port=" << ntohs(address.sin_port) << " gpu_index=" << gpu
            << " memory=" << (host_pinned ? "host_pinned" : "device") << " pool_bytes=" << pool_size
            << " expected_bytes=" << bytes << std::endl;

  check_driver(cuInit(0), "cuInit");
  check_cuda(cudaSetDevice(gpu), "select GPU");
  cudaDeviceProp properties{};
  check_cuda(cudaGetDeviceProperties(&properties, gpu), "query GPU properties");
  if (!host_pinned && properties.integrated) {
    throw std::runtime_error("the GPU device-memory placement proof requires a discrete GPU");
  }
  const bool needs_flush = !host_pinned && device_memory_needs_flush(gpu);

  void* base = nullptr;
  if (host_pinned) {
    check_cuda(cudaHostAlloc(&base, pool_size, cudaHostAllocMapped), "allocate pinned host memory");
  } else {
    check_cuda(cudaMalloc(&base, pool_size), "allocate device memory");
  }
  const std::unique_ptr<void, decltype(&cudaFree)> pool(base,
                                                        host_pinned ? cudaFreeHost : cudaFree);
  void* gpu_view = base;
  if (host_pinned) {
    check_cuda(cudaHostGetDevicePointer(&gpu_view, base, 0), "map pinned host memory into CUDA");
  }
  const auto export_ptr = reinterpret_cast<CUdeviceptr>(base);
  const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0 || export_ptr % page_size != 0 || pool_size % page_size != 0) {
    throw std::runtime_error("the CUDA DMA-BUF address and size must be host-page aligned");
  }
  if (!host_pinned) {
    unsigned int sync_memops = 1;
    check_driver(cuPointerSetAttribute(&sync_memops, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, export_ptr),
                 "enable CUDA SYNC_MEMOPS");
  }
  int exported_fd = -1;
  check_driver(cuMemGetHandleForAddressRange(&exported_fd, export_ptr, pool_size,
                                             CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0),
               host_pinned ? "export CUDA pinned host DMA-BUF" : "export CUDA device DMA-BUF");
  const Fd dmabuf(exported_fd, "CUDA DMA-BUF fd");
  if (fcntl(dmabuf.get(), F_SETFD, FD_CLOEXEC) == -1) {
    system_error("set DMA-BUF FD_CLOEXEC");
  }

  const Fd netlink(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC),
                   "generic netlink socket");
  const auto dmabuf_id = bind_rx_queue(netlink.get(), ifindex, queue, dmabuf.get());

  const Fd listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "listener socket");
  listen_on(listener.get(), netdev, address);
  std::optional<GpuVerifier> verifier;
  if (!bandwidth) {
    verifier.emplace(needs_flush);
  }
  std::cout << "READY gpu=\"" << properties.name << "\" dmabuf_id=" << dmabuf_id
            << " gpudirect_host_flush=" << needs_flush << " verify_payload=" << !bandwidth
            << std::endl;
  measure_receive(listener.get(), [&](int fd, StreamStats& stats) {
    receive_stream(fd, static_cast<const uint8_t*>(gpu_view), pool_size, dmabuf_id, bytes,
                   verifier ? &*verifier : nullptr, stats);
  });
}

void usage(const char* name) {
  std::cerr << "Usage: " << name
            << " {receive|receive-host-pinned|receive-bandwidth} NETDEV RX_QUEUE LOCAL_IPV4 PORT"
               " GPU POOL_MIB BYTES\n"
            << "       " << name << " receive-socket NETDEV LOCAL_IPV4 PORT BYTES\n";
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool host_pinned = mode == "receive-host-pinned";
    const bool bandwidth = mode == "receive-bandwidth";
    if (mode == "receive-socket" && argc == 6) {
      const auto bytes = number(argv[5], 1, UINT64_MAX - kReadBytes, "receive byte count");
      const Fd listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "listener socket");
      listen_on(listener.get(), argv[2], endpoint(argv[3], argv[4]));
      std::cout << "READY memory=host_socket expected_bytes=" << bytes << std::endl;
      measure_receive(listener.get(),
                      [&](int fd, StreamStats& stats) { receive_host_stream(fd, bytes, stats); });
      return 0;
    }
    if ((mode == "receive" || host_pinned || bandwidth) && argc == 9) {
      const auto queue = number(argv[3], 0, UINT32_MAX, "RX queue");
      const auto gpu = number(argv[6], 0, std::numeric_limits<int>::max(), "GPU index");
      const auto pool = number(argv[7], 1, SIZE_MAX / kMiB / 4, "pool MiB") * kMiB;
      const auto bytes = number(argv[8], 4 * pool, UINT64_MAX - kReadBytes, "receive byte count");
      run_receiver(argv[2], queue, endpoint(argv[4], argv[5]), gpu, pool, bytes, host_pinned,
                   bandwidth);
      return 0;
    }
    usage(argv[0]);
    return mode == "--help" ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Device Memory TCP probe: " << e.what() << '\n';
    return 1;
  }
}
