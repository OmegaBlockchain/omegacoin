#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Masternode liveness ban (BuildNewListFromBlock, consensus).

On regtest the ban is off unless -mnlivenesslookback is set. With it set:
- masternodes without a successful DKG within the lookback are banned, once
  some masternode shows recent DKG success (quorums demonstrably active);
- members of the latest quorums are not banned;
- once no masternode has a success within the lookback (quorums stopped),
  nobody else is banned.
"""

from test_framework.test_framework import DashTestFramework
from test_framework.util import assert_equal, assert_greater_than

LOOKBACK = 30
PERIOD = LOOKBACK // 2  # check interval
GRACE = 2 * LOOKBACK    # registration grace (regtest has no phantom purge)
QUORUM_TYPES = {"llmq_test": 100, "llmq_test_instantsend": 104, "llmq_test_v17": 102,
                "llmq_test_dip0024": 103, "llmq_test_platform": 106}


class LLMQLivenessTest(DashTestFramework):
    def set_test_params(self):
        num_nodes = 11
        self.set_dash_test_params(num_nodes, 10, [["-mnlivenesslookback=%d" % LOOKBACK]] * num_nodes,
                                  fast_dip3_enforcement=True)
        self.set_dash_llmq_test_params(3, 2)

    def statuses(self):
        """proTxHash -> status, for every masternode (banned ones included)."""
        return {mn["proTxHash"]: mn["status"] for mn in self.nodes[0].masternodelist("json").values()}

    def quorum_members(self):
        members = set()
        for name, hashes in self.nodes[0].quorum("list").items():
            if name not in QUORUM_TYPES:
                continue
            for qhash in hashes:
                info = self.nodes[0].quorum("info", QUORUM_TYPES[name], qhash)
                members.update(m["proTxHash"] for m in info["members"] if m["valid"])
        return members

    def run_test(self):
        node = self.nodes[0]
        assert all(s == "ENABLED" for s in self.statuses().values())

        self.log.info("No bans before any quorum: quorums are not demonstrably active")
        self.bump_mocktime(1)
        node.generate(GRACE + PERIOD)  # every registration grace has run out
        self.sync_blocks()
        assert all(s == "ENABLED" for s in self.statuses().values())

        self.log.info("A quorum forms: masternodes outside every quorum are banned")
        node.sporkupdate("SPORK_17_QUORUM_DKG_ENABLED", 0)
        self.wait_for_sporks_same()
        with node.assert_debug_log(["liveness ban: MN"]):
            self.mine_quorum()
            self.bump_mocktime(1)
            node.generate(PERIOD - node.getblockcount() % PERIOD)  # up to the next check
            self.sync_blocks()
        members = self.quorum_members()
        status = self.statuses()
        outsiders = [p for p in status if p not in members]
        assert_greater_than(len(outsiders), 0)
        for protx in members:
            assert_equal(status[protx], "ENABLED")
        for protx in outsiders:
            assert_equal(status[protx], "POSE_BANNED")

        self.log.info("Quorums stop: once no success is within the lookback, nobody else is banned")
        node.sporkupdate("SPORK_17_QUORUM_DKG_ENABLED", 4070908800)
        self.wait_for_sporks_same()
        self.bump_mocktime(1)
        node.generate(LOOKBACK + 2 * PERIOD)
        self.sync_blocks()
        status = self.statuses()
        for protx in members:
            assert_equal(status[protx], "ENABLED")


if __name__ == '__main__':
    LLMQLivenessTest().main()
