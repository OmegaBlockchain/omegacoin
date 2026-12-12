#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Offline spork signing: sporksign on a disconnected node, sporkrelay on an online one.

- sporksign signs and stores, but never relays;
- sporkrelay on a node without any spork key broadcasts the message to the network;
- sporkrelay refuses malformed, tampered, unknown-key, older and invalid messages;
- sporksign refuses invalid kill and veto values;
- nobody is banned.
"""

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until

# From feature_multikeysporks.py (regtest only).
KEY_A = "931wyuRNVYvhg18Uu9bky5Qg1z4QbxaJ7fefNBzjBPiLRqcd33F"
ADDR_A = "yNsMZhEhYqv14TgdYb1NS2UmNZjE8FSJxa"
ADDR_B = "yfLSXFfipnkgYioD6L8aUNyfRgEBuJv48h"
KEY_UNPINNED = "934yPXiVGf4RCY2qTs2Bt5k3TEtAiAg12sMxCt8yVWbSU7p3fuD"
SPORK_ARGS = ["-sporkaddr=" + ADDR_A, "-sporkaddr=" + ADDR_B, "-minsporkkeys=2"]

MASK_BITS = 48
RPC_INVALID_PARAMETER = -8
RPC_DESERIALIZATION_ERROR = -22
RPC_VERIFY_REJECTED = -26
RPC_MISC_ERROR = -1


def kill_value(bits, ttl=168):
    mask = 0
    for b in bits:
        mask |= 1 << b
    return (ttl << MASK_BITS) | mask


class KillSwitchRelayTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.extra_args = [
            SPORK_ARGS + ["-sporkkey=" + KEY_A],  # offline signer: never connected
            SPORK_ARGS,                           # online relay node: no key
            SPORK_ARGS,                           # observer
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(1, 2)
        self.sync_all(self.nodes[1:])

    def killed(self, node, group, bit_name):
        for b in node.getkillswitch()["groups"][group]["bits"]:
            if b["name"] == bit_name:
                return b["killed"]
        raise AssertionError("no bit %s.%s" % (group, bit_name))

    def run_test(self):
        signer, relay, obs = self.nodes
        assert_equal(signer.getconnectioncount(), 0)

        self.log.info("sporksign signs and stores on the offline node, without relaying")
        res = signer.sporksign("SPORK_OMEGA_KILL_TROLLBOX", kill_value([3]))
        assert_equal(res["spork_id"], 10102)
        assert_equal(res["value"], kill_value([3]))
        assert_equal(res["signer"], ADDR_A)
        assert self.killed(signer, "TROLLBOX", "list")
        assert not self.killed(relay, "TROLLBOX", "list")
        assert not self.killed(obs, "TROLLBOX", "list")

        self.log.info("sporksign refuses values nodes would ignore")
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "Invalid kill switch value", signer.sporksign, "SPORK_OMEGA_KILL_TROLLBOX", 1)
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "Invalid veto value", signer.sporksign, "SPORK_OMEGA_KILL_VETO", 1 << 48)
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "Invalid spork name", signer.sporksign, "SPORK_NOT_A_SPORK", 0)
        assert_raises_rpc_error(RPC_MISC_ERROR, "Not signed", relay.sporksign, "SPORK_OMEGA_KILL_TROLLBOX", 0)  # no key

        self.log.info("sporkrelay rejects malformed and forged messages")
        assert_raises_rpc_error(RPC_DESERIALIZATION_ERROR, "Spork decode failed", relay.sporkrelay, "00")
        assert_raises_rpc_error(RPC_DESERIALIZATION_ERROR, "Spork decode failed", relay.sporkrelay, res["hex"] + "00")
        tampered = bytearray(bytes.fromhex(res["hex"]))
        tampered[4] ^= 1  # a value bit: the signature now recovers another key
        assert_raises_rpc_error(RPC_VERIFY_REJECTED, "Not relayed", relay.sporkrelay, tampered.hex())
        assert not self.killed(relay, "TROLLBOX", "list")

        self.log.info("sporkrelay on a keyless online node broadcasts it")
        out = relay.sporkrelay(res["hex"])
        assert_equal(out["hash"], res["hash"])
        assert_equal(out["signer"], ADDR_A)
        assert self.killed(relay, "TROLLBOX", "list")
        wait_until(lambda: self.killed(obs, "TROLLBOX", "list"), timeout=30)
        relay.sporkrelay(res["hex"])  # relaying the same message again is allowed

        self.log.info("Lift signed offline later, relayed; the old kill is refused afterwards")
        self.bump_mocktime(1)
        lift = signer.sporksign("SPORK_OMEGA_KILL_TROLLBOX", 0)
        assert lift["time_signed"] > res["time_signed"]
        relay.sporkrelay(lift["hex"])
        wait_until(lambda: not self.killed(obs, "TROLLBOX", "list"), timeout=30)
        assert_raises_rpc_error(RPC_VERIFY_REJECTED, "already has a message", obs.sporkrelay, res["hex"])
        assert not self.killed(obs, "TROLLBOX", "list")

        self.log.info("A key that is not pinned is refused")
        unpinned = self.unpinned_address()
        self.restart_node(0, extra_args=SPORK_ARGS[:1] + ["-sporkaddr=" + unpinned, "-minsporkkeys=2",
                                                          "-sporkkey=" + KEY_UNPINNED])
        signer = self.nodes[0]
        other = signer.sporksign("SPORK_OMEGA_KILL_TROLLBOX", kill_value([3]))
        assert_raises_rpc_error(RPC_VERIFY_REJECTED, "not signed by a spork key", relay.sporkrelay, other["hex"])
        assert not self.killed(obs, "TROLLBOX", "list")

        self.log.info("Nobody was banned")
        for node in (relay, obs):
            for p in node.getpeerinfo():
                assert_equal(p.get("banscore", 0), 0)
            assert_equal(node.listbanned(), [])

    def unpinned_address(self):
        """Address of KEY_UNPINNED, derived by the signer's wallet (no hard-coded copy to drift)."""
        self.nodes[0].importprivkey(KEY_UNPINNED, "unpinned", False)
        return list(self.nodes[0].getaddressesbylabel("unpinned"))[0]


if __name__ == '__main__':
    KillSwitchRelayTest().main()
