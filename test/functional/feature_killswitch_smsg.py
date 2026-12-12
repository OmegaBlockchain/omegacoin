#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""SMSG receive kill does not re-download dropped messages.

A receive kill (SMSG_NET.recv_free here) drops messages before they are
stored, so the killed node's bucket never matches its peer's. Each time the
peer's bucket changes, the peer advertises every token in it again. Without
the fix the killed node asked for every message it had already dropped
(1, 2, 3, ... messages); with it, only the new one (1, 1, 1). After the lift
the messages are fetched normally.
"""

import os
import re
import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

ASK_RE = re.compile(r"Asking peer for (\d+) messages\.")


class KillSwitchSmsgTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            ["-debug=smsg"],
            ["-debug=smsg", "-killswitchforce=SMSG_NET.recv_free"],
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def asks(self, node):
        """'Asking peer for N messages' counts logged by node, in order."""
        path = os.path.join(node.datadir, self.chain, "debug.log")
        with open(path, encoding="utf-8") as f:
            return [int(m.group(1)) for m in ASK_RE.finditer(f.read())]

    def wait_with_mocktime(self, predicate, what, timeout=90):
        """SMSG sync is paced by GetTime(): keep the mocked clock moving while waiting."""
        end = time.time() + timeout
        while time.time() < end:
            if predicate():
                return
            self.bump_mocktime(3)
            time.sleep(0.5)
        raise AssertionError("timed out waiting for " + what)

    def active_messages(self, node):
        return sum(int(b["no. messages"]) for b in node.smsgbuckets("stats").get("buckets", []))

    def run_test(self):
        n0, n1 = self.nodes

        # Start just after an hour boundary so every message below shares one bucket
        # (SMSG_BUCKET_LEN is one hour); otherwise each message would get its own bucket
        # and the regression would not show.
        self.bump_mocktime(3600 - self.mocktime % 3600 + 10)
        n0.generate(1)
        self.sync_blocks()

        # A sending key in the SMSG key store (works whether or not SMSG has a wallet bound).
        n0.smsgimportprivkey(n0.dumpprivkey(n0.getnewaddress()))
        assert n1.getkillswitch()["groups"]["SMSG_NET"]["bits"][1]["killed"]

        self.log.info("Three trollbox messages: the killed node asks only for each new one")
        for i in range(1, 4):
            self.bump_mocktime(31)  # trollbox rate limit
            n0.trollboxsend("kill switch test message %d" % i)
            self.wait_with_mocktime(lambda: len(self.asks(n1)) >= i, "request %d" % i)
            # Give a repeat request time to show up if there were one.
            for _ in range(4):
                self.bump_mocktime(3)
                time.sleep(0.5)
        bucket_start = self.mocktime - self.mocktime % 3600
        assert self.mocktime - bucket_start < 3600
        assert_equal(self.asks(n1), [1, 1, 1])
        assert_equal(self.active_messages(n1), 0)  # all dropped
        assert_equal(self.active_messages(n0), 3)

        self.log.info("Lift: the dropped messages are fetched after reconnecting")
        self.restart_node(1, extra_args=["-debug=smsg"])
        self.connect_nodes(0, 1)
        self.wait_with_mocktime(lambda: self.active_messages(self.nodes[1]) == 3, "messages after lift")
        assert_equal(self.asks(self.nodes[1])[-1], 3)


if __name__ == '__main__':
    KillSwitchSmsgTest().main()
