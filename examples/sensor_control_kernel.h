/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include <cuda_runtime.h>

// Packet format and GPU side of the sensor control example. Like bench_pipeline.cu, the kernel
// lives in its own .cu file so nvcc never compiles the DAQIRI headers.
namespace sensor_control {

constexpr uint32_t kMagic = 0x44515343;  // "DQSC" as a uint32 in host byte order
constexpr uint16_t kDataPacket = 1;
constexpr uint16_t kControlPacket = 2;
constexpr int kSamples = 256;
constexpr float kTargetPeak = 1.0f;
constexpr float kTolerance = 0.1f;

// Both ends run on the same host, so the fields are in host byte order.
struct PacketHeader {
  uint32_t magic;
  uint16_t type;
  uint16_t reserved;
  uint32_t seq;
  float gain;  // DATA: gain the sensor applied. CONTROL: gain the sensor should apply.
};
static_assert(sizeof(PacketHeader) == 16, "PacketHeader must have no padding");

constexpr size_t kDataBytes = sizeof(PacketHeader) + kSamples * sizeof(float);

struct GpuDecision {
  float peak;
  int send_control;
  PacketHeader control;
};

// Measures the peak of the data packet in GPU memory and writes the decision, including the
// control packet to send when the peak leaves the target band.
cudaError_t launch_sensor_control_kernel(const uint8_t* packet, GpuDecision* decision);

}  // namespace sensor_control
