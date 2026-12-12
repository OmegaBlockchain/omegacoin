#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""SMSG kills that drop received traffic: after the lift, peers announce their
buckets again, so messages sent during the kill arrive without reconnecting.

A node announces each bucket to a peer once (CSMSG::SendData moves lastMatched
on after every announcement). While SMSG_NET.inv or SMSG_NET.recv_free is
killed, node 1 drops node 0's announcement (inv) or the message itself
(recv_free); node 0 does not announce that bucket again unless it changes. The
lift makes every node announce all its buckets to every peer again, a minute
after the lift and again ten minutes after it (peers lift a little later).
"""

import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

SPORK_KEY = "cVuxJ3pPqrG2Dc5qnue5sjcf7SqjtnsPonus5f4S4tkmSCipvXG4"
TTL_1H = 1 << 48
SMSG_NET_RECV_FREE = 1
SMSG_NET_INV = 3


class KillSwitchSmsgReannounceTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            ["-debug=smsg", "-sporkkey=" + SPORK_KEY],
            ["-debug=smsg"],
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_network(self):
        self.setup_nodes()

    def tick(self, seconds):
        self.bump_mocktime(seconds)
        for n in self.nodes:
            n.mockscheduler(min(seconds, 31))

    def wait(self, predicate, seconds_per_step=3, steps=20):
        for _ in range(steps):
            if predicate():
                return True
            self.tick(seconds_per_step)
            time.sleep(0.5)
        return predicate()

    def messages(self, node):
        return sum(int(b["no. messages"]) for b in node.smsgbuckets("stats").get("buckets", []))

    def killed(self, node, index):
        bits = node.getkillswitch()["groups"]["SMSG_NET"]["bits"]
        return next(b["killed"] for b in bits if b["bit"] == index)

    def set_kill(self, index, on):
        n0, n1 = self.nodes
        self.tick(61)  # spork pacing
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_SMSG_NET", (TTL_1H | (1 << index)) if on else 0), "success")
        assert self.wait(lambda: all(self.killed(n, index) == on for n in self.nodes)), "kill state did not propagate"

    def run_test(self):
        n0, n1 = self.nodes
        self.bump_mocktime(3600 - self.mocktime % 3600 + 10)
        n0.generate(2)
        n1.generate(3)  # both out of IBD (SMSG waits for it)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        n0.smsgimportprivkey(n0.dumpprivkey(n0.getnewaddress()))

        self.log.info("Control: a message reaches node 1")
        self.tick(31)
        n0.trollboxsend("before any kill")
        assert self.wait(lambda: self.messages(n1) == 1), "SMSG path between the nodes does not work"

        for index, name in [(SMSG_NET_INV, "SMSG_NET.inv"), (SMSG_NET_RECV_FREE, "SMSG_NET.recv_free")]:
            expected = self.messages(n0) + 1
            self.log.info("Kill %s; node 0 sends while node 1 drops it", name)
            self.set_kill(index, True)
            self.tick(31)
            n0.trollboxsend("during %s" % name)
            assert self.wait(lambda: self.messages(n0) == expected, seconds_per_step=1), "node 0 did not store its message"
            # Node 0 announces the bucket during the kill (proved by its log);
            # node 1 drops it. Only the lift makes node 0 announce it again.
            with n0.assert_debug_log(["Sending 1 bucket headers."], timeout=20):
                for _ in range(5):
                    self.tick(3)
                    time.sleep(0.5)
            assert_equal(self.messages(n1), expected - 1)

            self.log.info("Lift %s; node 1 receives the message on the same connection", name)
            self.set_kill(index, False)
            assert self.wait(lambda: self.messages(n1) == expected, seconds_per_step=10, steps=30), \
                "node 1 did not receive the message sent during the %s kill" % name
            assert_equal(len(n1.getpeerinfo()), 1)  # same connection, nobody banned
            assert_equal(n1.getpeerinfo()[0]["banscore"], 0)


if __name__ == '__main__':
    KillSwitchSmsgReannounceTest().main()
