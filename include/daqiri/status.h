/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

namespace daqiri {

/** @brief Status returned by DAQIRI operations. */
enum class Status {
  SUCCESS,
  NULL_PTR,
  NO_FREE_BURST_BUFFERS,
  NO_FREE_PACKET_BUFFERS,
  NOT_READY,
  INVALID_PARAMETER,
  NO_SPACE_AVAILABLE,
  NOT_SUPPORTED,
  GENERIC_FAILURE,
  CONNECT_FAILURE,
  INTERNAL_ERROR,
  RESOURCE_IN_USE,
  ALREADY_EXISTS,
  END_OF_STREAM,
};

}  // namespace daqiri
