#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Stall-recovery fork: difficulty relief after long block gaps, 10 minute future limit.

From nPowEmergencyHeight (-powemergencyheight on regtest, with -powretarget so
regtest retargets like mainnet) a block stamped more than 20 minutes after its
parent may use a target 2^(1 + (delta - 1200) / 600) times the LWMA target,
capped at powLimit. Validation accepts any canonical nBits between the LWMA
value and the relief value. The future block time limit drops from 2 h to
10 min. This test checks:

- before the fork height: no relief, 2 h future limit;
- from the fork height: 10 min future limit;
- getblocktemplate bits follow the relief schedule;
- proposals: hard, easy and in-between nBits valid; outside the range bad-diffbits;
- a mined relief block is accepted by an upgraded node and rejected
  (bad-diffbits) by a node without the rule, i.e. the change is a hard fork.
"""

from test_framework.blocktools import create_coinbase
from test_framework.messages import CBlock
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, wait_until

LWMA_HEIGHT = 1
FORK_HEIGHT = 200
MIN_GAP = 75                    # nPowTargetSpacing / 2 on regtest
DELAY = 1200
STEP = 600
FTL_OLD = 2 * 60 * 60
FTL_NEW = 10 * 60
POW_LIMIT = (1 << 255) - 1      # regtest powLimit 7fff...ff


def set_compact(bits):
    size = bits >> 24
    word = bits & 0x007fffff
    if size <= 3:
        return word >> (8 * (3 - size))
    return word << (8 * (size - 3))


def get_compact(target):
    size = (target.bit_length() + 7) // 8
    if size <= 3:
        compact = target << (8 * (3 - size))
    else:
        compact = target >> (8 * (size - 3))
    if compact & 0x00800000:
        compact >>= 8
        size += 1
    return compact | (size << 24)


def relief_bits(hard_bits, delta):
    if delta <= DELAY:
        return hard_bits
    steps = min(256, 1 + (delta - DELAY) // STEP)
    target = set_compact(hard_bits)
    target = POW_LIMIT if target > (POW_LIMIT >> steps) else target << steps
    return get_compact(target)


class PowEmergencyTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        common = ["-powretarget=1", "-lwmaheight=%d" % LWMA_HEIGHT]
        self.extra_args = [
            common + ["-powemergencyheight=%d" % FORK_HEIGHT],
            common + ["-powemergencyheight=%d" % FORK_HEIGHT],
            common,  # node2: old rules, no relief, 2 h future limit
        ]

    def skip_test_if_missing_module(self):
        pass

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

    def set_time(self, t):
        for node in self.nodes:
            node.setmocktime(t)

    def tip_time(self, node):
        return node.getblockheader(node.getbestblockhash())["time"]

    def wait_tips(self, nodes):
        # Own wait: the framework's sync helper resets mocktime.
        wait_until(lambda: len(set(n.getbestblockhash() for n in nodes)) == 1, timeout=60)

    def gen(self, node):
        return node.generatetoaddress(1, node.get_deterministic_priv_key().address)[0]

    def mine_at_min_gap(self, count):
        """Mine count blocks on node0, each MIN_GAP after its parent (raises difficulty)."""
        for _ in range(count):
            self.set_time(self.tip_time(self.nodes[0]) + MIN_GAP)
            self.gen(self.nodes[0])

    def proposal(self, node, ntime, nbits):
        tmpl = node.getblocktemplate()
        coinbase = create_coinbase(height=int(tmpl["height"]))
        coinbase.vout[0].nValue = tmpl["coinbasevalue"]
        coinbase.rehash()
        block = CBlock()
        block.nVersion = tmpl["version"]
        block.hashPrevBlock = int(tmpl["previousblockhash"], 16)
        block.nTime = ntime
        block.nBits = nbits
        block.nNonce = 0
        block.vtx = [coinbase]
        block.hashMerkleRoot = block.calc_merkle_root()
        return node.getblocktemplate(template_request={"data": block.serialize().hex(), "mode": "proposal"})

    def template_bits(self, node):
        return int(node.getblocktemplate()["bits"], 16)

    def run_test(self):
        n0, n1, n2 = self.nodes
        self.set_time(self.mocktime)

        self.log.info("Raise difficulty below the fork height (blocks at the minimum gap)")
        self.mine_at_min_gap(FORK_HEIGHT - 2)
        self.wait_tips(self.nodes)
        assert_equal(n0.getblockcount(), FORK_HEIGHT - 2)  # next block FORK_HEIGHT - 1: old rules
        parent = self.tip_time(n0)
        self.set_time(parent + 100)
        hard = self.template_bits(n0)
        assert set_compact(hard) < POW_LIMIT >> 4, "difficulty must leave room for relief"

        self.log.info("Before the fork height: no relief, 2 h future limit")
        self.set_time(parent + 3 * DELAY)
        assert_equal(self.template_bits(n0), hard)
        assert_equal(self.proposal(n0, parent + 3 * DELAY, relief_bits(hard, 3 * DELAY)), "bad-diffbits")
        now = parent + 100
        self.set_time(now)
        assert_equal(self.proposal(n0, now + FTL_OLD, hard), None)
        assert_equal(self.proposal(n0, now + FTL_OLD + 1, hard), "time-too-new")

        self.log.info("Mine to the block before the fork; the next block uses the new rules")
        self.mine_at_min_gap(1)
        self.wait_tips(self.nodes)
        assert_equal(n0.getblockcount(), FORK_HEIGHT - 1)
        parent = self.tip_time(n0)

        self.log.info("From the fork height: 10 minute future limit")
        now = parent + 100
        self.set_time(now)
        hard = self.template_bits(n0)
        assert_equal(self.proposal(n0, now + FTL_NEW, relief_bits(hard, now + FTL_NEW - parent)), None)
        assert_equal(self.proposal(n0, now + FTL_NEW + 1, relief_bits(hard, now + FTL_NEW + 1 - parent)), "time-too-new")
        # node2 (old rules) still allows 2 h.
        assert_equal(self.proposal(n2, now + FTL_OLD, hard), None)

        self.log.info("getblocktemplate bits follow the relief schedule")
        for delta in (DELAY, DELAY + 1, DELAY + STEP - 1, DELAY + STEP, DELAY + 5 * STEP):
            self.set_time(parent + delta)
            tmpl = n0.getblocktemplate()
            assert_equal(tmpl["curtime"], parent + delta)
            assert_equal(int(tmpl["bits"], 16), relief_bits(hard, delta))
        assert_equal(relief_bits(hard, DELAY + 1), get_compact(set_compact(hard) << 1))
        assert_equal(relief_bits(hard, DELAY + STEP), get_compact(set_compact(hard) << 2))
        # A long stall saturates at powLimit.
        self.set_time(parent + 10 * 24 * 3600)
        assert_equal(self.template_bits(n0), get_compact(POW_LIMIT))

        self.log.info("Proposals: any canonical nBits between LWMA and relief is valid")
        delta = DELAY + STEP + 100   # two doublings permitted
        t = parent + delta
        self.set_time(t)
        easy = relief_bits(hard, delta)
        assert_equal(easy, get_compact(set_compact(hard) << 2))
        assert_equal(self.proposal(n0, t, hard), None)
        assert_equal(self.proposal(n0, t, easy), None)
        assert_equal(self.proposal(n0, t, get_compact(set_compact(hard) << 1)), None)
        assert_equal(self.proposal(n0, t, get_compact(set_compact(hard) * 3)), None)
        assert_equal(self.proposal(n0, t, get_compact(set_compact(hard) << 3)), "bad-diffbits")
        assert_equal(self.proposal(n0, t, get_compact(set_compact(hard) >> 1)), "bad-diffbits")
        # Same rules on node2 (old): only the LWMA value is valid.
        assert_equal(self.proposal(n2, t, hard), None)
        assert_equal(self.proposal(n2, t, easy), "bad-diffbits")

        self.log.info("A relief block is accepted by upgraded nodes and rejected by old nodes")
        old_tip = n2.getbestblockhash()
        with n2.assert_debug_log(expected_msgs=["bad-diffbits"], timeout=30):
            relief_hash = self.gen(n0)
        block = n0.getblock(relief_hash)
        assert_equal(block["height"], FORK_HEIGHT)
        assert_equal(int(block["bits"], 16), easy)
        self.wait_tips([n0, n1])
        assert_equal(n1.getbestblockhash(), relief_hash)
        assert_equal(n2.getbestblockhash(), old_tip)

        self.log.info("Upgraded nodes keep extending the chain after the relief block")
        for _ in range(3):
            self.set_time(self.tip_time(n0) + MIN_GAP)
            self.gen(n0)
        self.wait_tips([n0, n1])
        assert_equal(n1.getblockcount(), FORK_HEIGHT + 3)
        assert_equal(n2.getbestblockhash(), old_tip)


if __name__ == '__main__':
    PowEmergencyTest().main()
