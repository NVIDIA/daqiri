// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "mgbe_flow.hpp"
#include <daqiri/types.h>

namespace daqiri {
// One logical rule may expand to several hardware alternatives (IPv4 IHLs).
// All alternatives retain the configured flow ID and queue destination.
std::vector<mgbe::FlowRule> build_mgbe_flows(const InterfaceConfig& port);
}  // namespace daqiri
