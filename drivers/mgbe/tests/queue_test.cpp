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

#include "mgbe_pmd.hpp"
#include <endian.h>
#include <array>
#include <cassert>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
constexpr uint32_t own = 1U << 31, first_last = (1U << 29) | (1U << 28);
void throws(const std::function<void()>& f) {
  bool caught = false;
  try {
    f();
  } catch (const std::exception&) {
    caught = true;
  }
  assert(caught);
}
struct Fixture {
  std::array<mgbe::Descriptor, 64> rx{}, tx{};
  std::array<uint8_t, 64 * 2048> rx_pool{}, tx_pool{};
  std::array<uint32_t, 1024> regs{};
  mgbe_pmd_status status{MGBE_PMD_RUNNING, 0, 1, 0};
  mgbe_pmd_info info{};
  Fixture() {
    info.abi = MGBE_PMD_ABI;
    info.ring_size = 64;
    info.rx_pool_size = info.tx_pool_size = 64;
    info.mtu = 1500;
    info.slot_size = 2048;
    info.reg_size = 4096;
    info.rx_tail_offset = 0x12c;
    info.tx_tail_offset = 0x124;
    info.rx_completed_offset = 0x17c;
    info.rx_ring_dma = 0x10000;
    info.tx_ring_dma = 0x20000;
    info.rx_pool_dma = 0x30000;
    info.tx_pool_dma = 0x60000;
    for (auto& d : rx) d.word[3] = htole32(own);
  }
  mgbe::Queue::Mapping mapping() {
    return {rx.data(), tx.data(), rx_pool.data(), tx_pool.data(), regs.data(), &status, info};
  }
  void complete_rx(uint32_t slot, uint32_t length = 64, uint32_t flags = first_last) {
    rx[slot].word[3] = htole32(flags | length);
    regs[info.rx_completed_offset / 4] = htole32(slot << 16);
  }
};

struct PoolFixture {
  Fixture f;
  std::vector<uint8_t> rx_pool, tx_pool;
  std::vector<uint64_t> rx_chunks, tx_chunks;
  PoolFixture(uint32_t rx_count, uint32_t tx_count)
      : rx_pool(size_t(rx_count) * 2048), tx_pool(size_t(tx_count) * 2048) {
    f.info.rx_pool_size = rx_count;
    f.info.tx_pool_size = tx_count;
    f.info.rx_pool_dma = 0x100000000ULL;
    f.info.tx_pool_dma = 0x200000000ULL;
    for (size_t i = 0; i * MGBE_PMD_POOL_CHUNK_SIZE < rx_pool.size(); ++i)
      rx_chunks.push_back(f.info.rx_pool_dma + i * 2 * MGBE_PMD_POOL_CHUNK_SIZE);
    for (size_t i = 0; i * MGBE_PMD_POOL_CHUNK_SIZE < tx_pool.size(); ++i)
      tx_chunks.push_back(f.info.tx_pool_dma + i * 2 * MGBE_PMD_POOL_CHUNK_SIZE);
    for (size_t i = 0; i < 64; ++i) {
      const auto addr = dma(true, i);
      f.rx[i].word[0] = htole32(addr);
      f.rx[i].word[1] = htole32(addr >> 32);
    }
  }
  uint64_t dma(bool rx, size_t slot) const {
    return (rx ? rx_chunks : tx_chunks)[slot / 1024] + slot % 1024 * 2048;
  }
  mgbe::Queue::Mapping mapping() {
    auto m = f.mapping();
    m.rx_pool = rx_pool.data();
    m.tx_pool = tx_pool.data();
    m.rx_dma_chunks = rx_chunks;
    m.tx_dma_chunks = tx_chunks;
    return m;
  }
  void receive(uint32_t descriptor, uint8_t pattern, uint32_t flags = first_last) {
    const auto& d = f.rx[descriptor];
    assert(le32toh(d.word[3]) & own);
    const uint64_t addr = le32toh(d.word[0]) | uint64_t(le32toh(d.word[1])) << 32;
    size_t chunk = 0;
    while (chunk < rx_chunks.size() &&
           !(addr >= rx_chunks[chunk] && addr < rx_chunks[chunk] + MGBE_PMD_POOL_CHUNK_SIZE))
      ++chunk;
    assert(chunk < rx_chunks.size());
    const auto offset = chunk * MGBE_PMD_POOL_CHUNK_SIZE + addr - rx_chunks[chunk];
    assert(offset + 60 <= rx_pool.size());
    std::memset(rx_pool.data() + offset, pattern, 60);
    f.complete_rx(descriptor, 60, flags);
  }
};

