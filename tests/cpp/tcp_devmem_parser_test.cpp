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

#include "../../src/engines/socket/tcp_devmem_rx.h"

#include <cstdlib>
#include <iostream>

namespace {

using namespace daqiri::tcp_devmem;

void require(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

struct Control {
  static constexpr size_t space = CMSG_SPACE(sizeof(DmabufCmsg));
  alignas(cmsghdr) std::array<uint8_t, 2 * space> storage{};
  msghdr msg{};

  Control() {
    msg.msg_control = storage.data();
    msg.msg_controllen = storage.size();
  }

  void write(size_t index, int type, const DmabufCmsg& fragment) {
    auto* cmsg = reinterpret_cast<cmsghdr*>(storage.data() + index * space);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = type;
    cmsg->cmsg_len = CMSG_LEN(sizeof(fragment));
    std::memcpy(CMSG_DATA(cmsg), &fragment, sizeof(fragment));
  }
};

}  // namespace

int main() {
  Control control;
  control.write(0, kScmDevmemDmabuf, {200, 20, 8, 5, 0});
  control.write(1, kScmDevmemDmabuf, {100, 10, 9, 5, 0});
  const auto valid = parse_batch(control.msg, 30, 5, 256, 350);
  require(!valid.invalid && valid.count == 2 && valid.host_bytes == 0 && valid.device_bytes == 30 &&
              valid.fragments[0].device_offset == 200 && valid.fragments[0].stream_offset == 350 &&
              valid.fragments[1].device_offset == 100 && valid.fragments[1].stream_offset == 370 &&
              valid.tokens[0].start == 8 && valid.tokens[1].start == 9,
          "device descriptors must preserve stream order independently of DMA offsets");
  require(parse_batch(control.msg, 31, 5, 256, 350).invalid, "reject an incomplete byte count");
  require(parse_batch(control.msg, 30, 4, 256, 350).invalid, "reject a different DMA-BUF ID");
  require(parse_batch(control.msg, 30, 5, 215, 350).invalid, "reject a fragment outside the pool");

  control.write(1, kScmDevmemLinear, {0, 10, 0, 0, 0});
  const auto mixed = parse_batch(control.msg, 30, 5, 256, 350);
  require(
      !mixed.invalid && mixed.count == 1 && mixed.host_bytes == 10 && mixed.tokens[0].start == 8,
      "count mixed host bytes and preserve the device token for release");

  control.msg.msg_flags = MSG_CTRUNC;
  const auto truncated = parse_batch(control.msg, 30, 5, 256, 350);
  require(truncated.invalid && truncated.count == 1, "reject truncation and retain known tokens");
  control.msg.msg_flags = 0;
  CMSG_FIRSTHDR(&control.msg)->cmsg_len = 1;
  require(parse_batch(control.msg, 30, 5, 256, 350).invalid, "reject a malformed control header");
  control.msg.msg_controllen = 0;
  const auto host = parse_batch(control.msg, 20, 5, 256, 0);
  require(!host.invalid && host.count == 0 && host.host_bytes == 20,
          "count ordinary TCP data that has no device-memory descriptors");
}
