// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cerrno>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include "src/engines/ibverbs/daqiri_ibverbs_engine.h"
#include "src/engines/ibverbs/mlx5_prm_min.h"
#include "src/rdma/raw_api.h"

namespace daqiri {
namespace {
void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
}  // namespace

class IbverbsEngineRxTestPeer {
 public:
  static void pause_lifecycle() {
    IbverbsEngine engine;
    require(engine.pause_rx() == Status::NOT_READY && engine.resume_rx() == Status::NOT_READY,
            "uninitialized engine accepted RX lifecycle calls");
    engine.initialized_ = true;
    engine.cfg_.ifs_.resize(1);
    auto& rx = engine.cfg_.ifs_[0].rx_;
    rx.flow_isolation_ = false;
    rx.queues_.emplace_back();
    engine.static_flow_ids_.insert(1);
    engine.port_steering_[0].rule_specs.push_back({});
    engine.dynamic_flows_.emplace(2, IbverbsEngine::DynamicFlowEntry{});
    for (int i = 0; i < 32; ++i) {
      require(engine.pause_rx() == Status::SUCCESS && engine.pause_rx() == Status::SUCCESS &&
                  engine.rx_paused_.load(),
              "pause with installed flows is not idempotent");
      require(engine.resume_rx() == Status::SUCCESS && engine.resume_rx() == Status::SUCCESS &&
                  !engine.rx_paused_.load(),
              "resume is not idempotent");
    }
    require(engine.dynamic_flows_.count(2) == 1 && engine.static_flow_ids_.count(1) == 1 &&
                engine.port_steering_.at(0).rule_specs.size() == 1 &&
                !engine.port_steering_.at(0).dropped,
            "pause/resume modified installed steering");
    engine.dynamic_flows_.clear();
    engine.port_steering_.clear();

    std::promise<bool> controls;
    auto completed = controls.get_future();
    std::thread caller;
    std::future_status wait_status;
    {
      std::lock_guard<std::mutex> flow_guard(engine.flow_lock_);
      std::lock_guard<std::recursive_mutex> resource_guard(engine.resource_lock_);
      caller = std::thread([&] {
        controls.set_value(engine.pause_rx() == Status::SUCCESS &&
                           engine.resume_rx() == Status::SUCCESS);
      });
      wait_status = completed.wait_for(std::chrono::seconds(2));
    }
    caller.join();
    require(wait_status == std::future_status::ready && completed.get(),
            "pause/resume depended on steering or resource locks");

    // Queue changes stop and restart workers without clearing the paused state.
    // Start paused so this regression requires no NIC or simulated CQ.
    for (int i = 0; i < 4; ++i) {
      require(engine.pause_rx() == Status::SUCCESS, "pause before restart failed");
      auto queue = std::make_unique<IbvRxQueue>();
      queue->running = true;
      auto* q = queue.get();
      engine.rx_queues_.push_back(std::move(queue));
      q->worker = std::thread([&engine, q] { engine.rx_worker({q}); });
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      engine.stop_workers();
      require(engine.rx_paused_.load(), "worker restart cleared pause state");
    }
    engine.shutdown();
    require(!engine.rx_paused_.load(), "shutdown retained paused state");
  }