void detached_rx_pool() {
  constexpr size_t count = 2053;  // Non-power-of-two; crosses two DMA chunk boundaries.
  PoolFixture f(count, 64);
  mgbe::Queue q(f.mapping());
  std::vector<mgbe::Packet> held;
  std::vector<bool> seen(count);
  for (size_t i = 0; i < count; ++i) {
    f.receive(i % 64, uint8_t(i));
    mgbe::Packet p{};
    assert(q.receive(&p, 1) == 1);
    assert(p.slot < count && !seen[p.slot] && p.length == 60);
    assert(p.data == f.rx_pool.data() + p.slot * 2048);
    seen[p.slot] = true;
    held.push_back(p);
  }
  mgbe::Packet empty{};
  assert(q.receive(&empty, 1) == 0);  // All pool buffers are application-owned.
  for (size_t i = 0; i < count; ++i)
    for (size_t byte = 0; byte < 60; ++byte) assert(held[i].data[byte] == uint8_t(i));
  auto stale = held[0];
  // Return out of arrival order. A held first packet must not prevent refill.
  for (size_t i = count; i-- > 1;) q.release(held[i]);
  for (const auto& d : f.f.rx) assert(le32toh(d.word[3]) & own);
  for (size_t i = 0; i < 64 * 40; ++i) {
    f.receive((count + i) % 64, uint8_t(i));
    assert(q.receive(&empty, 1) == 1 && empty.slot != stale.slot);
    assert(empty.data[0] == uint8_t(i) && stale.data[0] == 0);
    q.release(empty);
  }
  q.release(stale);
  throws([&] { q.release(stale); });
  auto invalid = stale;
  invalid.slot = count;
  throws([&] { q.release(invalid); });
  auto m = f.mapping();
  m.rx_dma_chunks.pop_back();
  throws([&] { mgbe::Queue bad(m); });
  m = f.mapping();
  m.info.rx_pool_size = 63;
  throws([&] { mgbe::Queue bad(m); });
  m = f.mapping();
  m.info.tx_pool_size = MGBE_PMD_MAX_POOL + 1;
  throws([&] { mgbe::Queue bad(m); });
}

void detached_tx_pool() {
  constexpr uint32_t count = 2053;
  PoolFixture f(64, count);
  mgbe::Queue q(f.mapping());
  for (uint32_t i = 0; i < count * 2; ++i) {
    const auto slot = i % count;
    assert(q.tx_buffer() == f.tx_pool.data() + slot * 2048);
    assert(q.submit(60));
    const auto& d = f.f.tx[i % 64];
    const uint64_t addr = le32toh(d.word[0]) | uint64_t(le32toh(d.word[1])) << 32;
    assert(addr == f.dma(false, slot));
    f.f.tx[i % 64].word[3] = htole32(first_last | 60);
  }
  q.reclaim();
  assert(q.counters().tx_packets == count * 2);
  throws([&] { q.tx_buffer_at(count); });
  PoolFixture external(64, count);
  mgbe::Queue other(external.mapping());
  assert(other.tx_buffer_at(count - 1) == external.tx_pool.data() + (count - 1) * 2048);
  assert(other.submit_buffer(count - 1, 60));
  assert((le32toh(external.f.tx[0].word[0]) | uint64_t(le32toh(external.f.tx[0].word[1])) << 32) ==
         external.dma(false, count - 1));
  assert(other.reclaim() == 0);  // Hardware still owns the submitted buffer.
  external.f.tx[0].word[3] = 0;
  assert(other.reclaim() == 1);
}

