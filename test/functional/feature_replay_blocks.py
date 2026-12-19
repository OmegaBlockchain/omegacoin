#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Recovery at startup from a crash during a chainstate flush.

A flush writes the coins in batches. Node 1 is crashed while it writes them
(-dbcrashratio). It must then start and hold exactly what a node holds that did
the same without a crash: UTXO set, full masternode records, quorums, rooms,
room names and the address, spent and timestamp indexes. Both must accept the
next block.

Node 0 builds the blocks; nodes 2-4 are masternodes, for real quorums. Node 1
gets its blocks by RPC only.
"""

import http.client
import os
import shutil
import subprocess

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import DashTestFramework
from test_framework.util import assert_equal, wait_until

INDEXES = ["-addressindex", "-spentindex", "-timestampindex", "-txindex"]
CRASH_ERRORS = (ConnectionError, http.client.HTTPException, subprocess.CalledProcessError)
OFFLINE = ["-connect=0", "-persistmempool=0"]
DATA = ["blocks", "chainstate", "evodb", "llmq", "indexes"]
OFF, ON = 4070908800, 0


class Ops:
    """What node 1 does between its last good flush and the crash."""

    def __init__(self, blocks, next_block):
        self.blocks = blocks          # raw blocks to submit
        self.next_block = next_block  # submitted after the recovery


class ReplayBlocksTest(DashTestFramework):
    def set_test_params(self):
        self.set_dash_test_params(5, 3, extra_args=[INDEXES] * 5, fast_dip3_enforcement=True)
        self.rpc_timeout = 240

    # --- node 1's data directory

    def path(self, *parts):
        return os.path.join(self.options.tmpdir, *parts)

    def data(self, name):
        return self.path("node1", self.chain, name)

    def save(self, snapshot):
        shutil.rmtree(self.path(snapshot), ignore_errors=True)
        for name in DATA:
            if os.path.isdir(self.data(name)):
                shutil.copytree(self.data(name), self.path(snapshot, name))

    def restore(self, snapshot, names=DATA):
        for name in names:
            shutil.rmtree(self.data(name), ignore_errors=True)
            if os.path.isdir(self.path(snapshot, name)):
                shutil.copytree(self.path(snapshot, name), self.data(name))

    # --- running node 1

    def online(self):
        return [node for node in self.nodes if node.running]

    def bump_mocktime(self, t, update_nodes=True, nodes=None):
        super().bump_mocktime(t, update_nodes, nodes or self.online())

    def start(self, extra=()):
        self.nodes[1].mocktime = self.mocktime
        self.start_node(1, self.extra_args[1] + OFFLINE + list(extra))

    def gone(self):
        node = self.nodes[1]
        node.process.wait(timeout=60)
        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None

    def apply(self, ops):
        node = self.nodes[1]
        for block in ops.blocks:
            node.submitblock(block)

    def crash(self, before, ops, ratio=1):
        """From a snapshot, apply ops and crash while writing the coins.
        The batches are as small as possible. With ratio > 1 the crash comes
        at a random batch."""
        for _ in range(20):
            self.restore(before)
            self.start(["-dbcrashratio=%d" % ratio, "-dbbatchsize=1"])
            try:
                self.apply(ops)
                self.nodes[1].gettxoutsetinfo()  # flushes
            except CRASH_ERRORS:
                self.gone()
                return
            self.stop_node(1)
        raise AssertionError("node 1 did not crash")

    # --- what is compared

    def learn(self, hashes):
        """Remember everything in these blocks, on any branch, for the index queries."""
        for block_hash in hashes:
            block = self.nodes[0].getblock(block_hash, 2)
            self.times.add(block["time"])
            for tx in block["tx"]:
                for vout in tx["vout"]:
                    self.addresses.update(vout["scriptPubKey"].get("addresses", []))
                self.spends.update((v["txid"], v["vout"]) for v in tx["vin"] if "txid" in v)

    def spent_info(self, node, txid, index):
        try:
            info = node.getspentinfo({"txid": txid, "index": index})
        except JSONRPCException:
            return None
        return None if info["height"] == -1 else info  # -1: spent in the mempool, not in the index

    def state(self, node):
        node.syncwithvalidationinterfacequeue()
        utxo = node.gettxoutsetinfo()
        masternodes = node.protx("list", "registered", True)
        for mn in masternodes:
            # Not chain state: whose wallet holds the keys, and connection timers
            mn.pop("wallet", None)
            mn.pop("metaInfo", None)
        query = {"addresses": sorted(self.addresses)}

        def rows(result):
            return sorted(str(row) for row in result)

        def or_error(call, *args):
            # The room and name indexes may still be catching up: compared again by the caller
            try:
                return str(call(*args))
            except JSONRPCException as e:
                return str(e)

        return {
            "utxo": [str(utxo[k]) for k in ("height", "bestblock", "hash_serialized_2", "txouts", "total_amount")],
            "masternodes": sorted(str(sorted(mn.items())) for mn in masternodes),
            "list diff": str(node.protx("diff", 1, utxo["height"])),
            "quorums": str(node.quorum("listextended")) + str(node.quorum("list", 100)),
            "rooms": or_error(node.smsglistrooms, None, True),
            "names": or_error(node.smsglistnames, {"count": 1000}),
            "address deltas": rows(node.getaddressdeltas(query)),
            "address utxos": rows(node.getaddressutxos(query)),
            "spent": [s for s in ((o, self.spent_info(node, *o)) for o in sorted(self.spends)) if s[1] is not None],
            "timestamps": sorted(node.getblockhashes(max(self.times) + 1, min(self.times) - 1)),
        }

    def check_state(self, expected):
        got = {}

        def same():
            got.update(self.state(self.nodes[1]))
            return got == expected
        try:
            wait_until(same, timeout=20, sleep=0.5)
        except AssertionError:
            for key in expected:
                if got[key] != expected[key]:
                    a, b = ([v] if isinstance(v, str) else v for v in (got[key], expected[key]))
                    self.log.error("%s differs:\n  only here     %s\n  only expected %s", key,
                                   [str(v)[:1500] for v in a if v not in b], [str(v)[:1500] for v in b if v not in a])
            raise

    def control(self, before, ops):
        """The states of a node that never crashed: after ops and a clean restart, and after the next block."""
        self.restore(before)
        self.start()
        self.apply(ops)
        self.stop_node(1)
        self.start()
        first = self.settled_state()
        self.nodes[1].submitblock(ops.next_block)
        second = self.settled_state()
        self.stop_node(1)
        return first, second

    def settled_state(self):
        last = [None]

        def settled():
            state = self.state(self.nodes[1])
            same = state == last[0]
            last[0] = state
            return same
        wait_until(settled, timeout=60, sleep=0.5)
        return last[0]

    def check_recovery(self, label, control, ops, extra=(), log=("Replaying blocks",)):
        with self.nodes[1].assert_debug_log(list(log)):
            self.start(extra)
        self.check_state(control[0])
        self.nodes[1].submitblock(ops.next_block)
        self.check_state(control[1])
        self.stop_node(1)
        self.log.info("  recovered: %s", label)

    # --- building blocks on node 0

    def raw(self, hashes):
        return [self.nodes[0].getblock(h, 0) for h in hashes]

    def chain_from(self, height):
        node = self.nodes[0]
        return [node.getblockhash(h) for h in range(height, node.getblockcount() + 1)]

    def mine(self, count=1):
        self.bump_mocktime(1)
        return self.nodes[0].generate(count)

    def register(self, outpoint):
        node = self.nodes[0]
        bls = node.bls("generate")
        owner = node.getnewaddress()
        return node.protx("register", outpoint["txid"], outpoint["vout"], "127.0.0.1:%d" % self.next_port(), owner, bls["public"],
                          owner, 0, node.getnewaddress(), self.fee_address, True), bls["secret"], owner

    def pay(self, count):
        for _ in range(count):
            self.nodes[0].sendtoaddress(self.nodes[0].getnewaddress(), 1)

    def spork(self, name, value):
        self.bump_mocktime(1)
        self.nodes[0].sporkupdate(name, value)
        wait_until(lambda: all(node.spork("show")[name] == value for node in self.online()), timeout=30)

    def next_port(self):
        self.port = getattr(self, "port", 21000) + 1
        return self.port

    def fund_collaterals(self, count):
        node = self.nodes[0]
        outputs = {node.getnewaddress(): 1000 for _ in range(count)}
        self.fee_address = node.getnewaddress()
        outputs[self.fee_address] = 100
        txid = node.sendmany("", outputs)
        self.mine()
        coins = [{"txid": txid, "vout": o["n"]} for o in node.getrawtransaction(txid, 1)["vout"] if o["value"] == 1000]
        assert_equal(len(coins), count)
        node.lockunspent(False, coins)
        return coins

    def feed_first(self, height, snapshot):
        """Give node 1 a clean datadir with the chain up to height."""
        for name in DATA:
            shutil.rmtree(self.data(name), ignore_errors=True)
        self.start()
        for block in self.raw(self.nodes[0].getblockhash(h) for h in range(1, height + 1)):
            self.nodes[1].submitblock(block)
        assert_equal(self.nodes[1].getblockcount(), height)
        self.stop_node(1)
        self.save(snapshot)

    # --- the test

    def run_test(self):
        node = self.nodes[0]
        self.addresses, self.spends, self.times = set(), set(), set()
        self.spork("SPORK_19_CHAINLOCKS_ENABLED", OFF)  # node 0 has to reorg
        self.spork("SPORK_17_QUORUM_DKG_ENABLED", ON)
        self.collaterals = self.fund_collaterals(4)
        node.smsgregistername("Oslo")
        self.mine()
        self.sync_all()
        self.stop_node(1)

        self.test_quorum_commitment()

    def test_quorum_commitment(self):
        node = self.nodes[0]
        self.log.info("Branch A: a real quorum commitment, a registration, a key update, a name and payments")
        # mine_quorum() only looks at node 0 and the masternodes
        quorum = self.mine_quorum()
        mined = node.getblock(node.quorum("info", 100, quorum)["minedBlock"])["height"]
        base = mined - 3
        protx, _, owner = self.register(self.collaterals[0])
        node.smsgregistername("Bergen")
        update_fee_address = node.getnewaddress()
        node.sendtoaddress(update_fee_address, 1)
        self.mine()
        node.protx("update_registrar", protx, node.bls("generate")["public"], owner, node.getnewaddress(), update_fee_address)
        self.pay(20)
        self.mine(2)
        hashes = self.chain_from(base + 1)
        self.learn(self.chain_from(base - 20))
        blocks = self.raw(hashes)
        ops = Ops(blocks[:-1], blocks[-1])

        self.feed_first(base, "base")
        control = self.control("base", ops)
        # The comparison must not be between empty answers
        state = control[0]
        assert quorum in state["quorums"]
        assert_equal(len(state["masternodes"]), 4)
        for name in ("oslo", "bergen"):
            assert name in state["names"]
        assert "Bergen" in state["rooms"]
        for key in ("address deltas", "address utxos", "spent", "timestamps"):
            assert len(state[key]) > 20

        self.log.info("Crash while writing coins, no reorg, with a quorum commitment to replay")
        self.crash("base", ops)
        commitment = ["Rolling forward %s" % node.getblockhash(mined)]
        self.check_recovery("quorum commitment", control, ops, log=commitment)


if __name__ == '__main__':
    ReplayBlocksTest().main()
