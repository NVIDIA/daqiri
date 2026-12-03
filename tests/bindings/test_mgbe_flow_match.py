# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Hardware-free coverage of the existing flow API used by MGBE and CX7."""
import daqiri
import pytest


@pytest.mark.bindings
def test_shared_ipv4_udp_flow_round_trip():
    rule = daqiri.FlowConfig()
    rule.match.type = daqiri.FlowMatchType.IPV4_UDP
    rule.match.udp_src = 10000
    rule.match.udp_dst = 9000
    rule.match.ipv4_len = 46
    rule.action.type = daqiri.FlowType.QUEUE
    rule.action.id = 1
    result = rule.match
    assert result.type == daqiri.FlowMatchType.IPV4_UDP
    assert result.udp_src == 10000 and result.udp_dst == 9000
    assert result.ipv4_len == 46 and rule.action.id == 1
