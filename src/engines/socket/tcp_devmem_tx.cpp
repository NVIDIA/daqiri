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

#include "tcp_devmem_tx.h"

#include <fcntl.h>
#include <linux/errqueue.h>
#include <netinet/in.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <limits>
#include <numeric>
#include <system_error>
#include <thread>

#include <daqiri/logging.hpp>

#include "tcp_devmem_rx.h"

namespace daqiri::tcp_devmem {
namespace {

constexpr auto kFreeSlot = std::numeric_limits<size_t>::max();
constexpr auto kCompletionTimeout = std::chrono::seconds(30);
constexpr auto kAbortTimeout = std::chrono::seconds(5);

}  // namespace

TxPool::TxPool(const std::string& netdev, const MemoryRegionConfig& region)
    : pool_(Pool::create_tx(netdev, region)),
      buffer_size_(region.buf_size_),
      free_slots_(region.num_bufs_) {
  std::iota(free_slots_.rbegin(), free_slots_.rend(), size_t{0});
}

bool TxPool::available(size_t count) {
  const std::lock_guard lock(mutex_);
  return !failed_ && free_slots_.size() >= count;
}

void TxPool::preserve_unconfirmed_buffers() {
  const std::lock_guard lock(mutex_);
  failed_ = true;
  pool_->preserve_allocation();
}

TxBuffers::~TxBuffers() {
  release(0, slots_.size());
}

bool TxBuffers::acquire(size_t count) {
  const std::lock_guard lock(pool_->mutex_);
  if (pool_->failed_ || pool_->free_slots_.size() < count) {
    return false;
  }
  slots_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    slots_.push_back(pool_->free_slots_.back());
    pool_->free_slots_.pop_back();
  }
  return true;
}

void TxBuffers::release(size_t first, size_t count) {
  const std::lock_guard lock(pool_->mutex_);
  for (size_t i = first; i < first + count; ++i) {
    if (slots_[i] != kFreeSlot) {
      pool_->free_slots_.push_back(slots_[i]);
      slots_[i] = kFreeSlot;
    }
  }
}

uint8_t* TxBuffers::data(size_t index) const {
  return slots_[index] == kFreeSlot ? nullptr : pool_->pool_->data() + offset(index);
}

void TxBuffers::copy(size_t index, const void* source, size_t length) const {
  pool_->pool_->copy(data(index), source, length);
}

TxConnection::TxConnection(int fd, const std::shared_ptr<TxPool>& pool) : pool_(pool) {
  const int enable = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &enable, sizeof(enable)) != 0) {
    throw std::system_error(errno, std::generic_category(), "enable TCP SO_ZEROCOPY");
  }
  fd_ = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (fd_ < 0) {
    throw std::system_error(errno, std::generic_category(), "retain TCP device TX socket");
  }
}

TxConnection::~TxConnection() {
  close();
}

void TxConnection::close() {
  const std::lock_guard lock(mutex);
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

ssize_t TxConnection::send(msghdr& message) {
  alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(sizeof(uint32_t))> control{};
  message.msg_control = control.data();
  message.msg_controllen = control.size();
  auto* cmsg = CMSG_FIRSTHDR(&message);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = kScmDevmemDmabuf;
  cmsg->cmsg_len = CMSG_LEN(sizeof(uint32_t));
  const auto id = pool_->pool_->id();
  std::memcpy(CMSG_DATA(cmsg), &id, sizeof(id));
  const auto sent = ::sendmsg(fd_, &message, MSG_NOSIGNAL | MSG_ZEROCOPY);
  if (sent > 0) {
    ++next_cookie_;
  }
  return sent;
}

bool TxConnection::reap(uint32_t first, uint32_t count, uint32_t& pending, bool& copied,
                        std::chrono::milliseconds timeout) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + timeout;
  while (pending > 0 && Clock::now() < deadline) {
    alignas(cmsghdr) std::array<uint8_t, 256> control{};
    msghdr message{};
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    const auto result = recvmsg(fd_, &message, MSG_ERRQUEUE | MSG_DONTWAIT);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        DAQIRI_LOG_ERROR("TCP device TX completion: {}", strerror(errno));
        return false;
      }
      pollfd descriptor{fd_, 0, 0};
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
      if (remaining.count() <= 0) {
        return false;
      }
      const int ready = poll(&descriptor, 1, static_cast<int>(remaining.count()));
      if (ready < 0 && errno != EINTR) {
        DAQIRI_LOG_ERROR("TCP device TX completion poll: {}", strerror(errno));
        return false;
      }
      if (descriptor.revents & POLLHUP) {
        // Shutdown can report HUP while a driver still owns an skb.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      continue;
    }

    for (auto* cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
      if (cmsg->cmsg_level != SOL_IP || cmsg->cmsg_type != IP_RECVERR ||
          cmsg->cmsg_len < CMSG_LEN(sizeof(sock_extended_err))) {
        continue;
      }
      sock_extended_err error{};
      std::memcpy(&error, CMSG_DATA(cmsg), sizeof(error));
      if (error.ee_origin != SO_EE_ORIGIN_ZEROCOPY || error.ee_errno != 0) {
        continue;
      }
      const uint32_t start = error.ee_info - first;
      const uint32_t end = error.ee_data - first;
      if ((message.msg_flags & MSG_CTRUNC) || start > end || end >= count ||
          end - start >= pending) {
        DAQIRI_LOG_ERROR("Invalid TCP device TX completion range [{}, {}]", error.ee_info,
                         error.ee_data);
        return false;
      }
      pending -= end - start + 1;
      copied |= (error.ee_code & SO_EE_CODE_ZEROCOPY_COPIED) != 0;
    }
  }
  return pending == 0;
}

bool TxConnection::finish(uint32_t first, bool submitted) {
  const uint32_t count = next_cookie_ - first;
  uint32_t pending = count;
  bool copied = false;
  const bool completed = reap(first, count, pending, copied, kCompletionTimeout);
  if (!completed) {
    // Disconnect purges TCP's transmit queue while the duplicate descriptor
    // keeps zero-copy completion delivery alive.
    sockaddr disconnect{};
    disconnect.sa_family = AF_UNSPEC;
    if (::connect(fd_, &disconnect, sizeof(disconnect)) != 0) {
      ::shutdown(fd_, SHUT_RDWR);
    }
    DAQIRI_LOG_ERROR("TCP device TX did not complete {} zero-copy sends in time", pending);
    if (!reap(first, count, pending, copied, kAbortTimeout)) {
      pool_->preserve_unconfirmed_buffers();
      DAQIRI_LOG_ERROR("TCP device TX pool disabled after missing zero-copy completions");
    }
  }
  if (copied) {
    DAQIRI_LOG_ERROR("TCP device TX reported a non-zero-copy completion");
  }
  failed_ = !submitted || !completed || copied;
  return !failed_;
}

}  // namespace daqiri::tcp_devmem
