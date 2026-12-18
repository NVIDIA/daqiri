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

#include <sys/socket.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

#include "tcp_devmem_pool.h"

namespace daqiri::tcp_devmem {

class TxPool {
 public:
  TxPool(const std::string& netdev, const MemoryRegionConfig& region);

  bool available(size_t count);
  void bind_socket(int fd) const {
    pool_->bind_socket(fd);
  }
  size_t buffer_size() const {
    return buffer_size_;
  }

 private:
  friend class TxBuffers;
  friend class TxConnection;

  void preserve_unconfirmed_buffers();

  const std::shared_ptr<Pool> pool_;
  const size_t buffer_size_;
  std::mutex mutex_;
  std::vector<size_t> free_slots_;
  bool failed_ = false;
};

class TxBuffers {
 public:
  explicit TxBuffers(const std::shared_ptr<TxPool>& pool) : pool_(pool) {}
  ~TxBuffers();
  TxBuffers(const TxBuffers&) = delete;
  TxBuffers& operator=(const TxBuffers&) = delete;

  bool acquire(size_t count);
  void release(size_t first, size_t count);
  size_t count() const {
    return slots_.size();
  }
  size_t buffer_size() const {
    return pool_->buffer_size();
  }
  uint8_t* data(size_t index) const;
  size_t offset(size_t index) const {
    return slots_[index] * buffer_size();
  }
  void copy(size_t index, const void* data, size_t length) const;

 private:
  friend class TxConnection;

  const std::shared_ptr<TxPool> pool_;
  std::vector<size_t> slots_;
};

constexpr uint32_t kDeviceTxBurst = uint32_t{1} << 30;

inline TxBuffers* tx_buffers(const BurstParams* burst) {
  return (burst->hdr.hdr.burst_flags & kDeviceTxBurst)
             ? static_cast<TxBuffers*>(burst->custom_pkt_data.get())
             : nullptr;
}

class TxConnection {
 public:
  TxConnection(int fd, const std::shared_ptr<TxPool>& pool);
  ~TxConnection();

  bool owns(const TxBuffers& buffers) const {
    return buffers.pool_ == pool_;
  }
  void close();

  // Hold mutex through submission and completion of a whole burst. This also
  // serializes the kernel's per-socket zero-copy sequence numbers.
  std::mutex mutex;
  bool valid() const {
    return fd_ >= 0 && !failed_ && pool_->available(0);
  }
  uint32_t next_cookie() const {
    return next_cookie_;
  }
  ssize_t send(msghdr& message);
  bool finish(uint32_t first, bool submitted);

 private:
  bool reap(uint32_t first, uint32_t count, uint32_t& pending, bool& copied,
            std::chrono::milliseconds timeout);

  const std::shared_ptr<TxPool> pool_;
  int fd_ = -1;
  uint32_t next_cookie_ = 0;
  bool failed_ = false;
};

}  // namespace daqiri::tcp_devmem
