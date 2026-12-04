// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <utility>
#include "src/engine.h"

namespace daqiri::detail {

// Carry a specific failure status through the existing bool initialization
// virtual. Engines that return false without reporting a status keep the
// public INTERNAL_ERROR fallback.
class EngineInitStatus {
 public:
  static Status initialize(Engine& engine, const NetworkConfig& cfg) {
    EngineInitStatus scope;
    return engine.set_config_and_initialize(cfg) ? Status::SUCCESS : scope.failure_;
  }

  static void report_failure(Status status) {
    if (current_ != nullptr) {
      current_->failure_ = status;
    }
  }

 private:
  EngineInitStatus() : previous_(std::exchange(current_, this)) {}
  ~EngineInitStatus() {
    current_ = previous_;
  }

  // The common and engine DSOs share this default-visible inline TLS slot.
  // Each has a definition, so a newer DSO can still load with an older peer.
  inline static thread_local EngineInitStatus* current_ = nullptr;
  EngineInitStatus* previous_;
  Status failure_ = Status::INTERNAL_ERROR;
};

}  // namespace daqiri::detail
