#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Block templates honour the LWMA minimum block time gap.

From nPowLWMAHeight a block must be at least nPowTargetSpacing / 2 after its
parent: 30 s on mainnet, 75 s on regtest (ContextualCheckBlockHeader,
"time-too-close"). The miner used to stamp templates with max(MTP + 1, now)
only, so CreateNewBlock failed for that long after every block, and for up to
two hours after a block stamped near the future-time limit. This test checks:

- back-to-back generatetoaddress succeeds and stamps parent + gap;
- getblocktemplate mintime/curtime respect parent + gap;
- the consensus rule itself is unchanged (parent + gap - 1 rejected, + gap valid);
- a template follows the wall clock when it is past the minimum;
- a future-dated parent no longer halts mining;
- a parent so close to the future limit that parent + gap is too far ahead
  fails cleanly with time-too-new and recovers once the clock moves on;
- the rule is not applied below the activation height.
"""

from test_framework.blocktools import create_coinbase
from test_framework.messages import CBlock
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until

LWMA_HEIGHT = 20
MIN_GAP = 75          # nPowTargetSpacing / 2 on regtest (150 s spacing; mainnet: 30 s)
MAX_FUTURE = 2 * 60 * 60


class LwmaMinTimeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [["-lwmaheight=%d" % LWMA_HEIGHT]] * self.num_nodes

    def skip_test_if_missing_module(self):
        pass

    def tip_time(self, node):
        return node.getblockheader(node.getbestblockhash())["time"]

    def set_times(self, t0, t1=None):
        self.nodes[0].setmocktime(t0)
        self.nodes[1].setmocktime(t1 if t1 is not None else t0)

    def wait_same_tip(self):
        # Own wait: the framework's sync helper resets all mocktimes.
        wait_until(lambda: self.nodes[0].getbestblockhash() == self.nodes[1].getbestblockhash(), timeout=60)

    def gen(self, node):
        return node.generatetoaddress(1, node.get_deterministic_priv_key().address)[0]

    def proposal(self, node, ntime):
        tmpl = node.getblocktemplate()
        coinbase = create_coinbase(height=int(tmpl["height"]))
        coinbase.vout[0].nValue = tmpl["coinbasevalue"]
        coinbase.rehash()
        block = CBlock()
        block.nVersion = tmpl["version"]
        block.hashPrevBlock = int(tmpl["previousblockhash"], 16)
        block.nTime = ntime
        block.nBits = int(tmpl["bits"], 16)
        block.nNonce = 0
        block.vtx = [coinbase]
        block.hashMerkleRoot = block.calc_merkle_root()
        return node.getblocktemplate(template_request={"data": block.serialize().hex(), "mode": "proposal"})

    def run_test(self):
        n0, n1 = self.nodes
        clock = self.mocktime
        self.set_times(clock)

        self.log.info("Below the activation height the minimum gap is not applied")
        for _ in range(LWMA_HEIGHT - 2):
            self.gen(n0)
        self.wait_same_tip()
        assert_equal(n0.getblockcount(), LWMA_HEIGHT - 2)  # next block is below the activation height
        tmpl = n0.getblocktemplate()
        tip = n0.getblockheader(n0.getbestblockhash())
        assert_equal(tmpl["mintime"], tip["mediantime"] + 1)
        parent = tip["time"]
        self.gen(n0)  # height LWMA_HEIGHT - 1: closer than the gap to its parent is still allowed
        assert self.tip_time(n0) - parent < MIN_GAP

        self.log.info("Back-to-back generatetoaddress from the activation height stamps parent + gap")
        for _ in range(10):
            parent = self.tip_time(n0)
            self.gen(n0)
            assert_equal(self.tip_time(n0), parent + MIN_GAP)
        self.wait_same_tip()
        assert_equal(n1.getblockcount(), LWMA_HEIGHT + 9)

        self.log.info("getblocktemplate reports mintime = parent + gap and a curtime that honours it")
        tmpl = n0.getblocktemplate()
        parent = self.tip_time(n0)
        assert_equal(tmpl["mintime"], parent + MIN_GAP)
        assert_equal(tmpl["curtime"], parent + MIN_GAP)

        self.log.info("Consensus rule unchanged: parent + gap - 1 rejected, parent + gap valid")
        assert_equal(self.proposal(n0, parent + MIN_GAP - 1), "time-too-close")
        assert_equal(self.proposal(n0, parent + MIN_GAP), None)

        self.log.info("Template follows the wall clock once it is past the minimum")
        clock = parent + 100
        self.set_times(clock)
        self.gen(n0)
        assert_equal(self.tip_time(n0), clock)
        self.wait_same_tip()

        self.log.info("A future-dated parent no longer halts mining")
        future = clock + MAX_FUTURE - 200
        self.set_times(clock, future)
        self.gen(n1)
        assert_equal(self.tip_time(n1), future)
        self.wait_same_tip()  # node0 (clock behind) accepts it
        self.gen(n0)          # used to fail: TestBlockValidity time-too-close
        assert_equal(self.tip_time(n0), future + MIN_GAP)
        self.wait_same_tip()

        self.log.info("Parent at the future limit: template fails time-too-new, then recovers")
        edge = clock + MAX_FUTURE - 10
        self.set_times(clock, edge)
        self.gen(n1)
        self.wait_same_tip()
        assert_raises_rpc_error(None, "time-too-new", n0.generatetoaddress, 1, n0.get_deterministic_priv_key().address)
        height = n0.getblockcount()
        self.set_times(clock + MIN_GAP, edge)
        self.gen(n0)
        assert_equal(n0.getblockcount(), height + 1)
        assert_equal(self.tip_time(n0), edge + MIN_GAP)
        self.wait_same_tip()


if __name__ == '__main__':
    LwmaMinTimeTest().main()
