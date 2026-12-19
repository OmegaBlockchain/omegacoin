#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Room name index: crash consistency of its early flush.

The name index flushes on its own (-smsgnameindexflush), so it can reach
disk ahead of the node's block index and chainstate, which are only written
at the node's periodic flush. Register and renew a name with the index
flushed after every block, kill -9 the node before its chainstate flush, and
restart it:

- the node keeps running (the index never shuts it down);
- the name shows as free but registering it is refused, as the node is not
  in sync (no peers yet);
- the index sees that its position is not on the active chain and
  rebuilds from its start height;
- after the blocks come back from the peer, every block was applied once:
  the expiry shows exactly one registration and one renewal, and both
  nodes agree.
"""

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

LEASE, WINDOW = 200, 20


class RoomNamesCrashTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [["-smsgnameindexflush=1"], []]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def kill_node0(self):
        node = self.nodes[0]
        node.process.kill()
        node.process.wait(timeout=60)
        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None

    def run_test(self):
        n0, n1 = self.nodes
        self.log.info("Mine past DIP0003 and mature coins")
        n0.generate(460)
        self.sync_blocks()

        self.log.info("Clean restart: the node's last chainstate flush is now")
        self.restart_node(0)
        self.connect_nodes(0, 1)
        flushed_height = n0.getblockcount()

        self.log.info("Register and renew with the index flushed after every block")
        n0.smsgregistername("Oslo")
        n0.generate(1)
        reg = n0.getblockcount()
        n0.generate(reg + LEASE - WINDOW - 1 - n0.getblockcount())
        with n0.assert_debug_log(["smsgnameindex: flushed"]):
            assert_equal(n0.smsgupdatename("oslo", {"renew": True})["projected_expiry"], reg + 2 * LEASE)
            n0.generate(1)
            n0.syncwithvalidationinterfacequeue()
        self.sync_blocks()
        expected = n1.smsgnameinfo("oslo")
        assert_equal(expected["expiry"], reg + 2 * LEASE)
        assert_equal(n0.smsgnameinfo("oslo"), expected)

        self.log.info("kill -9 before the node's chainstate flush")
        self.kill_node0()
        with n0.assert_debug_log(["smsgnameindex: applied block", "is not on the active chain; rebuilding from height 1"],
                                 unexpected_msgs=["smsgnameindex: ERROR", "fatal internal error"], timeout=30):
            self.start_node(0)
        # The crash lost the node's chainstate past the clean restart. Nothing rewinds
        # further: the unclean-shutdown rewind of e60dc000c is removed.
        assert n0.getblockcount() < flushed_height + 1
        assert_equal(n0.smsgnameinfo("oslo")["state"], "free")
        # The name shows as free, but the node is not in sync: registering is refused.
        assert_raises_rpc_error(-9, "has no peers", n0.smsgregistername, "Oslo")
        n0.stderr.seek(0)
        startup_stderr = n0.stderr.read().decode("utf-8").strip()
        assert "did not shut down cleanly" not in startup_stderr

        self.log.info("The blocks come back from the peer; each is applied once")
        self.connect_nodes(0, 1)
        self.sync_blocks()
        assert_equal(n0.smsgnameinfo("oslo"), expected)
        assert_equal(n0.smsglistnames({"count": 1000}), n1.smsglistnames({"count": 1000}))
        assert_raises_rpc_error(-8, "not free (owned)", n0.smsgregistername, "Oslo")

        self.log.info("A second clean restart resumes without a rebuild")
        self.stop_node(0, expected_stderr=startup_stderr)
        with n0.assert_debug_log([], unexpected_msgs=["rebuilding"]):
            self.start_node(0)
        self.connect_nodes(0, 1)
        assert_equal(n0.smsgnameinfo("oslo"), expected)


if __name__ == '__main__':
    RoomNamesCrashTest().main()
