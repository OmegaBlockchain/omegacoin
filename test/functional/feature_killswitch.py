#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Network kill switch (SPORK_KILLSWITCH_PLAN.md).

Two equal spork keys, -minsporkkeys=2:
- a kill signed by either key reaches every node and applies;
- masks of both keys are ORed; one key signing 0 does not lift the other's kill;
- invalid values are refused by sporkupdate;
- kills expire; the state survives a restart (sporks.dat);
- killed RPCs fail with RPC_MISC_ERROR, nothing else is affected;
- a killed mempool class is refused without banning or disconnecting anyone;
- local overrides; an unknown override name aborts startup;
- a consensus spork signed by one key is not active, by both it is.
"""

import copy
import json
import os
import struct
import subprocess
import sys
import time

from test_framework.messages import ser_string
from test_framework import mininode
from test_framework.mininode import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, set_node_times, wait_until
from test_framework.test_node import ErrorMatch

# From feature_multikeysporks.py
KEY_A = "931wyuRNVYvhg18Uu9bky5Qg1z4QbxaJ7fefNBzjBPiLRqcd33F"
ADDR_A = "yNsMZhEhYqv14TgdYb1NS2UmNZjE8FSJxa"
KEY_B = "91vbXGMSWKGHom62986XtL1q2mQDA12ngcuUNNe5NfMSj44j7g3"
ADDR_B = "yfLSXFfipnkgYioD6L8aUNyfRgEBuJv48h"
# -acceptnonstdtxn: the test transactions are non-standard (huge OP_RETURN); standardness is
# checked before the kill switch, so without it they would be refused as "scriptpubkey".
SPORK_ARGS = ["-sporkaddr=" + ADDR_A, "-sporkaddr=" + ADDR_B, "-minsporkkeys=2", "-acceptnonstdtxn=1"]

MASK_BITS = 48
RPC_MISC_ERROR = -1

VERIFY_PY = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "contrib", "killswitch", "verify.py"))


def verify_externally(ks_json, keys):
    """Run the light-client reference verifier (contrib/killswitch/verify.py) on getkillswitch output."""
    # The node may run on mock time: pass its clock explicitly (verify.py defaults to the local clock).
    p = subprocess.run([sys.executable, "-I", VERIFY_PY, "--keys", ",".join(keys), "--now", str(ks_json["adjusted_time"]), "-"],
                       input=json.dumps(ks_json), capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


class msg_filterload:
    """BIP37 filterload (not in this test framework)."""
    __slots__ = ("data", "nHashFuncs", "nTweak", "nFlags")
    command = b"filterload"

    def __init__(self, data=b"\xff" * 64, nHashFuncs=1, nTweak=0, nFlags=0):
        # All bits set: the filter matches every transaction.
        self.data, self.nHashFuncs, self.nTweak, self.nFlags = data, nHashFuncs, nTweak, nFlags

    def serialize(self):
        return ser_string(self.data) + struct.pack("<IIB", self.nHashFuncs, self.nTweak, self.nFlags)

    def __repr__(self):
        return "msg_filterload()"


class FilterPeer(P2PInterface):
    """Records transaction announcements; never asks for the data."""
    def __init__(self):
        super().__init__()
        self.tx_invs = set()

    def on_inv(self, message):
        for i in message.inv:
            if i.type == 1:  # MSG_TX
                self.tx_invs.add(i.hash)

    def peer_connect(self, *args, **kwargs):
        # The framework's MY_VERSION (70228) is below this network's minimum.
        create_conn = super().peer_connect(*args, **kwargs)
        self.on_connection_send_msg.nVersion = 70236
        return create_conn


def kill_value(bits, ttl=168):
    mask = 0
    for b in bits:
        mask |= 1 << b
    return (ttl << MASK_BITS) | mask


class KillSwitchTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.extra_args = [
            SPORK_ARGS + ["-sporkkey=" + KEY_A],
            SPORK_ARGS + ["-sporkkey=" + KEY_B],
            SPORK_ARGS,
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def group(self, node, name):
        return node.getkillswitch()["groups"][name]

    def killed(self, node, name, bit_name):
        for b in self.group(node, name)["bits"]:
            if b["name"] == bit_name:
                return b["killed"]
        raise AssertionError("no bit %s.%s" % (name, bit_name))

    def wait_killed(self, name, bit_name, state, nodes=None):
        for node in nodes or self.nodes:
            wait_until(lambda: self.killed(node, name, bit_name) == state, timeout=30)

    def run_test(self):
        n0, n1, n2 = self.nodes

        self.log.info("Nothing killed at start")
        for node in self.nodes:
            ks = node.getkillswitch()
            assert ks["enabled"]
            assert_equal(len(ks["groups"]), 12)
            for g in ks["groups"].values():
                assert_equal(g["effective_mask"], "000000000000")
            # kill sporks are reported by getkillswitch only
            assert "SPORK_OMEGA_KILL_SMSG_NET" not in node.spork("show")

        self.log.info("sporkupdate refuses invalid kill values")
        for bad in [1, (169 << MASK_BITS) | 1, 168 << MASK_BITS, (1 << 56) | kill_value([0]), -1, 4070908800]:
            assert_raises_rpc_error(-8, "Invalid kill switch value", n0.sporkupdate, "SPORK_OMEGA_KILL_TROLLBOX", bad)

        self.log.info("Key A kills TROLLBOX.list: every node refuses trollboxlist")
        n0.sporkupdate("SPORK_OMEGA_KILL_TROLLBOX", kill_value([3]))
        self.wait_killed("TROLLBOX", "list", True)
        for node in self.nodes:
            assert_raises_rpc_error(RPC_MISC_ERROR, "disabled by network kill switch: TROLLBOX.list", node.trollboxlist)
            assert "TROLLBOX.list" in node.getnetworkinfo()["warnings"]
        assert not self.killed(n2, "TROLLBOX", "send")

        self.log.info("Key B kills TROLLBOX.send: masks are ORed")
        n1.sporkupdate("SPORK_OMEGA_KILL_TROLLBOX", kill_value([1], ttl=1))
        self.wait_killed("TROLLBOX", "send", True)
        assert self.killed(n2, "TROLLBOX", "list")
        signers = self.group(n2, "TROLLBOX")["signers"]
        assert_equal(sorted(s["signer"] for s in signers), sorted([ADDR_A, ADDR_B]))

        self.log.info("Every signer entry carries a proof a client can verify without trusting the node")
        ks = n2.getkillswitch()
        assert_equal(ks["signing"], {"network": "regtest", "scheme": "message", "message_magic": "DarkCoin Signed Message:\n"})
        for s in ks["groups"]["TROLLBOX"]["signers"]:
            proof = s["proof"]
            assert_equal(proof["message"], "%d%d%d" % (10102, s["value"], s["time_signed"]))
            assert_equal(len(proof["sighash"]), 64)
            assert_equal(len(proof["signature"]), 88)  # base64 of 65 bytes
        for node in self.nodes:
            rc, out = verify_externally(node.getkillswitch(), [ADDR_A, ADDR_B])
            assert_equal(rc, 0)
            assert "TROLLBOX" in out

        self.log.info("Key A signs 0: lifts its own kill only")
        self.bump_mocktime(1)
        n0.sporkupdate("SPORK_OMEGA_KILL_TROLLBOX", 0)
        self.wait_killed("TROLLBOX", "list", False)
        assert self.killed(n2, "TROLLBOX", "send")

        self.log.info("Key B's 1 h kill expires without a new spork")
        self.bump_mocktime(3600 + 10)
        self.wait_killed("TROLLBOX", "send", False)

        self.log.info("Kill and lift signed in the same second: the lift reaches every node")
        # Mocktime is frozen, so both are signed at the same adjusted time. The
        # lift must be stamped after the kill or peers drop it as already seen.
        n0.sporkupdate("SPORK_OMEGA_KILL_ROOMS", kill_value([5]))
        self.wait_killed("ROOMS", "create", True)
        n0.sporkupdate("SPORK_OMEGA_KILL_ROOMS", 0)
        self.wait_killed("ROOMS", "create", False)
        times = [s["time_signed"] for s in self.group(n2, "ROOMS")["signers"] if s["signer"] == ADDR_A]
        assert_equal(times, [self.mocktime + 1])

        self.log.info("SMSG_LOCAL.read: stored messages cannot be read through RPC")
        n0.sporkupdate("SPORK_OMEGA_KILL_SMSG_LOCAL", kill_value([13]))
        self.wait_killed("SMSG_LOCAL", "read", True)
        for rpc in ("smsginbox", "smsgoutbox", "smsgview"):
            assert_raises_rpc_error(RPC_MISC_ERROR, "disabled by network kill switch: SMSG_LOCAL.read", getattr(n2, rpc))
        self.bump_mocktime(1)
        n0.sporkupdate("SPORK_OMEGA_KILL_SMSG_LOCAL", 0)
        self.wait_killed("SMSG_LOCAL", "read", False)

        self.log.info("Expiry clears the warning even for a bit no daemon hook reads (APP)")
        n0.sporkupdate("SPORK_OMEGA_KILL_APP", kill_value([4], ttl=1))
        wait_until(lambda: "APP.dm_send" in n2.getnetworkinfo()["warnings"], timeout=30)
        self.bump_mocktime(3600 + 10)
        # Only the 30 s scheduler task can notice: getnetworkinfo does not refresh.
        wait_until(lambda: "APP.dm_send" not in n2.getnetworkinfo()["warnings"], timeout=90)

        self.log.info("Bloom kill: a filter loaded before the kill is no longer evaluated")
        # The node greets new peers with SMSG messages the framework does not know: ignore them.
        for cmd in (b"smsgPing", b"smsgPong", b"smsgInv", b"smsgShow", b"smsgHave", b"smsgWant",
                    b"smsgMsg", b"smsgMatch", b"smsgDisabled", b"smsgIgnore"):
            mininode.MESSAGEMAP.setdefault(cmd, None)
        peer = n2.add_p2p_connection(FilterPeer())
        peer.send_message(msg_filterload())
        peer.sync_with_ping()

        def announced(txid):
            # Inv trickling runs on (mock) time: move it on while waiting.
            self.bump_mocktime(1)
            return int(txid, 16) in peer.tx_invs

        txid = n2.sendtoaddress(n0.getnewaddress(), 1)
        wait_until(lambda: announced(txid), timeout=60)  # control: the filter matches everything
        self.bump_mocktime(1)
        n0.sporkupdate("SPORK_OMEGA_KILL_P2P_SERVICES", kill_value([0]))
        self.wait_killed("P2P_SERVICES", "bloom", True)
        txid = n2.sendtoaddress(n0.getnewaddress(), 1)
        self.sync_mempools()  # ordinary peers still get it
        for _ in range(10):  # several inv rounds
            self.bump_mocktime(5)
            time.sleep(0.5)
            peer.sync_with_ping()
        assert not announced(txid)
        assert peer.is_connected
        self.bump_mocktime(1)
        n0.sporkupdate("SPORK_OMEGA_KILL_P2P_SERVICES", 0)
        self.wait_killed("P2P_SERVICES", "bloom", False)
        txid = n2.sendtoaddress(n0.getnewaddress(), 1)
        wait_until(lambda: announced(txid), timeout=60)
        n2.disconnect_p2ps()
        n2.generate(1)
        self.sync_blocks()

        self.log.info("Mempool kill: big transactions refused, no ban, no disconnect")
        n0.sporkupdate("SPORK_OMEGA_KILL_MEMPOOL_SCRIPT", kill_value([1]))
        self.wait_killed("MEMPOOL_SCRIPT", "big_tx", True)
        raw = n2.createrawtransaction([], [{"data": "42" * 100500}])
        funded = n2.fundrawtransaction(raw)["hex"]
        signed = n2.signrawtransactionwithwallet(funded)["hex"]
        assert_raises_rpc_error(-26, "killswitch-MEMPOOL_SCRIPT.big_tx", n2.sendrawtransaction, signed)
        # small transactions still work, and blocks are still produced
        txid = n2.sendtoaddress(n0.getnewaddress(), 1)
        self.sync_mempools()
        n2.generate(1)
        self.sync_blocks()
        assert txid not in n0.getrawmempool()

        self.log.info("Wallet freeze needs both keys: one key alone changes nothing")
        n1.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", kill_value([0]))
        wait_until(lambda: len(self.group(n2, "WALLET_RPC")["signers"]) == 1, timeout=30)
        assert not self.killed(n2, "WALLET_RPC", "send")
        bits = {b["name"]: b for b in self.group(n2, "WALLET_RPC")["bits"]}
        assert_equal(bits["send"]["min_keys"], 2)
        n2.sendtoaddress(n0.getnewaddress(), 1)

        self.log.info("Wallet kill by both keys: sendtoaddress refused on every node")
        n0.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", kill_value([0]))
        self.wait_killed("WALLET_RPC", "send", True)
        assert_raises_rpc_error(RPC_MISC_ERROR, "disabled by network kill switch: WALLET_RPC.send", n2.sendtoaddress, n0.getnewaddress(), 1)

        self.log.info("Verifier: the freeze checks out; a node cannot fake it with one proof or a forged one")
        ks = n2.getkillswitch()
        assert_equal(verify_externally(ks, [ADDR_A, ADDR_B])[0], 0)
        one = copy.deepcopy(ks)
        one["groups"]["WALLET_RPC"]["signers"] = one["groups"]["WALLET_RPC"]["signers"][:1]
        rc, out = verify_externally(one, [ADDR_A, ADDR_B])
        assert_equal(rc, 2)
        assert "WALLET_RPC" in out and "MISMATCH" in out
        forged = copy.deepcopy(ks)
        raw = bytearray.fromhex(forged["groups"]["WALLET_RPC"]["signers"][0]["proof"]["raw"])
        raw[4] ^= 0x02  # value: kill sendraw too
        forged["groups"]["WALLET_RPC"]["signers"][0]["proof"]["raw"] = raw.hex()
        rc, out = verify_externally(forged, [ADDR_A, ADDR_B])
        assert_equal(rc, 2)
        assert "REJECTED" in out
        # Pinning only key B: key A's messages are rejected, the freeze does not verify.
        assert_equal(verify_externally(ks, [ADDR_B])[0], 2)
        # never-disable RPCs keep working
        n2.getblockcount()
        n2.getnetworkinfo()
        n2.getkillswitch()

        self.log.info("Kill state survives a restart")
        self.restart_node(2, extra_args=SPORK_ARGS)
        set_node_times([self.nodes[2]], self.mocktime)
        assert self.killed(self.nodes[2], "WALLET_RPC", "send")
        assert self.killed(self.nodes[2], "MEMPOOL_SCRIPT", "big_tx")
        self.connect_nodes(2, 0)
        self.connect_nodes(2, 1)

        self.log.info("Local overrides")
        self.restart_node(2, extra_args=SPORK_ARGS + ["-killswitchignore=WALLET_RPC.send", "-killswitchforce=QT.mn_wizard"])
        set_node_times([self.nodes[2]], self.mocktime)
        n2 = self.nodes[2]
        assert not self.killed(n2, "WALLET_RPC", "send")
        bits = {b["name"]: b for b in self.group(n2, "WALLET_RPC")["bits"]}
        assert_equal(bits["send"]["source"], "ignored")
        bits = {b["name"]: b for b in self.group(n2, "QT")["bits"]}
        assert_equal(bits["mn_wizard"]["source"], "forced")
        n2.sendtoaddress(n0.getnewaddress(), 1)
        self.restart_node(2, extra_args=SPORK_ARGS + ["-killswitch=0"])
        set_node_times([self.nodes[2]], self.mocktime)
        assert not self.killed(self.nodes[2], "MEMPOOL_SCRIPT", "big_tx")
        assert_equal(self.nodes[2].getkillswitch()["enabled"], False)

        self.log.info("Unknown override names abort startup")
        self.stop_node(2)
        self.nodes[2].assert_start_raises_init_error(SPORK_ARGS + ["-killswitchforce=SMSG_NET.nosuch"],
                                                     "Error: Unknown kill switch bit 'SMSG_NET.nosuch' in -killswitchforce",
                                                     match=ErrorMatch.PARTIAL_REGEX)
        self.nodes[2].assert_start_raises_init_error(SPORK_ARGS + ["-killswitchignore=NOSUCH.bit"],
                                                     "Error: Unknown kill switch bit 'NOSUCH.bit' in -killswitchignore",
                                                     match=ErrorMatch.PARTIAL_REGEX)
        self.start_node(2, extra_args=SPORK_ARGS)
        set_node_times([self.nodes[2]], self.mocktime)
        self.connect_nodes(2, 0)
        self.connect_nodes(2, 1)

        self.log.info("Consensus sporks need both keys")
        self.bump_mocktime(1)
        n0.sporkupdate("SPORK_2_INSTANTSEND_ENABLED", 0)
        for _ in range(5):
            self.bump_mocktime(1)
        assert_equal(self.nodes[2].spork("show")["SPORK_2_INSTANTSEND_ENABLED"], 4070908800)
        n1.sporkupdate("SPORK_2_INSTANTSEND_ENABLED", 0)
        for node in self.nodes:
            wait_until(lambda: node.spork("show")["SPORK_2_INSTANTSEND_ENABLED"] == 0, timeout=30)

        self.log.info("Lift everything; nobody was banned or disconnected by a kill")
        for node in (n0, n1):
            for g in ("MEMPOOL_SCRIPT", "WALLET_RPC"):
                node.sporkupdate("SPORK_OMEGA_KILL_" + g, 0)
        self.wait_killed("WALLET_RPC", "send", False)
        self.wait_killed("MEMPOOL_SCRIPT", "big_tx", False)
        for node in self.nodes:
            for p in node.getpeerinfo():
                assert_equal(p.get("banscore", 0), 0)
            assert_equal(node.listbanned(), [])
            assert len(node.getpeerinfo()) > 0


if __name__ == '__main__':
    KillSwitchTest().main()
