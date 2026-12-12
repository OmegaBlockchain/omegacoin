#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""SMSG_NET.all lifted: peers that connected during the kill exchange messages without reconnecting.

SMSG peers enable each other with a one-time smsgPing/smsgPong exchange on first
contact (CSMSG::SendData). While SMSG_NET.all is killed, node 1 drops every smsg*
message (net_processing.cpp) and sends none. A peer that does not obey the kill
(node 0 here: -killswitchignore, as a gateway operator might set, or a node that had
not received the kill yet) sends its single smsgPing during the kill. Node 1 drops
it but remembers it, and answers with smsgPong after the lift, so node 0 enables
node 1 and announces its buckets: node 1 receives node 0's message on the same
connection (doc/killswitch.md: a lift resumes the feature, no restart).
"""

import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

SPORK_KEY = "cVuxJ3pPqrG2Dc5qnue5sjcf7SqjtnsPonus5f4S4tkmSCipvXG4"
KILL_SMSG_NET_ALL_1H = (1 << 48) | 1


class KillSwitchSmsgHandshakeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            ["-debug=smsg", "-sporkkey=" + SPORK_KEY, "-killswitchignore=SMSG_NET.all"],
            ["-debug=smsg"],
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_network(self):
        self.setup_nodes()  # not connected: node 1 must be killed before the first contact

    def wait_with_mocktime(self, predicate, timeout=60):
        end = time.time() + timeout
        while time.time() < end:
            if predicate():
                return True
            self.bump_mocktime(3)
            time.sleep(0.5)
        return False

    def active_messages(self, node):
        return sum(int(b["no. messages"]) for b in node.smsgbuckets("stats").get("buckets", []))

    def killed_all(self, node):
        return node.getkillswitch()["groups"]["SMSG_NET"]["bits"][0]["killed"]

    def run_test(self):
        n0, n1 = self.nodes
        self.bump_mocktime(3600 - self.mocktime % 3600 + 10)
        n0.generate(2)
        n1.generate(3)  # both out of IBD (SMSG waits for it); node 0 reorgs to node 1
        n0.smsgimportprivkey(n0.dumpprivkey(n0.getnewaddress()))

        self.log.info("Kill SMSG_NET.all on node 1 before it meets node 0 (offline delivery)")
        signed = n0.sporksign("SPORK_OMEGA_KILL_SMSG_NET", KILL_SMSG_NET_ALL_1H)
        n1.sporkrelay(signed["hex"])
        assert self.killed_all(n1)
        assert not self.killed_all(n0)  # ignored on node 0

        self.log.info("Connect during the kill; node 0's one-time smsgPing is dropped by node 1")
        self.connect_nodes(0, 1)
        self.sync_blocks()
        # node 0's smsgPing reached node 1 during the kill (SMSG commands count as "*other*";
        # node 0 sends nothing else before node 1 answers).
        assert self.wait_with_mocktime(lambda: n1.getpeerinfo()[0]["bytesrecv_per_msg"].get("*other*", 0) > 0, timeout=30)
        assert self.killed_all(n1)

        self.log.info("Lift on node 1 (same connection)")
        self.bump_mocktime(2)
        lift = n0.sporksign("SPORK_OMEGA_KILL_SMSG_NET", 0)
        n1.sporkrelay(lift["hex"])
        assert not self.killed_all(n1)
        for _ in range(10):
            self.bump_mocktime(3)
            time.sleep(0.3)

        self.log.info("Node 0 sends a trollbox message; node 1 receives it without reconnecting")
        self.bump_mocktime(31)
        n0.trollboxsend("after the lift")
        received = self.wait_with_mocktime(lambda: self.active_messages(n1) >= 1, timeout=45)
        self.log.info("node 1 smsgpeers: %s", n1.smsgpeers())
        self.log.info("node 0 smsgpeers: %s", n0.smsgpeers())
        assert received, "node 1 received nothing from node 0 after the lift"
        assert_equal(self.active_messages(n1), self.active_messages(n0))

        self.log.info("And the other way: node 1's message reaches node 0")
        n1.smsgimportprivkey(n1.dumpprivkey(n1.getnewaddress()))
        self.bump_mocktime(31)
        n1.trollboxsend("from node 1")
        assert self.wait_with_mocktime(lambda: self.active_messages(n0) >= 2, timeout=45)
        assert_equal(self.active_messages(n1), self.active_messages(n0))


if __name__ == '__main__':
    KillSwitchSmsgHandshakeTest().main()
