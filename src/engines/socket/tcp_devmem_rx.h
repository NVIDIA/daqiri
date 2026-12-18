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

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>

namespace daqiri::tcp_devmem {

// Device Memory TCP UAPI from Linux 6.18. Keep this local so the probe also
// builds against older distribution headers.
constexpr int kMsgSockDevmem = 0x2000000;
constexpr int kScmDevmemLinear = 78;
constexpr int kScmDevmemDmabuf = 79;
constexpr int kSoDevmemDontneed = 80;
constexpr size_t kBatch = 128;

struct DmabufCmsg {
  uint64_t offset;
  uint32_t size;
  uint32_t token;
  uint32_t id;
  uint32_t flags;
};
static_assert(sizeof(DmabufCmsg) == 24);

struct DmabufToken {
  uint32_t start;
  uint32_t count;
};
static_assert(sizeof(DmabufToken) == 8);

struct Fragment {
  uint64_t device_offset;
  uint64_t stream_offset;
  uint32_t size;
};

struct Batch {
  std::array<Fragment, kBatch> fragments{};
  std::array<DmabufToken, kBatch> tokens{};
  size_t count = 0;
  uint64_t device_bytes = 0;
  uint64_t host_bytes = 0;
  bool invalid = false;
};

inline Batch parse_batch(msghdr& msg, uint64_t received, uint32_t dmabuf_id, uint64_t pool_size,
                         uint64_t stream_offset) {
  Batch batch;
  batch.invalid = (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) != 0;
  uint64_t described = 0;
  const auto* control = static_cast<const uint8_t*>(msg.msg_control);
  for (auto* cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    const size_t cmsg_remaining =
        msg.msg_controllen - (reinterpret_cast<const uint8_t*>(cmsg) - control);
    if (cmsg->cmsg_len < CMSG_LEN(0) || cmsg->cmsg_len > cmsg_remaining) {
      batch.invalid = true;
      break;
    }
    if (cmsg->cmsg_level != SOL_SOCKET ||
        (cmsg->cmsg_type != kScmDevmemDmabuf && cmsg->cmsg_type != kScmDevmemLinear)) {
      continue;
    }
    if (cmsg->cmsg_len != CMSG_LEN(sizeof(DmabufCmsg))) {
      batch.invalid = true;
      continue;
    }
    DmabufCmsg frag{};
    std::memcpy(&frag, CMSG_DATA(cmsg), sizeof(frag));
    if (cmsg->cmsg_type == kScmDevmemLinear) {
      batch.host_bytes += frag.size;
    } else if (batch.count < batch.tokens.size()) {
      batch.tokens[batch.count] = {frag.token, 1};
      batch.fragments[batch.count++] = {frag.offset, stream_offset + described, frag.size};
      batch.device_bytes += frag.size;
      if (frag.id != dmabuf_id || frag.offset > pool_size || frag.size > pool_size - frag.offset) {
        batch.invalid = true;
      }
    } else {
      batch.invalid = true;
    }
    if (frag.flags != 0 || frag.size == 0) {
      batch.invalid = true;
    }
    described += frag.size;
  }
  if (described == 0 && !batch.invalid) {
    batch.host_bytes = received;
  } else if (described != received) {
    batch.invalid = true;
  }
  return batch;
}

}  // namespace daqiri::tcp_devmem
