// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cuda.h>

#include <memory>
#include <string>

#include <daqiri/types.h>

namespace daqiri::tcp_devmem {

class Pool {
 public:
  static std::shared_ptr<Pool> create(const std::string& netdev, uint16_t queue,
                                      const MemoryRegionConfig& region);
  ~Pool();
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;

  void bind_socket(int fd) const;
  void flush_writes() const;

  uint8_t* data() const { return reinterpret_cast<uint8_t*>(data_); }
  size_t size() const { return size_; }
  uint32_t id() const { return id_; }

 private:
  explicit Pool(const std::string& netdev) : netdev_(netdev) {}
  void initialize(uint16_t queue, const MemoryRegionConfig& region);

  std::string netdev_;
  int netlink_fd_ = -1;
  int dma_fd_ = -1;
  CUdevice device_ = 0;
  CUcontext context_ = nullptr;
  CUdeviceptr data_ = 0;
  size_t size_ = 0;
  uint32_t id_ = 0;
  bool needs_flush_ = false;
};

}  // namespace daqiri::tcp_devmem
