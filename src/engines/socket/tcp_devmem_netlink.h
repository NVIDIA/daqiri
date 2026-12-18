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

#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

namespace daqiri::tcp_devmem {

[[noreturn]] inline void throw_netlink_error(const char* operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

// Netdev generic netlink DMA-BUF binding UAPI.
constexpr uint8_t kNetdevBindRx = 13;
constexpr uint8_t kNetdevBindTx = 15;
constexpr uint16_t kDmabufIfindex = 1;
constexpr uint16_t kDmabufQueues = 2;
constexpr uint16_t kDmabufFd = 3;
constexpr uint16_t kDmabufId = 4;
constexpr uint16_t kQueueId = 1;
constexpr uint16_t kQueueType = 3;
constexpr uint32_t kQueueTypeRx = 0;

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

struct TxBindAttributes {
  Attribute<uint32_t> ifindex;
  Attribute<uint32_t> fd;
};

struct RxBindAttributes {
  Attribute<uint32_t> ifindex;
  Attribute<uint32_t> fd;
  Attribute<QueueAttributes> queues;
};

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
    throw_netlink_error(operation);
  }

  pollfd descriptor{fd, POLLIN, 0};
  int ready;
  do {
    ready = poll(&descriptor, 1, 30000);
  } while (ready < 0 && errno == EINTR);
  if (ready < 0) {
    throw_netlink_error(operation);
  }
  if (ready == 0) {
    throw std::runtime_error(std::string(operation) + ": timed out");
  }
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
    throw_netlink_error(operation);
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

inline uint16_t connect_netdev(int netlink_fd) {
  sockaddr_nl kernel{};
  kernel.nl_family = AF_NETLINK;
  if (connect(netlink_fd, reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel)) != 0) {
    throw_netlink_error("connect generic netlink");
  }
  int enable = 1;
  if (setsockopt(netlink_fd, SOL_NETLINK, NETLINK_EXT_ACK, &enable, sizeof(enable)) != 0 ||
      setsockopt(netlink_fd, SOL_NETLINK, NETLINK_CAP_ACK, &enable, sizeof(enable)) != 0) {
    throw_netlink_error("configure generic netlink acknowledgements");
  }
  constexpr std::array<char, 7> netdev_name{'n', 'e', 't', 'd', 'e', 'v', '\0'};
  return netlink_request<uint16_t>(netlink_fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 1, 1,
                                   Attribute(CTRL_ATTR_FAMILY_NAME, netdev_name),
                                   CTRL_ATTR_FAMILY_ID, "resolve netdev family");
}

inline uint32_t bind_rx_queue(int netlink_fd, uint32_t ifindex, uint32_t queue, int dmabuf_fd) {
  const auto family = connect_netdev(netlink_fd);
  const RxBindAttributes attrs{
      {kDmabufIfindex, ifindex},
      {kDmabufFd, static_cast<uint32_t>(dmabuf_fd)},
      {kDmabufQueues | NLA_F_NESTED, {{kQueueId, queue}, {kQueueType, kQueueTypeRx}}}};
  return netlink_request<uint32_t>(netlink_fd, family, kNetdevBindRx, 1, 2, attrs, kDmabufId,
                                   "netdev bind-rx");
}

inline uint32_t bind_tx_device(int netlink_fd, uint32_t ifindex, int dmabuf_fd) {
  const auto family = connect_netdev(netlink_fd);
  const TxBindAttributes attrs{{kDmabufIfindex, ifindex},
                               {kDmabufFd, static_cast<uint32_t>(dmabuf_fd)}};
  return netlink_request<uint32_t>(netlink_fd, family, kNetdevBindTx, 1, 2, attrs, kDmabufId,
                                   "netdev bind-tx");
}

}  // namespace daqiri::tcp_devmem
