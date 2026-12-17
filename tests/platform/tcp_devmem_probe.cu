// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "tcp_devmem_probe_common.h"
#include "tcp_devmem_rx.h"

#include <cuda.h>
#include <cuda_runtime.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

using namespace daqiri::test::tcp_devmem;

// Netdev generic netlink RX binding UAPI from Linux 6.18.
constexpr uint8_t kNetdevBindRx = 13;
constexpr uint16_t kDmabufIfindex = 1;
constexpr uint16_t kDmabufQueues = 2;
constexpr uint16_t kDmabufFd = 3;
constexpr uint16_t kDmabufId = 4;
constexpr uint16_t kQueueId = 1;
constexpr uint16_t kQueueType = 3;
constexpr uint32_t kQueueTypeRx = 0;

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

template <typename T>
struct alignas(NLA_ALIGNTO) Attribute {
  Attribute(uint16_t type, T value) : header{NLA_HDRLEN + sizeof(T), type}, value(value) {}
  nlattr header;
  T value;
};

struct QueueAttributes {
  Attribute<uint32_t> id;
  Attribute<uint32_t> type;
};

struct BindAttributes {
  Attribute<uint32_t> ifindex;
  Attribute<uint32_t> fd;
  Attribute<QueueAttributes> queues;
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

template <typename T>
T read_attribute(const nlmsghdr& header, size_t offset, uint16_t type) {
  const auto* data = reinterpret_cast<const uint8_t*>(&header);
  while (offset + NLA_HDRLEN <= header.nlmsg_len) {
    nlattr attr{};
    std::memcpy(&attr, data + offset, sizeof(attr));
    if (attr.nla_len < NLA_HDRLEN || attr.nla_len > header.nlmsg_len - offset) {
      break;
    }
    if ((attr.nla_type & NLA_TYPE_MASK) == type && attr.nla_len == NLA_HDRLEN + sizeof(T)) {
      T value{};
      std::memcpy(&value, data + offset + NLA_HDRLEN, sizeof(value));
      return value;
    }
    offset += NLA_ALIGN(attr.nla_len);
  }
  throw std::runtime_error("generic netlink reply is missing the expected attribute");
}

template <typename Reply, typename Request>
Reply netlink_request(int fd, uint16_t family, uint8_t command, uint8_t version, uint32_t sequence,
                      const Request& attributes, uint16_t reply_attribute, const char* operation) {
  struct Message {
    nlmsghdr header;
    genlmsghdr generic;
    Request attributes;
  };
  static_assert(offsetof(Message, attributes) == NLMSG_HDRLEN + GENL_HDRLEN);
  const Message request{
      {sizeof(Message), family, NLM_F_REQUEST, sequence, 0}, {command, version, 0}, attributes};
  if (send(fd, &request, sizeof(request), 0) != sizeof(request)) {
    system_error(operation);
  }

  wait_readable(fd, operation);
  alignas(nlmsghdr) std::array<uint8_t, 8192> response{};
  sockaddr_nl source{};
  iovec iov{response.data(), response.size()};
  msghdr msg{};
  msg.msg_name = &source;
  msg.msg_namelen = sizeof(source);
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  const ssize_t received = recvmsg(fd, &msg, 0);
  if (received < 0) {
    system_error(operation);
  }
  int available = static_cast<int>(received);
  const auto* header = reinterpret_cast<const nlmsghdr*>(response.data());
  if (source.nl_pid != 0 || (msg.msg_flags & MSG_TRUNC) || !NLMSG_OK(header, available) ||
      header->nlmsg_seq != sequence) {
    throw std::runtime_error(std::string(operation) + ": invalid generic netlink reply");
  }
  if (header->nlmsg_type == NLMSG_ERROR && header->nlmsg_len >= NLMSG_LENGTH(sizeof(nlmsgerr))) {
    const auto* error = static_cast<const nlmsgerr*>(NLMSG_DATA(header));
    if (error->error < 0) {
      std::string context = operation;
      if ((header->nlmsg_flags & (NLM_F_CAPPED | NLM_F_ACK_TLVS)) ==
          (NLM_F_CAPPED | NLM_F_ACK_TLVS)) {
        size_t offset = NLMSG_ALIGN(NLMSG_LENGTH(sizeof(nlmsgerr)));
        while (offset + NLA_HDRLEN <= header->nlmsg_len) {
          const auto* attr = reinterpret_cast<const nlattr*>(response.data() + offset);
          if (attr->nla_len < NLA_HDRLEN || attr->nla_len > header->nlmsg_len - offset) {
            break;
          }
          if (attr->nla_type == NLMSGERR_ATTR_MSG) {
            const auto* message = reinterpret_cast<const char*>(attr) + NLA_HDRLEN;
            context += ": " + std::string(message, strnlen(message, attr->nla_len - NLA_HDRLEN));
            break;
          }
          offset += NLA_ALIGN(attr->nla_len);
        }
      }
      throw std::system_error(-error->error, std::generic_category(), context);
    }
  }
  if (header->nlmsg_type != family) {
    throw std::runtime_error(std::string(operation) + ": unexpected generic netlink reply type");
  }
  return read_attribute<Reply>(*header, NLMSG_HDRLEN + GENL_HDRLEN, reply_attribute);
}

uint32_t bind_rx_queue(int netlink_fd, uint32_t ifindex, uint32_t queue, int dmabuf_fd) {
  sockaddr_nl kernel{};
  kernel.nl_family = AF_NETLINK;
  if (connect(netlink_fd, reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel)) != 0) {
    system_error("connect generic netlink");
  }
  int enable = 1;
  if (setsockopt(netlink_fd, SOL_NETLINK, NETLINK_EXT_ACK, &enable, sizeof(enable)) != 0 ||
      setsockopt(netlink_fd, SOL_NETLINK, NETLINK_CAP_ACK, &enable, sizeof(enable)) != 0) {
    system_error("configure generic netlink acknowledgements");
  }
  constexpr std::array<char, 7> netdev_name{'n', 'e', 't', 'd', 'e', 'v', '\0'};
  const uint16_t family = netlink_request<uint16_t>(
      netlink_fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 1, 1,
      Attribute(CTRL_ATTR_FAMILY_NAME, netdev_name), CTRL_ATTR_FAMILY_ID, "resolve netdev family");