  static void transform_rule_levels() {
    static int root_rules;
    static int child_rules;
    static int child_error;
    root_rules = child_rules = 0;
    child_error = EOPNOTSUPP;
    auto* root = reinterpret_cast<mlx5dv_dr_table*>(1);
    auto* tir = reinterpret_cast<mlx5dv_dr_action*>(1);
    detail::RawVerbsApi verbs{};
    verbs.dv_dr_table_create = [](mlx5dv_dr_domain*, uint32_t level) {
      require(level == 1, "VLAN child table must be non-root");
      if (child_error != 0) {
        errno = child_error;
        return static_cast<mlx5dv_dr_table*>(nullptr);
      }
      return reinterpret_cast<mlx5dv_dr_table*>(2);
    };
    verbs.dv_dr_matcher_create = [](mlx5dv_dr_table* table, uint16_t priority, uint8_t criteria,
                                    mlx5dv_flow_match_parameters* mask) {
      const bool child = table == reinterpret_cast<mlx5dv_dr_table*>(2);
      require(child ? priority == 0 && criteria == 0 && mask->match_sz == 0
                    : priority == 3 && criteria == 1,
              "VLAN setup changed the root match or child catch-all");
      return reinterpret_cast<mlx5dv_dr_matcher*>(table);
    };
    verbs.dv_dr_action_create_pop_vlan = [] {
      require(child_error == 0, "VLAN actions must wait for a non-root table");
      return reinterpret_cast<mlx5dv_dr_action*>(2);
    };
    verbs.dv_dr_action_create_tag = [](uint32_t id) {
      require(id == 101, "VLAN setup changed the flow tag");
      return reinterpret_cast<mlx5dv_dr_action*>(3);
    };
    verbs.dv_dr_action_create_dest_table = [](mlx5dv_dr_table* table) {
      require(table == reinterpret_cast<mlx5dv_dr_table*>(2), "VLAN jump must target the child");
      return reinterpret_cast<mlx5dv_dr_action*>(4);
    };
    verbs.dv_dr_action_create_packet_reformat = [](mlx5dv_dr_domain*, uint32_t flags,
                                                   mlx5dv_flow_action_packet_reformat_type type,
                                                   size_t size, void* data) {
      require(flags == MLX5DV_DR_ACTION_FLAGS_ROOT_LEVEL &&
                  type == MLX5DV_FLOW_ACTION_PACKET_REFORMAT_TYPE_L2_TUNNEL_TO_L2 && size == 0 &&
                  data == nullptr,
              "tunnel decap requires a root reformat action with no header bytes");
      return reinterpret_cast<mlx5dv_dr_action*>(5);
    };
    verbs.dv_dr_rule_create = [](mlx5dv_dr_matcher* matcher, mlx5dv_flow_match_parameters* value,
                                 size_t count, mlx5dv_dr_action** actions) {
      if (matcher == reinterpret_cast<mlx5dv_dr_matcher*>(2)) {
        require(value->match_sz == 0 && count == 3 &&
                    actions[0] == reinterpret_cast<mlx5dv_dr_action*>(2) &&
                    actions[1] == reinterpret_cast<mlx5dv_dr_action*>(3) &&
                    actions[2] == reinterpret_cast<mlx5dv_dr_action*>(1),
                "VLAN pop must preserve the tag and TIR in the child rule");
        ++child_rules;
      } else {
        require((count == 1 && actions[0] == reinterpret_cast<mlx5dv_dr_action*>(4)) ||
                    (count == 2 && actions[0] == reinterpret_cast<mlx5dv_dr_action*>(5) &&
                     actions[1] == reinterpret_cast<mlx5dv_dr_action*>(1)),
                "root rule must jump to the VLAN child or use root tunnel decap");
        ++root_rules;
      }
      return reinterpret_cast<mlx5dv_dr_rule*>(matcher);
    };
    verbs.dv_dr_domain_sync = [](mlx5dv_dr_domain*, uint32_t) { return 0; };
    verbs.dv_dr_rule_destroy = [](mlx5dv_dr_rule*) { return 0; };
    verbs.dv_dr_action_destroy = [](mlx5dv_dr_action*) { return 0; };
    verbs.dv_dr_matcher_destroy = [](mlx5dv_dr_matcher*) { return 0; };
    verbs.dv_dr_table_destroy = [](mlx5dv_dr_table*) { return 0; };

    IbverbsEngine engine;
    engine.verbs_ = &verbs;
    auto& steering = engine.port_steering_[0];
    steering.table = root;
    mlx5dv_flow_match_parameters empty{};
    FlowAction pop{};
    pop.type_ = FlowType::VLAN_POP;
    require(engine.create_dr_rule_locked(0, steering, 1, &empty, &empty, tir, 0, {}, 3, 101, "pop",
                                         nullptr, {pop}) == Status::NOT_SUPPORTED &&
                root_rules == 0,
            "unsupported VLAN steering must fail before publishing a root rule");
    child_error = EPERM;
    require(engine.create_dr_rule_locked(0, steering, 1, &empty, &empty, tir, 0, {}, 3, 101, "pop",
                                         nullptr, {pop}) == Status::GENERIC_FAILURE,
            "permission errors must retain their existing failure status");
    child_error = 0;
    require(engine.create_dr_rule_locked(0, steering, 1, &empty, &empty, tir, 0, {}, 3, 101, "pop",
                                         nullptr, {pop}) == Status::SUCCESS,
            "matched VLAN-pop rule failed");
    require(engine.drop_all_traffic(0) == Status::SUCCESS &&
                engine.allow_all_traffic(0) == Status::SUCCESS && child_rules == 1 &&
                root_rules == 2,
            "restoring the VLAN flow should recreate only its root rule");

    FlowAction decap{};
    decap.type_ = FlowType::TUNNEL_DECAP;
    decap.tunnel_.type_ = TunnelType::VXLAN;
    require(engine.create_dr_rule_locked(0, steering, 1, &empty, &empty, tir, 0, {}, 3, 0, "decap",
                                         nullptr, {decap}) == Status::SUCCESS &&
                root_rules == 3,
            "tunnel decap rule failed");

    child_error = EOPNOTSUPP;
    require(engine.create_dr_rule_locked(0, steering, 1, &empty, &empty, tir, 0, {}, 3, 101,
                                         "mixed VXLAN decap and VLAN pop", nullptr,
                                         {decap, pop}) == Status::NOT_SUPPORTED &&
                root_rules == 3 && child_rules == 1,
            "mixed VXLAN and VLAN rules must report an unsupported child table before creating "
            "actions");

    // EtherType-only eCPRI matches need no parser object. An unsupported child
    // table must reject both installers before either can publish a root rule.
    auto& intf = engine.cfg_.ifs_.emplace_back();
    intf.port_id_ = 0;
    intf.rx_.queues_.emplace_back().common_.id_ = 0;
    auto& queue = engine.rx_queues_.emplace_back(std::make_unique<IbvRxQueue>());
    ibv_context context{};
    queue->ctx = &context;
    queue->port_id = 0;
    queue->queue_id = 0;
    queue->state.store(ResourceState::ACTIVE);
    queue->dr_action = tir;
    auto& static_flow = intf.rx_.flows_.emplace_back();
    static_flow.name_ = "static eCPRI pop";
    static_flow.id_ = 101;
    static_flow.match_.type_ = FlowMatchType::ECPRI;
    static_flow.actions_ = {pop, FlowAction{}};
    require(engine.install_port_flows() == Status::NOT_SUPPORTED && root_rules == 3,
            "static eCPRI VLAN pop bypassed the child table");
    FlowRuleConfig dynamic_flow{};
    dynamic_flow.name_ = "dynamic eCPRI pop";
    dynamic_flow.match_ = static_flow.match_;
    dynamic_flow.actions_ = static_flow.actions_;
    engine.initialized_ = true;
    FlowOpId op_id = 0;
    FlowOpResult result;
    require(engine.add_rx_flow_async(0, dynamic_flow, &op_id) == Status::SUCCESS && op_id != 0,
            "dynamic eCPRI VLAN pop must reach asynchronous completion");
    require(engine.poll_flow_op(&result) == Status::SUCCESS && result.op_id_ == op_id &&
                result.status_ == Status::NOT_SUPPORTED && result.flow_id_ == 0 && root_rules == 3,
            "dynamic eCPRI VLAN pop must report unsupported steering without a flow ID");
  }

