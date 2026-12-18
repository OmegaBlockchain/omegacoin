#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""SMSG room index on a pruned node.

- The room index skips blocks below its floor (-smsgroomindexfloor, regtest
  only), so it rebuilds on a node that has pruned them.
- If a block it needs is pruned, it disables itself: the node keeps running
  and the room RPCs say so, with the -reindex hint.
- Pruning (-prune=1, pruneblockchain) keeps what the indexes still need
  (the index prune lock; unit tested in smsgnameindex_tests).
"""
import os
import shutil

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until

FLOOR = 700
PRUNED_NODE_WARNING = "Warning: You are starting with governance validation disabled. This is expected because you are running a pruned node."


class RoomIndexPruneTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.base_args = ["-prune=1", "-fastprune"]
        self.extra_args = [self.base_args + ["-smsgroomindexfloor=%d" % FLOOR]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def room_index_dir(self):
        return os.path.join(self.nodes[0].datadir, self.chain, "indexes", "smsgroomindex")

    def restart_without_room_index(self, args):
        self.stop_node(0, expected_stderr=PRUNED_NODE_WARNING)
        shutil.rmtree(self.room_index_dir())
        self.start_node(0, args)

    def run_test(self):
        node = self.nodes[0]
        self.log.info("Mine past DIP0003 and the floor; create a room above the floor")
        node.generate(FLOOR + 20)
        room = node.smsgcreateroom("Above the floor")["txid"]
        node.generate(1)
        assert_equal(node.smsggetroominfo(room)["height"], FLOOR + 21)
        node.generate(400)

        self.log.info("Prune below the floor")
        pruned_to = node.pruneblockchain(FLOOR - 50)
        assert 100 < pruned_to <= FLOOR - 50, pruned_to
        assert_raises_rpc_error(-1, "pruned data", node.getblock, node.getblockhash(1))

        self.log.info("The room index rebuilds from its floor; nothing below it is read")
        with node.assert_debug_log([], unexpected_msgs=["room index is disabled", "Failed to read block"]):
            self.restart_without_room_index(self.extra_args[0])
            self.wait_for_room(node, room)
        assert_equal(node.smsggetroominfo(room)["height"], FLOOR + 21)
        assert room in [r["txid"] for r in node.smsglistrooms()]

        self.log.info("Without the floor it needs pruned blocks: the index disables itself, not the node")
        with node.assert_debug_log(["smsgroomindex: ERROR: block", "The room index is disabled; the node keeps running"], timeout=30):
            self.restart_without_room_index(self.base_args)
        assert_raises_rpc_error(-32603, "SMSG room index is disabled", node.smsglistrooms)
        assert_raises_rpc_error(-32603, "Restart with -reindex", node.smsggetroominfo, room)
        height = node.getblockcount()
        node.generate(1)
        assert_equal(node.getblockcount(), height + 1)
        assert_equal(node.smsgnameinfo("anything")["state"], "free")  # the name index is unaffected

        self.log.info("Back with the floor: the room index works again")
        self.restart_without_room_index(self.extra_args[0])
        self.wait_for_room(node, room)
        assert_equal(node.smsggetroominfo(room)["height"], FLOOR + 21)
        self.stop_node(0, expected_stderr=PRUNED_NODE_WARNING)

    @staticmethod
    def wait_for_room(node, room):
        """The room index has synced past the room's block (no RPC reports its height)."""
        def found():
            try:
                node.smsggetroominfo(room)
                return True
            except JSONRPCException:
                return False
        wait_until(found, timeout=60)


if __name__ == '__main__':
    RoomIndexPruneTest().main()
