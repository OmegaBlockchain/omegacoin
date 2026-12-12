#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Kill switch scenarios on a small regtest network.

Nodes (regtest, message-signed sporks, the framework's spork key):
  0  signer (-sporkkey), obeys kills
  1  obeys kills
  2  ignores every network kill (-killswitch=0): a miner that does not obey
  3  started late: IBD across the engage/release period, then -reindex
  4  optional: a pre-kill switch omegad, from $KILLSWITCH_PREVIOUS_OMEGAD (mixed versions)

Checks:
- propagation of an engagement and a release, timed;
- partial propagation (a node without the kill, or ignoring it) mines a transaction the
  others refuse: no split, no ban, no disconnect;
- reorg across the engagement boundary on an obeying and a non-obeying node;
- restart while engaged: the kill is enforced before any peer connects;
- IBD and -reindex after the period: same tip and UTXO set hash everywhere;
- mixed versions: the kill spork crosses a pre-kill switch node, no penalties;
- SMSG_LOCAL.destructive covers smsgoutbox "clear" and smsg {"delete": true},
  with positional and named parameters; reading stays available;
- sporkupdate without a signing key fails with an error, not null;
- a mempool kill engaged after admission: the 30 s task removes what is already in
  the mempool, also after a lift, an admission and a new engagement.
"""

import os
import time

from test_framework.address import keyhash_to_p2pkh
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until

RPC_MISC_ERROR = -1

SPORK_KEY = "cVuxJ3pPqrG2Dc5qnue5sjcf7SqjtnsPonus5f4S4tkmSCipvXG4"
BIG_TX_BIT = 1  # MEMPOOL_SCRIPT.big_tx
KILL_BIG_TX_1H = (1 << 48) | (1 << BIG_TX_BIT)


class KillSwitchScenariosTest(BitcoinTestFramework):
    def set_test_params(self):
        self.previous = os.getenv("KILLSWITCH_PREVIOUS_OMEGAD")
        self.num_nodes = 5 if self.previous else 4
        self.setup_clean_chain = True
        self.extra_args = [
            ["-sporkkey=" + SPORK_KEY, "-killswitchforce=SMSG_LOCAL.destructive"],
            [],
            ["-killswitch=0"],
            [],
        ]
        if self.previous:
            self.extra_args.append([])

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_nodes(self):
        binaries = [self.options.bitcoind] * 4 + ([self.previous] if self.previous else [])
        self.add_nodes(self.num_nodes, self.extra_args, binary=binaries)
        for i in [0, 1, 2] + ([4] if self.previous else []):
            self.start_node(i)

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(0, 1)
        self.connect_nodes(1, 2)
        self.connect_nodes(2, 0)

    def mask(self, node, group):
        return int(node.getkillswitch()["groups"][group]["network_mask"], 16)

    def has_signed(self, node, group):
        return len(node.getkillswitch()["groups"][group]["signers"]) > 0

    def spork_value(self, node, group):
        s = node.getkillswitch()["groups"][group]["signers"]
        return s[0]["value"] if s else None

    @staticmethod
    def tx_bytes(node):
        return sum(p["bytesrecv_per_msg"].get("tx", 0) for p in node.getpeerinfo())

    def big_tx(self, node):
        """A ~102 kB standard transaction (3000 P2PKH outputs) from node's wallet, signed, not sent."""
        outs = {}
        for i in range(3000):
            outs[keyhash_to_p2pkh(i.to_bytes(4, "big") + bytes(16))] = 0.001
        raw = node.createrawtransaction([], outs)
        funded = node.fundrawtransaction(raw)["hex"]
        signed = node.signrawtransactionwithwallet(funded)
        assert signed["complete"]
        assert len(signed["hex"]) // 2 > 100000
        return signed["hex"]

    def utxo_hashes(self, nodes):
        return [(n.getbestblockhash(), n.gettxoutsetinfo()["hash_serialized_2"]) for n in nodes]

    def run_test(self):
        n0, n1, n2 = self.nodes[0], self.nodes[1], self.nodes[2]
        live = [n0, n1, n2] + ([self.nodes[4]] if self.previous else [])
        if self.previous:
            # The older node sits between node 0 and node 1 only through itself for part of the test.
            self.connect_nodes(4, 0)
            self.connect_nodes(4, 1)

        self.log.info("Mine coins on node 2")
        for n in (n0, n1, n2):
            n.createwallet(wallet_name="")
        n2.generatetoaddress(120, n2.getnewaddress())
        self.sync_blocks(live)

        self.log.info("Engage MEMPOOL_SCRIPT.big_tx (1 h) and time its propagation")
        t0 = time.time()
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", KILL_BIG_TX_1H), "success")
        wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 1 << BIG_TX_BIT, timeout=60)
        wait_until(lambda: self.has_signed(n2, "MEMPOOL_SCRIPT"), timeout=60)
        self.log.info("engagement reached nodes 1 and 2 in %.2f s", time.time() - t0)
        assert_equal(self.mask(n2, "MEMPOOL_SCRIPT"), 0)  # -killswitch=0

        if self.previous:
            self.log.info("Mixed versions: the kill crosses an older node; no penalties")
            older = self.nodes[4]
            sporks_older = older.spork("show")
            # The older node knows nothing of the kill IDs but stores and relays the message.
            self.disconnect_nodes(0, 1)
            self.disconnect_nodes(2, 0)
            self.disconnect_nodes(1, 2)
            assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", 0), "success")
            wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 0, timeout=60)
            assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", KILL_BIG_TX_1H), "success")
            wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 1 << BIG_TX_BIT, timeout=60)
            for p in older.getpeerinfo():
                assert_equal(p["banscore"], 0)
            for n in (n0, n1):
                for p in n.getpeerinfo():
                    assert_equal(p["banscore"], 0)
            self.log.info("older node spork show unchanged by kill sporks: %s", sporks_older == older.spork("show"))
            self.connect_nodes(0, 1)
            self.connect_nodes(1, 2)
            self.connect_nodes(2, 0)

        self.log.info("Partial propagation: node 2 (ignoring) accepts and mines what node 1 refuses")
        tx_hex = self.big_tx(n2)
        res = n1.testmempoolaccept([tx_hex])[0]
        assert not res["allowed"]
        assert res["reject-reason"].endswith("killswitch-MEMPOOL_SCRIPT.big_tx"), res
        tx_bytes_before = self.tx_bytes(n1)
        txid = n2.sendrawtransaction(tx_hex)
        for _ in range(60):  # transaction relay is timed on mocktime
            if self.tx_bytes(n1) > tx_bytes_before:
                break
            self.bump_mocktime(5, nodes=live)
            time.sleep(0.5)
        assert self.tx_bytes(n1) > tx_bytes_before, "node 1 never received the transaction"
        time.sleep(1)
        assert txid not in n1.getrawmempool()
        assert txid not in n0.getrawmempool()
        peers_before = [len(n.getpeerinfo()) for n in live]
        blk = n2.generate(1)[0]
        self.sync_blocks(live)
        assert txid in n1.getblock(blk)["tx"]
        assert_equal(len(set(n.getbestblockhash() for n in live)), 1)
        assert_equal([len(n.getpeerinfo()) for n in live], peers_before)
        for n in live:
            for p in n.getpeerinfo():
                assert_equal(p["banscore"], 0)

        self.log.info("Reorg across the engagement boundary")
        n1.invalidateblock(blk)
        assert txid not in n1.getrawmempool()  # refused again on the way back
        n1.reconsiderblock(blk)
        assert_equal(n1.getbestblockhash(), blk)
        n2.invalidateblock(blk)
        assert txid in n2.getrawmempool()  # the ignoring node keeps it
        n2.reconsiderblock(blk)
        assert_equal(n2.getbestblockhash(), blk)
        self.sync_blocks(live)

        self.log.info("Restart while engaged: enforced before any peer connects")
        self.restart_node(1)
        assert_equal(len(n1.getpeerinfo()), 0)
        assert_equal(self.mask(n1, "MEMPOOL_SCRIPT"), 1 << BIG_TX_BIT)
        assert not n1.testmempoolaccept([self.big_tx(n2)])[0]["allowed"]
        self.connect_nodes(1, 0)
        self.connect_nodes(1, 2)

        self.log.info("Release and time it; the feature works again without a restart")
        t0 = time.time()
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", 0), "success")
        wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 0, timeout=60)
        self.log.info("release reached node 1 in %.2f s", time.time() - t0)
        tx2 = self.big_tx(n2)
        assert n1.testmempoolaccept([tx2])[0]["allowed"]
        txid2 = n1.sendrawtransaction(tx2)
        self.sync_mempools([n0, n1, n2])
        assert txid2 in n0.getrawmempool()
        n1.generate(1)
        self.sync_blocks(live)

        self.log.info("IBD after the engage/release period and -reindex: same tip and UTXO set")
        self.start_node(3)
        self.connect_nodes(3, 0)
        self.connect_nodes(3, 2)
        self.sync_blocks(live + [self.nodes[3]])
        ref = self.utxo_hashes([n0, n1, n2, self.nodes[3]])
        assert_equal(len(set(ref)), 1)
        self.restart_node(1, extra_args=["-reindex"])
        wait_until(lambda: n1.getblockcount() == n0.getblockcount(), timeout=120)
        assert_equal(self.utxo_hashes([n1])[0], ref[0])
        self.log.info("tip %s utxo %s identical on every node", ref[0][0], ref[0][1])

        self.log.info("SMSG_LOCAL.destructive: deleting is refused in every parameter form, reading is not")
        a, b = n0.getnewaddress(), n0.getnewaddress()
        n0.smsgimportprivkey(n0.dumpprivkey(a))
        n0.smsgimportprivkey(n0.dumpprivkey(b))
        n0.smsgaddaddress(b, n0.getaddressinfo(b)["pubkey"])
        n0.smsgsend(a, b, "kill switch scenario")
        box = n0.smsgoutbox("all")
        assert_equal(len(box["messages"]), 1)
        msgid = box["messages"][0]["msgid"]
        refused = "disabled by network kill switch: SMSG_LOCAL.destructive"
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsgpurge, "00" * 28)
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsgoutbox, "clear")
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsgoutbox, mode="clear")
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsginbox, mode="clear")
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsg, msgid, {"delete": True})
        assert_raises_rpc_error(RPC_MISC_ERROR, refused, n0.smsg, msgid=msgid, options={"delete": True})
        assert_equal(len(n0.smsgoutbox(mode="all")["messages"]), 1)
        assert_equal(n0.smsg(msgid=msgid)["msgid"], msgid)

        self.log.info("sporkupdate without -sporkkey fails with the reason")
        assert_raises_rpc_error(RPC_MISC_ERROR, "-sporkkey", n1.sporkupdate, "SPORK_OMEGA_KILL_TROLLBOX", 0)

        self.log.info("Mempool kill engaged after admission: the 30 s task removes the transaction")
        running = live + [self.nodes[3]]
        self.connect_nodes(1, 0)  # node 1 has had no peers since its -reindex restart
        self.connect_nodes(1, 2)
        self.bump_mocktime(61, nodes=running)  # spork update pacing
        txid3 = n1.sendrawtransaction(self.big_tx(n2))
        assert txid3 in n1.getrawmempool()
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", KILL_BIG_TX_1H), "success")
        wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 1 << BIG_TX_BIT, timeout=60)
        n1.mockscheduler(31)
        wait_until(lambda: txid3 not in n1.getrawmempool(), timeout=30)

        self.log.info("Lift, admit, engage again: the transaction admitted while lifted is removed")
        # Same killed bit as at the last walk: only the recorded lift makes the task walk.
        self.bump_mocktime(61, nodes=running)
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", 0), "success")
        wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 0, timeout=60)
        txid4 = n1.sendrawtransaction(self.big_tx(n2))
        assert txid4 in n1.getrawmempool()
        self.bump_mocktime(61, nodes=running)
        assert_equal(n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", KILL_BIG_TX_1H), "success")
        wait_until(lambda: self.mask(n1, "MEMPOOL_SCRIPT") == 1 << BIG_TX_BIT, timeout=60)
        n1.mockscheduler(31)
        wait_until(lambda: txid4 not in n1.getrawmempool(), timeout=30)
        assert_raises_rpc_error(-26, "killswitch-MEMPOOL_SCRIPT.big_tx", n1.sendrawtransaction, self.big_tx(n2))


if __name__ == '__main__':
    KillSwitchScenariosTest().main()