  static void flex_drop_rules() {
    static int rules_created;
    static int rules_destroyed;
    static int actions_destroyed;
    rules_created = rules_destroyed = actions_destroyed = 0;
    detail::RawVerbsApi verbs{};
    verbs.dv_dr_action_create_drop = [] { return reinterpret_cast<mlx5dv_dr_action*>(1); };
    verbs.dv_dr_matcher_create = [](mlx5dv_dr_table*, uint16_t, uint8_t criteria,
                                    mlx5dv_flow_match_parameters* mask) {
      const auto* misc = DEVX_ADDR_OF(fte_match_param, mask->match_buf, misc_parameters_4);
      require(criteria == (MLX5_DR_MATCH_CRITERIA_OUTER | MLX5_DR_MATCH_CRITERIA_MISC4) &&
                  DEVX_GET(fte_match_set_lyr_2_4, mask->match_buf, udp_dport) == 0xffff &&
                  DEVX_GET(fte_match_set_misc4, misc, prog_sample_field_value_0) == 0xff,
              "drop matcher must retain the flex and UDP port masks");
      return reinterpret_cast<mlx5dv_dr_matcher*>(1);
    };
    verbs.dv_dr_rule_create = [](mlx5dv_dr_matcher*, mlx5dv_flow_match_parameters* value,
                                 size_t count, mlx5dv_dr_action** actions) {
      const auto* misc = DEVX_ADDR_OF(fte_match_param, value->match_buf, misc_parameters_4);
      require(count == 1 && actions[0] == reinterpret_cast<mlx5dv_dr_action*>(1) &&
                  DEVX_GET(fte_match_set_lyr_2_4, value->match_buf, udp_dport) == 4096 &&
                  DEVX_GET(fte_match_set_misc4, misc, prog_sample_field_id_0) == 7 &&
                  DEVX_GET(fte_match_set_misc4, misc, prog_sample_field_value_0) == 42,
              "flex match must apply only the drop action to the selected packets");
      ++rules_created;
      return reinterpret_cast<mlx5dv_dr_rule*>(1);
    };
    verbs.dv_dr_rule_destroy = [](mlx5dv_dr_rule*) {
      ++rules_destroyed;
      return 0;
    };
    verbs.dv_dr_action_destroy = [](mlx5dv_dr_action* action) {
      if (action == reinterpret_cast<mlx5dv_dr_action*>(1)) {
        ++actions_destroyed;
      }
      return 0;
    };
    verbs.dv_dr_matcher_destroy = [](mlx5dv_dr_matcher*) { return 0; };
    verbs.dv_dr_table_destroy = [](mlx5dv_dr_table*) { return 0; };

    ibv_context context{};
    IbverbsEngine engine;
    engine.verbs_ = &verbs;
    auto& intf = engine.cfg_.ifs_.emplace_back();
    intf.port_id_ = 0;
    intf.rx_.flow_isolation_ = true;
    intf.rx_.queues_.emplace_back().common_.id_ = 0;
    auto& queue = engine.rx_queues_.emplace_back(std::make_unique<IbvRxQueue>());
    queue->ctx = &context;
    queue->port_id = 0;
    queue->queue_id = 0;
    queue->state.store(ResourceState::ACTIVE);
    auto& steering = engine.port_steering_[0];
    steering.table = reinterpret_cast<mlx5dv_dr_table*>(1);
    steering.flex_nodes[2].sample_field_id = 7;
    intf.rx_.flex_items_.push_back({"sample", 2, 4096, 0});

    auto& flow = intf.rx_.flows_.emplace_back();
    flow.name_ = "static flex drop";
    flow.id_ = 101;
    flow.action_.type_ = FlowType::DROP;
    flow.match_.type_ = FlowMatchType::FLEX_ITEM;
    flow.match_.flex_item_match_ = {2, 0x12a, 0xff};
    require(engine.install_port_flows() == Status::SUCCESS && rules_created == 1,
            "static flex drop was not installed");
    require(engine.drop_all_traffic(0) == Status::SUCCESS &&
                engine.allow_all_traffic(0) == Status::SUCCESS && rules_created == 2,
            "restoring static flows must reinstall the flex drop");

    engine.initialized_ = true;
    FlowRuleConfig dynamic_flow{};
    dynamic_flow.name_ = "dynamic flex drop";
    dynamic_flow.actions_ = {flow.action_};
    dynamic_flow.match_ = flow.match_;
    FlowOpId op_id = 0;
    FlowOpResult result;
    require(engine.add_rx_flow_async(0, dynamic_flow, &op_id) == Status::SUCCESS &&
                engine.poll_flow_op(&result) == Status::SUCCESS && result.op_id_ == op_id &&
                result.status_ == Status::SUCCESS && result.flow_id_ != 0 && rules_created == 3,
            "dynamic flex drop was not installed");
    require(!engine.rx_queue_has_flow_dependency(0, 0), "drop flow depends on queue 0");
    const auto flow_id = result.flow_id_;
    require(engine.delete_flow_async(flow_id, &op_id) == Status::SUCCESS &&
                engine.poll_flow_op(&result) == Status::SUCCESS && result.op_id_ == op_id &&
                result.status_ == Status::SUCCESS && rules_destroyed == 2 && actions_destroyed == 0,
            "deleting a runtime drop must leave the static action available");
    engine.shutdown();
    require(rules_destroyed == 3 && actions_destroyed == 1, "drop rule or action leaked");
  }

