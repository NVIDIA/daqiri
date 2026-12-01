# SPDX-License-Identifier: Apache-2.0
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
