#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Kill switch stress: toggle kill sporks rapidly while mining and sending.

Meant for the --enable-debug (DEBUG_LOCKORDER) and TSan builds: several RPC
threads run at once against three nodes while the signer flips MEMPOOL_SPECIAL,
MEMPOOL_SCRIPT, P2P_SERVICES, SMSG_NET and WALLET_RPC on and off, and the
scheduler (mockscheduler) runs the 30 s kill switch task (pending sporks, expiry,
mempool eviction). Pass: no node crashes or deadlocks (every thread finishes),
every node ends on one tip with the same UTXO set, and after a final lift every
node reports an empty mask and accepts a wallet send again.
"""

import threading
import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.authproxy import JSONRPCException
from test_framework.util import assert_equal, get_rpc_proxy

SPORK_KEY = "cVuxJ3pPqrG2Dc5qnue5sjcf7SqjtnsPonus5f4S4tkmSCipvXG4"
GROUPS = [
    "SPORK_OMEGA_KILL_MEMPOOL_SPECIAL",
    "SPORK_OMEGA_KILL_MEMPOOL_SCRIPT",
    "SPORK_OMEGA_KILL_P2P_SERVICES",
    "SPORK_OMEGA_KILL_SMSG_NET",
    "SPORK_OMEGA_KILL_WALLET_RPC",
]
ALL_BITS_1H = (1 << 48) | 0xFFFF  # every defined low bit; unknown bits are ignored
DURATION = 45


class KillSwitchStressTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        self.extra_args = [["-sporkkey=" + SPORK_KEY], [], []]
        self.rpc_timeout = 240

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def proxy(self, i):
        return get_rpc_proxy(self.nodes[i].url, i, timeout=240)

    def run_test(self):
        self.nodes[1].generate(110)
        self.sync_all()
        for _ in range(3):
            self.nodes[1].sendtoaddress(self.nodes[2].getnewaddress(), 50)
        self.nodes[1].generate(1)
        self.sync_all()

        stop = threading.Event()
        errors = []
        counts = {"sign_refused": 0, "toggles": 0, "sends": 0, "blocks": 0, "refused": 0}

        def toggler():
            rpc = self.proxy(0)
            on = True
            while not stop.is_set():
                for g in GROUPS:
                    try:
                        result = rpc.sporkupdate(g, ALL_BITS_1H if on else 0)
                        if result == "success":
                            counts["toggles"] += 1
                        else:
                            errors.append("toggle %s: unexpected result %r" % (g, result))
                    except JSONRPCException as e:
                        if "ahead" in e.error["message"]:  # signing more than 10 min ahead is refused by design
                            counts["sign_refused"] += 1
                        else:
                            errors.append("toggle %s: %s" % (g, e.error))
                on = not on

        def sender(i):
            rpc = self.proxy(i)
            while not stop.is_set():
                try:
                    rpc.sendtoaddress(rpc.getnewaddress(), 0.01)
                    counts["sends"] += 1
                except JSONRPCException as e:
                    msg = e.error["message"]
                    if "kill switch" in msg or "Insufficient funds" in msg:
                        counts["refused"] += 1
                    else:
                        errors.append("send %d: %s" % (i, e.error))

        def miner():
            rpc = self.proxy(1)
            addr = rpc.getnewaddress()
            while not stop.is_set():
                try:
                    rpc.generatetoaddress(1, addr)
                    counts["blocks"] += 1
                except JSONRPCException as e:
                    errors.append("mine: %s" % e.error)
                time.sleep(0.2)

        def scheduler():
            rpcs = [self.proxy(i) for i in range(3)]
            while not stop.is_set():
                for r in rpcs:
                    try:
                        r.mockscheduler(31)
                    except JSONRPCException as e:
                        errors.append("mockscheduler: %s" % e.error)
                time.sleep(0.1)

        def reader(i):
            rpc = self.proxy(i)
            while not stop.is_set():
                try:
                    rpc.getkillswitch()
                    rpc.getrawmempool()
                except JSONRPCException as e:
                    errors.append("read %d: %s" % (i, e.error))

        threads = [threading.Thread(target=toggler), threading.Thread(target=miner),
                   threading.Thread(target=scheduler)]
        threads += [threading.Thread(target=sender, args=(i,)) for i in (1, 2)]
        threads += [threading.Thread(target=reader, args=(i,)) for i in range(3)]
        for t in threads:
            t.start()
        time.sleep(DURATION)
        stop.set()
        for t in threads:
            t.join(timeout=300)
            assert not t.is_alive(), "a thread did not finish: deadlock?"
        self.log.info("counts: %s", counts)
        assert not errors, errors[:10]
        assert counts["toggles"] > 0 and counts["blocks"] > 0

        self.log.info("Final lift on every group; every node converges")
        self.bump_mocktime(120)  # pacing: lets each key's held update through
        for _ in range(30):
            for g in GROUPS:
                try:
                    self.nodes[0].sporkupdate(g, 0)
                except JSONRPCException as e:  # refused while the stored message is still > 10 min ahead
                    assert "ahead" in e.error["message"], e.error
            self.bump_mocktime(61)
            for n in self.nodes:
                n.mockscheduler(31)
            if all(int(grp["network_mask"], 16) == 0
                   for n in self.nodes for name, grp in n.getkillswitch()["groups"].items()):
                break
            time.sleep(0.5)
        for n in self.nodes:
            for name, grp in n.getkillswitch()["groups"].items():
                assert_equal((name, int(grp["network_mask"], 16)), (name, 0))
        self.nodes[1].generate(1)
        self.sync_all()
        assert_equal(len(set(n.gettxoutsetinfo()["hash_serialized_2"] for n in self.nodes)), 1)
        txid = self.nodes[1].sendtoaddress(self.nodes[0].getnewaddress(), 1)
        for _ in range(60):  # tx relay trickles on mocktime: advance it while waiting
            if all(txid in n.getrawmempool() for n in self.nodes):
                break
            self.bump_mocktime(5)
            time.sleep(0.5)
        assert all(txid in n.getrawmempool() for n in self.nodes)


if __name__ == '__main__':
    KillSwitchStressTest().main()