  static void geometry() {
    IbverbsEngine engine;
    detail::RawVerbsApi verbs{};
    verbs.dv_devx_alloc_uar = [](ibv_context*, uint32_t) -> mlx5dv_devx_uar* { return nullptr; };
    engine.verbs_ = &verbs;
    MemoryRegionConfig discard{};
    discard.kind_ = MemoryKind::NULL_MR;
    engine.cfg_.mrs_["discard"] = discard;
    IbvRxQueue q;
    q.mr_names = {"discard"};
    q.regions.resize(1);
    q.batch_size = 513;
    require(engine.create_regular_rq(q) == Status::GENERIC_FAILURE,
            "geometry test unexpectedly reached hardware");
    require(q.num_wqe == 1024, "discard-only RQ cannot fill a non-power-of-two burst");
    q.batch_size = 32769;
    require(engine.create_regular_rq(q) == Status::INVALID_PARAMETER,
            "accepted a zero-timeout burst larger than the RQ limit");
    engine.cfg_.mrs_["discard"].kind_ = MemoryKind::HOST;
    engine.cfg_.mrs_["discard"].num_bufs_ = 64;
    q.batch_size = 128;
    require(engine.create_regular_rq(q) == Status::INVALID_PARAMETER,
            "accepted a burst larger than retained storage");
    q.timeout_us = 1;
    require(engine.create_regular_rq(q) == Status::GENERIC_FAILURE && q.num_wqe == 64,
            "partial-burst timeout did not allow a smaller RQ");
    q.timeout_us = 0;
    q.poll_mode = QueuePollMode::DIRECT;
    require(engine.create_regular_rq(q) == Status::GENERIC_FAILURE,
            "direct polling must allow partial bursts without a timeout");
    engine.verbs_ = nullptr;
  }