void receive_ownership_and_wrap() {
  Fixture f;
  mgbe::Queue q(f.mapping());
  std::array<mgbe::Packet, 64> p;
  assert(q.receive(p.data(), p.size()) == 0);
  for (uint32_t i = 0; i < 64; ++i) f.complete_rx(i);
  assert(q.receive(p.data(), p.size()) == 64);
  assert(q.receive(p.data(), p.size()) == 0);
  auto stale = p[0];
  for (uint32_t i = 63; i > 0; --i) {
    q.release(p[i]);
    assert(!(le32toh(f.rx[i].word[3]) & own));
  }
  q.release(p[0]);
  for (const auto& d : f.rx) assert(le32toh(d.word[3]) & own);
  assert(le32toh(f.regs[f.info.rx_tail_offset / 4]) == f.info.rx_ring_dma + 64 * 16);
  throws([&] { q.release(p[0]); });
  // More than one hardware ring revolution, repeatedly wrapping both indices.
  for (uint32_t round = 0; round < 2000; ++round) {
    const uint32_t slot = round & 63;
    f.complete_rx(slot);
    assert(q.receive(p.data(), 1) == 1);
    assert(p[0].slot == slot);
    if (slot == 0) throws([&] { q.release(stale); });
    std::memset(p[0].data, round & 255, p[0].length);
    q.release(p[0]);
    assert(le32toh(f.rx[slot].word[0]) == f.info.rx_pool_dma + slot * 2048);
  }
  assert(q.counters().rx_packets == 2064);
}

void malformed_and_partial_frames() {
  Fixture f;
  mgbe::Queue q(f.mapping());
  std::array<mgbe::Packet, 8> p;
  f.complete_rx(0, 64, first_last | (1U << 15));
  f.complete_rx(1, 64, 1U << 29);  // Multi-descriptor packet: no last flag.
  f.complete_rx(2, 0, 1U << 30);   // Timestamp context, not a frame.
  f.complete_rx(3, 1519);
  f.complete_rx(4, 13);
  f.complete_rx(5, 128);
  assert(q.receive(p.data(), p.size()) == 1);
  assert(p[0].slot == 5 && p[0].length == 128);
  assert(q.counters().rx_errors == 5);
  assert(q.counters().rx_bytes == 128);
  q.release(p[0]);
  throws([&] { q.receive(nullptr, 1); });
}

void transmit_exhaustion_and_reuse() {
  Fixture f;
  mgbe::Queue q(f.mapping());
  throws([&] { q.submit(64); });
  for (uint32_t i = 0; i < 63; ++i) {
    auto* p = q.tx_buffer();
    assert(p == f.tx_pool.data() + i * 2048);
    // Reclaim must not overwrite the outstanding reserved slot.
    assert(q.tx_buffer() == p);
    std::memset(p, i, 64);
    q.submit(64);
    assert(le32toh(f.tx[i].word[0]) == f.info.tx_pool_dma + i * 2048);
    assert(le32toh(f.tx[i].word[3]) == (own | first_last | 64));
  }
  assert(q.tx_buffer() == nullptr);
  assert(q.reclaim() == 0);
  f.tx[1].word[3] = 0;  // Out-of-order completion cannot release slot zero.
  assert(q.reclaim() == 0);
  f.tx[0].word[3] = 0;
  assert(q.reclaim() == 2);
  assert(q.tx_buffer() == f.tx_pool.data() + 63 * 2048);
  throws([&] { q.submit(1519); });
  q.cancel_tx();
  throws([&] { q.submit(64); });
  assert(q.tx_buffer());
  q.submit(100);
  for (uint32_t i = 2; i < 64; ++i) f.tx[i].word[3] = 0;
  // Actual MGBE completion retains the frame length, including bits that
  // represent errors only on EQOS. Do not invent MGBE transmission errors.
  f.tx[3].word[3] = htole32(first_last | 1514);
  assert(q.reclaim() == 62);
  assert(q.counters().tx_packets == 64);
  assert(q.counters().tx_errors == 0);
  assert(q.counters().tx_bytes == 63 * 64 + 100);
  assert(q.tx_buffer() == f.tx_pool.data());
  q.cancel_tx();
}

