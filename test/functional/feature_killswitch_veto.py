#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Network kill switch with three spork keys (mainnet target layout).

- consensus sporks need 2 of 3 keys;
- a key vetoed by both other keys has no kill effect, until a veto is lifted;
- freeze bits (wallet spending) need two keys;
- vetoes propagate and survive a restart.
"""

import json
import os
import subprocess
import sys

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until

# From feature_multikeysporks.py (regtest only).
KEY_A = "931wyuRNVYvhg18Uu9bky5Qg1z4QbxaJ7fefNBzjBPiLRqcd33F"
ADDR_A = "yNsMZhEhYqv14TgdYb1NS2UmNZjE8FSJxa"
KEY_B = "91vbXGMSWKGHom62986XtL1q2mQDA12ngcuUNNe5NfMSj44j7g3"
ADDR_B = "yfLSXFfipnkgYioD6L8aUNyfRgEBuJv48h"
KEY_C = "92bxUjPT5AhgXuXJwfGGXqhomY2SdQ55MYjXyx9DZNxCABCSsRH"
ADDR_C = "ygcG5S2pQz2U1UAaHvU6EznKZW7yapKMA7"
# Key indices follow -sporkaddr order: A = 0, B = 1, C = 2.
SPORK_ARGS = ["-sporkaddr=" + ADDR_A, "-sporkaddr=" + ADDR_B, "-sporkaddr=" + ADDR_C, "-minsporkkeys=2"]

MASK_BITS = 48
RPC_MISC_ERROR = -1

VERIFY_PY = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "contrib", "killswitch", "verify.py"))


def verify_externally(ks_json, keys):
    """Run the light-client reference verifier (contrib/killswitch/verify.py) on getkillswitch output."""
    # The node may run on mock time: pass its clock explicitly (verify.py defaults to the local clock).
    p = subprocess.run([sys.executable, "-I", VERIFY_PY, "--keys", ",".join(keys), "--now", str(ks_json["adjusted_time"]), "-"],
                       input=json.dumps(ks_json), capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr
RPC_INVALID_PARAMETER = -8


def kill_value(bits, ttl=168):
    mask = 0
    for b in bits:
        mask |= 1 << b
    return (ttl << MASK_BITS) | mask


def veto_value(indices):
    mask = 0
    for i in indices:
        mask |= 1 << i
    return mask


class KillSwitchVetoTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 4
        self.extra_args = [
            SPORK_ARGS + ["-sporkkey=" + KEY_A],
            SPORK_ARGS + ["-sporkkey=" + KEY_B],
            SPORK_ARGS + ["-sporkkey=" + KEY_C],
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

    def wait_killed(self, name, bit_name, state):
        for node in self.nodes:
            wait_until(lambda: self.killed(node, name, bit_name) == state, timeout=30)

    def wait_vetoed(self, index, state):
        for node in self.nodes:
            wait_until(lambda: node.getkillswitch()["keys"][index]["vetoed"] == state, timeout=30)

    def run_test(self):
        a, b, c, obs = self.nodes

        self.log.info("Three keys in configured order, veto active")
        ks = obs.getkillswitch()
        assert ks["veto_active"]
        assert_equal([k["address"] for k in ks["keys"]], [ADDR_A, ADDR_B, ADDR_C])
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "Invalid veto value", a.sporkupdate, "SPORK_OMEGA_KILL_VETO", veto_value([3]))
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "Invalid veto value", a.sporkupdate, "SPORK_OMEGA_KILL_VETO", kill_value([0]))

        self.log.info("Consensus sporks: 2 of 3")
        self.bump_mocktime(1)
        a.sporkupdate("SPORK_2_INSTANTSEND_ENABLED", 0)
        self.bump_mocktime(1)
        assert_equal(obs.spork("show")["SPORK_2_INSTANTSEND_ENABLED"], 4070908800)
        c.sporkupdate("SPORK_2_INSTANTSEND_ENABLED", 0)
        for node in self.nodes:
            wait_until(lambda: node.spork("show")["SPORK_2_INSTANTSEND_ENABLED"] == 0, timeout=30)

        self.log.info("Stolen key C kills TROLLBOX.list everywhere")
        c.sporkupdate("SPORK_OMEGA_KILL_TROLLBOX", kill_value([3]))
        self.wait_killed("TROLLBOX", "list", True)

        self.log.info("One veto is not enough")
        a.sporkupdate("SPORK_OMEGA_KILL_VETO", veto_value([2]))
        wait_until(lambda: len(obs.getkillswitch()["vetoes"]) == 1, timeout=30)
        assert self.killed(obs, "TROLLBOX", "list")

        self.log.info("A and B veto C: C's kill stops applying on every node")
        b.sporkupdate("SPORK_OMEGA_KILL_VETO", veto_value([2]))
        self.wait_vetoed(2, True)
        self.wait_killed("TROLLBOX", "list", False)
        assert "Kill switch spork key vetoed: 2" in obs.getnetworkinfo()["warnings"]
        obs.trollboxlist()
        rc, out = verify_externally(obs.getkillswitch(), [ADDR_A, ADDR_B, ADDR_C])
        assert_equal(rc, 0)
        assert "key 2 vetoed" in out

        self.log.info("C re-signs a kill and lifts its own (empty) veto: still no effect")
        c.sporkupdate("SPORK_OMEGA_KILL_SMSG_NET", kill_value([4]))
        c.sporkupdate("SPORK_OMEGA_KILL_VETO", 0)
        wait_until(lambda: len(self.group(obs, "SMSG_NET")["signers"]) == 1, timeout=30)
        assert not self.killed(obs, "SMSG_NET", "show")
        assert obs.getkillswitch()["keys"][2]["vetoed"]

        self.log.info("Veto survives a restart and has no expiry")
        self.restart_node(3, extra_args=SPORK_ARGS)
        obs = self.nodes[3]
        self.bump_mocktime(8 * 24 * 3600)  # past the 168 h kill ttl: C's kills renewed below
        assert obs.getkillswitch()["keys"][2]["vetoed"]
        self.connect_nodes(3, 0)
        self.connect_nodes(3, 1)
        self.connect_nodes(3, 2)
        c.sporkupdate("SPORK_OMEGA_KILL_TROLLBOX", kill_value([3]))
        wait_until(lambda: any(s["time_signed"] == self.mocktime for s in self.group(obs, "TROLLBOX")["signers"]), timeout=30)
        assert not self.killed(obs, "TROLLBOX", "list")

        self.log.info("Freeze bits need two counted keys")
        c.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", kill_value([0]))
        a.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", kill_value([0]))
        wait_until(lambda: len(self.group(obs, "WALLET_RPC")["signers"]) == 2, timeout=30)
        assert not self.killed(obs, "WALLET_RPC", "send")  # C is vetoed, A alone is not enough
        b.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", kill_value([0]))
        self.wait_killed("WALLET_RPC", "send", True)
        assert_raises_rpc_error(RPC_MISC_ERROR, "disabled by network kill switch: WALLET_RPC.send",
                                obs.sendtoaddress, a.getnewaddress(), 1)
        assert_equal(verify_externally(obs.getkillswitch(), [ADDR_A, ADDR_B, ADDR_C])[0], 0)
        self.bump_mocktime(1)
        a.sporkupdate("SPORK_OMEGA_KILL_WALLET_RPC", 0)
        self.wait_killed("WALLET_RPC", "send", False)

        self.log.info("A lifts its veto: C counts again, its live kill returns")
        a.sporkupdate("SPORK_OMEGA_KILL_VETO", 0)
        self.wait_vetoed(2, False)
        self.wait_killed("TROLLBOX", "list", True)

        self.log.info("Nobody was banned or disconnected")
        for node in self.nodes:
            for p in node.getpeerinfo():
                assert_equal(p.get("banscore", 0), 0)
            assert_equal(node.listbanned(), [])


if __name__ == '__main__':
    KillSwitchVetoTest().main()