  static void failed_add_cleanup() {
    IbverbsEngine engine;
    engine.cfg_.ifs_.resize(2);
    RxQueueConfig original_rx{};
    TxQueueConfig original_tx{};
    original_rx.common_.id_ = original_tx.common_.id_ = 0;
    engine.cfg_.ifs_[0].rx_.queues_ = {original_rx};
    engine.cfg_.ifs_[0].tx_.queues_ = {original_tx};
    InterfaceConfig interface{};
    interface.port_id_ = 1;
    RxQueueConfig rx{};
    TxQueueConfig tx{};
    rx.common_.id_ = tx.common_.id_ = 2;
    MemoryRegionConfig discard{};
    discard.kind_ = MemoryKind::NULL_MR;
    engine.cfg_.mrs_["discard"] = discard;
    rx.common_.mrs_ = {"discard", "discard"};
    tx.common_.mrs_ = {"discard"};
    IbvRxQueue rq;
    IbvTxQueue tq;
    require(engine.setup_rx_queue(rq, interface, rx) == Status::INVALID_PARAMETER,
            "invalid RX configuration accepted");
    require(engine.setup_tx_queue(tq, interface, tx) == Status::INVALID_PARAMETER,
            "invalid TX configuration accepted");
    require(rq.port_id == 1 && rq.queue_id == 2 && tq.port_id == 1 && tq.queue_id == 2,
            "failed setup did not retain its own identity");
    engine.destroy_rx_queue(rq);
    engine.destroy_tx_queue(tq);
    IbvRxQueue never_started_rx;
    IbvTxQueue never_started_tx;
    engine.destroy_rx_queue(never_started_rx);
    engine.destroy_tx_queue(never_started_tx);
    require(
        engine.cfg_.ifs_[0].rx_.queues_.size() == 1 && engine.cfg_.ifs_[0].tx_.queues_.size() == 1,
        "failed add cleanup erased interface 0 queue 0");
  }