  const BindAttributes attrs{
      {kDmabufIfindex, ifindex},
      {kDmabufFd, static_cast<uint32_t>(dmabuf_fd)},
      {kDmabufQueues | NLA_F_NESTED, {{kQueueId, queue}, {kQueueType, kQueueTypeRx}}}};
  return netlink_request<uint32_t>(netlink_fd, family, kNetdevBindRx, 1, 2, attrs, kDmabufId,
                                   "netdev bind-rx");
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
  uint64_t verified = 0;
  uint64_t tokens = 0;
  uint64_t released = 0;

  void print() const {
    std::cout << "received_bytes=" << bytes << " host_linear_bytes=" << host_bytes
              << " verified_dma_bytes=" << verified << " tokens=" << tokens
              << " released_tokens=" << released << std::endl;
  }
};

void receive_stream(int fd, const uint8_t* pool, size_t pool_size, uint32_t dmabuf_id,
                    uint64_t expected_bytes, bool needs_flush, StreamStats& stats) {
  DeviceBuffer<Fragment> fragments(kBatch);
  DeviceBuffer<unsigned long long> mismatch(1);
  check_cuda(cudaMemset(mismatch.get(), 0xff, sizeof(kNoMismatch)), "initialize GPU verifier");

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
      if (stats.bytes != expected_bytes) {
        throw std::runtime_error("peer closed before delivering the configured byte count");
      }
      return;
    }

    const Batch batch = parse_batch(msg, received, dmabuf_id, pool_size, stats.bytes);
    stats.bytes += received;
    stats.host_bytes += batch.host_bytes;
    stats.tokens += batch.count;

    const bool verify = !batch.invalid && batch.host_bytes == 0 && stats.bytes <= expected_bytes;
    unsigned long long first_mismatch = kNoMismatch;
    if (verify) {
      if (needs_flush) {
        check_driver(cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
                                                CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER),
                     "flush GPUDirect writes");
      }
      check_cuda(cudaMemcpy(fragments.get(), batch.fragments.data(), batch.count * sizeof(Fragment),
                            cudaMemcpyHostToDevice),
                 "copy fragment descriptors to GPU");
      verify_fragments<<<batch.count, 256>>>(pool, fragments.get(), mismatch.get());
      check_cuda(cudaGetLastError(), "launch GPU verifier");
      check_cuda(cudaMemcpy(&first_mismatch, mismatch.get(), sizeof(first_mismatch),
                            cudaMemcpyDeviceToHost),
                 "read GPU verification result");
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
    stats.verified += batch.device_bytes;
  }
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
                  size_t pool_size, uint64_t bytes, bool host_pinned) {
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
  constexpr int reuse = 1;
  if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
    system_error("receiver SO_REUSEADDR");
  }
  if (setsockopt(listener.get(), SOL_SOCKET, SO_BINDTODEVICE, netdev, std::strlen(netdev) + 1) !=
      0) {
    system_error("receiver SO_BINDTODEVICE");
  }
  if (bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(listener.get(), 1) != 0) {
    system_error("listen on configured receiver address");
  }
  std::cout << "READY gpu=\"" << properties.name << "\" dmabuf_id=" << dmabuf_id
            << " gpudirect_host_flush=" << needs_flush << std::endl;
  wait_readable(listener.get(), "accept TCP sender");
  const Fd peer(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC), "accept");
  StreamStats stats;
  try {
    receive_stream(peer.get(), static_cast<const uint8_t*>(gpu_view), pool_size, dmabuf_id, bytes,
                   needs_flush, stats);
  } catch (...) {
    stats.print();
    throw;
  }
  stats.print();
}

void usage(const char* name) {
  std::cerr
      << "Usage: " << name
      << " {receive|receive-host-pinned} NETDEV RX_QUEUE LOCAL_IPV4 PORT GPU POOL_MIB BYTES\n";
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool host_pinned = mode == "receive-host-pinned";
    if ((mode == "receive" || host_pinned) && argc == 9) {
      const auto queue = number(argv[3], 0, UINT32_MAX, "RX queue");
      const auto gpu = number(argv[6], 0, std::numeric_limits<int>::max(), "GPU index");
      const auto pool = number(argv[7], 1, SIZE_MAX / kMiB / 4, "pool MiB") * kMiB;
      const auto bytes = number(argv[8], 4 * pool, UINT64_MAX - kReadBytes, "receive byte count");
      run_receiver(argv[2], queue, endpoint(argv[4], argv[5]), gpu, pool, bytes, host_pinned);
      return 0;
    }
    usage(argv[0]);
    return mode == "--help" ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Device Memory TCP probe: " << e.what() << '\n';
    return 1;
  }
}