void deferred_tx_reclamation() {
  Fixture f;
  mgbe::Queue q(f.mapping());
  for (uint32_t turn = 0; turn < 64 * 32; ++turn) {
    auto* data = q.tx_buffer();
    assert(data == f.tx_pool.data() + (turn % 64) * 2048);
    std::memset(data, int(turn & 255), 64);
    assert(q.submit(64));
    // Simulate completion, retaining the length bits as real MGBE does.
    f.tx[turn % 64].word[3] = htole32(first_last | 64);
    // Deliberately skip explicit reclaim to exercise pressure fallback and wrap.
  }
  assert(q.counters().tx_packets < 64 * 32);
  q.reclaim();
  assert(q.counters().tx_packets == 64 * 32);
  // A reservation survives explicit completion service.
  auto* reserved = q.tx_buffer();
  q.reclaim();
  assert(q.tx_buffer() == reserved);
  q.cancel_tx();
}
void capabilities_and_faults() {
  Fixture f;
  auto m = f.mapping();
  m.info.ring_size = 65;
  throws([&] { mgbe::Queue q(m); });
  m = f.mapping();
  m.info.rx_tail_offset = 4096;
  throws([&] { mgbe::Queue q(m); });
  m = f.mapping();
  m.info.rx_ring_dma = 0xfffffff0ULL;
  throws([&] { mgbe::Queue q(m); });
  m = f.mapping();
  m.info.abi = 99;
  throws([&] { mgbe::Queue q(m); });
  mgbe::Queue q(f.mapping());
  f.complete_rx(0);
  mgbe::Packet p;
  assert(q.receive(&p, 1) == 1);
  f.status.state = MGBE_PMD_FAULT;
  throws([&] { q.receive(&p, 1); });
  throws([&] { q.release(p); });
  throws([&] { q.tx_buffer(); });
  throws([&] { q.reclaim(); });
  throws([&] { mgbe::Device d("/this/mgbe/device/does/not/exist"); });
}

void independent_tx_slots() {
  Fixture f;
  mgbe::Queue q(f.mapping());
  assert(q.tx_buffer_at(37) == f.tx_pool.data() + 37 * 2048);
  throws([&] { q.tx_buffer_at(64); });
  throws([&] { q.submit_buffer(64, 60); });
  for (uint32_t i = 0; i < 63; ++i) {
    assert(q.submit_buffer((i + 37) % 64, 60, false));
    assert(le32toh(f.tx[i].word[0]) == f.info.tx_pool_dma + ((i + 37) % 64) * 2048);
  }
  assert(f.regs[f.info.tx_tail_offset / 4] == 0);  // No per-packet doorbell.
  q.flush_tx();
  assert(le32toh(f.regs[f.info.tx_tail_offset / 4]) == f.info.tx_ring_dma + 63 * 16);
  assert(!q.submit_buffer(36, 60, false));
  f.tx[0].word[3] = 0;
  assert(q.reclaim() == 1);
  assert(q.submit_buffer(36, 60));
  assert(le32toh(f.tx[63].word[0]) == f.info.tx_pool_dma + 36 * 2048);
}
}  // namespace

int main() {
  static_assert(sizeof(mgbe::Descriptor) == 16);
  static_assert(sizeof(mgbe_pmd_info) == 96);
  static_assert(sizeof(mgbe_pmd_config) == 48);
  static_assert(sizeof(mgbe_pmd_pool_chunk) == 40);
  receive_ownership_and_wrap();
  malformed_and_partial_frames();
  transmit_exhaustion_and_reuse();
  deferred_tx_reclamation();
  capabilities_and_faults();
  independent_tx_slots();
  detached_rx_pool();
  detached_tx_pool();
  std::cout << "MGBE queue ownership, wraparound, exhaustion and fault tests passed\n";
}