  static void error_credits(bool direct, bool error_first) {
    IbverbsEngine engine;
    engine.max_batch_ = 8;
    engine.cfg_.common_.master_core_ = -1;
    engine.cfg_.rx_meta_buffers_ = engine.cfg_.tx_meta_buffers_ = 8;
    require(engine.initialize_burst_pools(), "metadata pools failed");
    IbvRxQueue q;
    q.striding = false;
    q.poll_mode = direct ? QueuePollMode::DIRECT : QueuePollMode::INDIRECT;
    if (!direct) {
      q.ring = Ring::create("rx_error_test", 8, RingMode::SPSC);
      require(q.ring != nullptr, "RX handoff ring failed");
    }
    q.num_wqe = 4;
    q.strides_per_wqe = 1;
    q.batch_size = 4;
    q.num_segs = 1;
    q.rq_pi = 4;
    q.freed_strides = std::make_unique<std::atomic<uint32_t>[]>(4);
    for (size_t i = 0; i < 4; ++i) q.freed_strides[i].store(0);
    std::array<uint8_t, 256> data{};
    q.regions.push_back({data.data(), 123, 64, 16});
    alignas(64) std::array<mlx5_cqe64, 8> cq{};
    for (auto& cqe : cq) cqe.op_own = MLX5_CQE_INVALID << 4;
    uint32_t cq_db = 0;
    std::array<uint32_t, 2> rq_db{};
    q.rq_dbr = rq_db.data();
    q.dv_cq.buf = cq.data();
    q.dv_cq.cqe_cnt = cq.size();
    q.dv_cq.cqe_size = sizeof(mlx5_cqe64);
    q.dv_cq.dbrec = &cq_db;
    const uint16_t error_slot = error_first ? 0 : 1;
    const uint16_t packet_slot = error_first ? 1 : 0;
    auto* error = reinterpret_cast<mlx5_err_cqe*>(&cq[error_slot]);
    error->syndrome = MLX5_CQE_SYNDROME_LOCAL_LENGTH_ERR;
    error->wqe_counter = htobe16(error_slot);
    error->op_own = MLX5_CQE_RESP_ERR << 4;
    cq[packet_slot].op_own = MLX5_CQE_RESP_SEND << 4;
    cq[packet_slot].wqe_counter = htobe16(packet_slot);
    cq[packet_slot].byte_cnt = htobe32(16);
    BurstParams* burst = nullptr;
    require(engine.rx_poll_queue(&q, direct ? &burst : nullptr) == Status::SUCCESS,
            "an error prevented a valid packet from being polled");
    if (!direct) {
      require(q.ring->dequeue(reinterpret_cast<void**>(&burst)),
              "error did not publish a zero-timeout partial batch");
    }
    require(burst != nullptr, "valid packet was not returned");
    require(q.dbg_err == 1 && q.rq_pi == (error_first ? 5U : 4U),
            "error WQE credit did not respect cyclic refill order");
    require(
        q.outstanding_strides.load() == 1 && burst->pkts[0][0] == data.data() + 64 * packet_slot,
        "error changed ownership of the successful packet");
    require(q.cq_ci == 2 && be32toh(cq_db) == 2, "CQ credits were not published");
    engine.release_strides(q, packet_slot, 1);
    engine.devx_advance_producer(q);
    require(q.rq_pi == 6 && be32toh(rq_db[0]) == 6,
            "freeing the valid packet did not repost both consumed WQEs");
    engine.rx_meta_pool_->put(burst);
    for (uint16_t i = 2; i < 4; ++i) {
      auto* failed = reinterpret_cast<mlx5_err_cqe*>(&cq[i]);
      failed->syndrome = MLX5_CQE_SYNDROME_LOCAL_LENGTH_ERR;
      failed->wqe_counter = htobe16(i);
      failed->op_own = MLX5_CQE_RESP_ERR << 4;
    }
    burst = nullptr;
    require(engine.rx_poll_queue(&q, direct ? &burst : nullptr) ==
                    (direct ? Status::NOT_READY : Status::SUCCESS) &&
                burst == nullptr,
            "error-only completions returned a packet");
    if (!direct) require(q.ring->count() == 0, "error-only completions published a burst");
    require(q.rq_pi == 8 && q.outstanding_strides.load() == 0,
            "consecutive errors leaked credits or underflowed caller ownership");
    engine.destroy_rx_queue(q);
  }
};
}  // namespace daqiri

int main() {
  try {
    daqiri::IbverbsEngineRxTestPeer::geometry();
    daqiri::IbverbsEngineRxTestPeer::transform_rule_levels();
    daqiri::IbverbsEngineRxTestPeer::flex_drop_rules();
    daqiri::IbverbsEngineRxTestPeer::failed_add_cleanup();
    daqiri::IbverbsEngineRxTestPeer::pause_lifecycle();
    for (bool direct : {false, true}) {
      for (bool error_first : {false, true}) {
        daqiri::IbverbsEngineRxTestPeer::error_credits(direct, error_first);
      }
    }
    std::cout << "PASS: RX capacity, failed-add cleanup, and error credit recovery\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
