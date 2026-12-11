/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sensor_control_kernel.h"

namespace sensor_control {
namespace {

// One block handles one data packet: reduce max |sample|, then thread 0 decides whether the
// sensor needs a new gain and fills the control packet.
__global__ void sensor_control_kernel(const uint8_t* packet, GpuDecision* decision) {
  __shared__ float peaks[kSamples];
  const auto* header = reinterpret_cast<const PacketHeader*>(packet);
  const auto* samples = reinterpret_cast<const float*>(packet + sizeof(PacketHeader));

  const int i = threadIdx.x;
  peaks[i] = fabsf(samples[i]);
  __syncthreads();
  for (int stride = kSamples / 2; stride > 0; stride /= 2) {
    if (i < stride) {
      peaks[i] = fmaxf(peaks[i], peaks[i + stride]);
    }
    __syncthreads();
  }

  if (i == 0) {
    const float peak = peaks[0];
    decision->peak = peak;
    decision->send_control = 0;
    if (peak > 0.0f && fabsf(peak - kTargetPeak) > kTolerance * kTargetPeak) {
      decision->send_control = 1;
      decision->control =
          PacketHeader{kMagic, kControlPacket, 0, header->seq, header->gain * kTargetPeak / peak};
    }
  }
}

}  // namespace

cudaError_t launch_sensor_control_kernel(const uint8_t* packet, GpuDecision* decision) {
  sensor_control_kernel<<<1, kSamples>>>(packet, decision);
  return cudaGetLastError();
}

}  // namespace sensor_control
