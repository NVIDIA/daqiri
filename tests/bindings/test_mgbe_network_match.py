# SPDX-License-Identifier: Apache-2.0
"""Hardware-free coverage of the public MGBE flow schema."""
import daqiri
import pytest


@pytest.mark.bindings
def test_network_match_round_trip():
    rule = daqiri.FlowConfig()
    rule.match.type = daqiri.FlowMatchType.NETWORK
    network = daqiri.NetworkMatch()
    network.version = 6
    network.protocol = 6
    network.dst_port = 9000
    network.match_dst = True
    network.dst = [0x20, 1] + [0] * 13 + [1]
    network.match_vlan = True
    network.vlan_id = 37
    rule.match.network_match = network
    result = rule.match.network_match
    assert result.version == 6 and result.protocol == 6
    assert result.dst_port == 9000 and result.src_port == 0
    assert result.match_dst and result.dst == network.dst
    assert result.match_vlan and result.vlan_id == 37
