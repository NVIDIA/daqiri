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

#include <cuda.h>

#include <memory>
#include <optional>
#include <string>

#include <daqiri/types.h>

namespace daqiri::tcp_devmem {

class Pool {
 public:
  static std::shared_ptr<Pool> create(const std::string& netdev, uint16_t queue,
                                      const MemoryRegionConfig& region);
  static std::shared_ptr<Pool> create_tx(const std::string& netdev,
                                         const MemoryRegionConfig& region);
  ~Pool();
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;

  void bind_socket(int fd) const;
  void flush_writes() const;
  void copy(void* destination, const void* source, size_t length) const;
  void preserve_allocation() {
    preserve_allocation_ = true;
  }

  uint8_t* data() const {
    return reinterpret_cast<uint8_t*>(data_);
  }
  size_t size() const {
    return size_;
  }
  uint32_t id() const {
    return id_;
  }

 private:
  explicit Pool(const std::string& netdev) : netdev_(netdev) {}
  void initialize(std::optional<uint16_t> rx_queue, const MemoryRegionConfig& region);

  std::string netdev_;
  int netlink_fd_ = -1;
  int dma_fd_ = -1;
  CUdevice device_ = 0;
  CUcontext context_ = nullptr;
  CUdeviceptr data_ = 0;
  size_t size_ = 0;
  uint32_t id_ = 0;
  bool needs_flush_ = false;
  bool preserve_allocation_ = false;
};

}  // namespace daqiri::tcp_devmem
