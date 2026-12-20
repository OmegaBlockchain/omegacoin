#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Room names (doc/ROOM_NAMES_SPEC.md, doc/TASK_room_names_daemon.md §6).

Regtest parameters: names active from height 1, lease 200, renewal window
20, grace 20, fee 10. Room transactions are special transactions, valid
from DIP0003Height (432 on regtest).

- register, smsgnameinfo, no private key in any result;
- a duplicate registration is a plain room (displayed with a suffix);
- renew in the window, refused before it;
- transfer to a second node's key, which then updates the name;
- lapse, then re-registration by the second node;
- admin overrides signed by 2 of the 3 regtest admin keys, by PSBT and by
  signrawtransactionwithkey;
- a reorg across a registration and a renewal: both nodes agree;
- owner coins stay out of automatic coin selection and owner keys out of SMSG;
- which waiting mempool transactions stop the name RPCs, and which do not;
- smsglistnames paging and filters, smsglistrooms include_updates;
- 100 registrations from one wallet against the mempool chain limit, with
  and without pre-split coins (reported in the log).
"""

from decimal import Decimal
import hashlib
import threading

from test_framework.address import byte_to_base58
from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, get_rpc_proxy, wait_until

LEASE, WINDOW, GRACE = 200, 20, 20
FEE = Decimal("10")
OWNER_COIN = Decimal("0.001")
REGTEST_SECRET_KEY_PREFIX = 239
ADMIN_PUBKEYS = [
    "02a2bd23ef013576589e1f64c1541aeeabf7407e5783f2b26c50a3ad3bde83de3a",
    "02ec06f376fda72a7479231624de247c7db43c22e16b30814014b5f0c3af2b5287",
    "03a4a00cce3f74dd6a69f6fb760a5241b554861698893c417cf0177b4dfdcb5ca1",
]
REGISTER_KEYS = {"txid", "name", "normalised", "topic", "owner_pubkey", "owner_address", "fee", "projected_expiry"}


def regtest_wif(label):
    """The regtest room name keys are SHA256 of a fixed label (src/chainparams.cpp)."""
    return byte_to_base58(hashlib.sha256(label.encode()).digest() + b"\x01", REGTEST_SECRET_KEY_PREFIX)


class RoomNamesTest(BitcoinTestFramework):
    def set_test_params(self):
        # Nodes 2 and 3 are plain peers of 0 and 1, so that when 0 and 1 are
        # partitioned each still has a peer (name RPCs refuse without one).
        self.num_nodes = 4
        self.setup_clean_chain = True
        self.extra_args = [[], [], [], []]

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)
        self.connect_nodes(1, 3)
        self.sync_all()

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def mine(self, node, n=1):
        node.generate(n)
        self.sync_blocks()

    def mine_until(self, height):
        n0 = self.nodes[0]
        if height > n0.getblockcount():
            self.mine(n0, height - n0.getblockcount())

    def pubkey(self, node):
        return node.getaddressinfo(node.getnewaddress())["pubkey"]

    def same_on_both(self, name):
        info = self.nodes[0].smsgnameinfo(name)
        assert_equal(info, self.nodes[1].smsgnameinfo(name))
        return info

    def run_test(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Mine past DIP0003 and mature coins on both nodes")
        self.mine(n1, 120)
        self.mine(n0, 500)

        self.test_sync_guard()
        self.test_register()
        self.test_duplicate()
        self.test_renew()
        self.test_transfer()
        self.test_lapse_and_reregister()
        self.test_admin_override()
        self.test_reorg()
        self.test_owner_coins()
        self.test_owner_keys_not_in_smsg()
        self.test_lists()
        self.test_batch()
        self.test_chain_changed()
        self.test_waiting_transactions()

    def register_during_delay(self, name, change_chain):
        """smsgregistername on node 0 (started with -smsgnamesenddelay), with
        change_chain() run while it waits before its final chain check."""
        n0 = self.nodes[0]
        rpc = get_rpc_proxy(n0.url, 0, timeout=120, coveragedir=n0.coverage_dir)
        result = {}

        def register():
            try:
                result["txid"] = rpc.smsgregistername(name)["txid"]
            except JSONRPCException as e:
                result["error"] = e.error

        thread = threading.Thread(target=register)
        with n0.assert_debug_log(["test delay: waiting 3000 ms before the final chain check"], timeout=60):
            thread.start()
        change_chain()
        thread.join(timeout=120)
        assert not thread.is_alive()
        return result

    def test_chain_changed(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Chain changed between the checks and sending: nothing is sent")
        self.restart_node(0, ["-smsgnamesenddelay=3000"])
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)
        self.sync_blocks()

        def same_height_swap():
            height, old = n0.getblockcount(), n0.getbestblockhash()
            n0.invalidateblock(old)
            n0.generatetoaddress(1, n0.getnewaddress())  # another coinbase: another block
            assert_equal(n0.getblockcount(), height)
            assert n0.getbestblockhash() != old

        def new_block():
            n0.generatetoaddress(1, n0.getnewaddress())

        for change in (same_height_swap, new_block):
            result = self.register_during_delay("Vienna", change)
            assert "txid" not in result, result
            assert_equal(result["error"]["code"], -1)
            assert "Chain changed while the transaction was being built; nothing was sent" in result["error"]["message"]
            assert_equal(n0.getrawmempool(), [])
            assert_equal(n0.smsgnameinfo("vienna")["state"], "free")

        # The chain does not change: sent.
        result = self.register_during_delay("Vienna", lambda: None)
        assert "error" not in result, result
        assert result["txid"] in n0.getrawmempool()
        self.mine(n0)
        assert_equal(self.same_on_both("vienna")["room_txid"], result["txid"])

        self.restart_node(0, [])
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

    @staticmethod
    def index_ready(node):
        try:
            node.smsgnameinfo("rome")
            return True
        except JSONRPCException:
            return False

    def test_sync_guard(self):
        n0, n1, n2 = self.nodes[0], self.nodes[1], self.nodes[2]
        pub = n0.getaddressinfo(n0.getnewaddress())["pubkey"]
        calls = [
            lambda: n0.smsgregistername("Rome"),
            lambda: n0.smsgupdatename("rome", {"renew": True}),
            lambda: n0.smsgadminname("rome", pub),
        ]

        self.log.info("Sync guard: a known header above the tip")
        self.disconnect_nodes(0, 1)
        block = n1.generate(1)[0]
        assert_equal(n0.submitheader(n1.getblockheader(block, False)), None)
        for call in calls:
            assert_raises_rpc_error(-10, "knows block headers up to height %d but its chain tip is at %d"
                                    % (n1.getblockcount(), n1.getblockcount() - 1), call)
        assert_equal(n0.smsgnameinfo("rome")["state"], "free")  # reads still work
        self.connect_nodes(0, 1)
        self.sync_blocks()

        self.log.info("Sync guard: no peers")
        self.disconnect_nodes(0, 1)
        self.disconnect_nodes(0, 2)
        assert_equal(n0.getconnectioncount(), 0)
        for call in calls:
            assert_raises_rpc_error(-9, "has no peers", call)
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

        self.log.info("Sync guard: initial block download")
        tip_time = n2.getblockheader(n2.getbestblockhash())["time"]
        n2.mocktime = tip_time + 3600
        self.restart_node(2, ["-maxtipage=60"])
        assert n2.getblockchaininfo()["initialblockdownload"]
        wait_until(lambda: self.index_ready(n2), timeout=60)  # the guard runs once the index is ready
        assert_raises_rpc_error(-10, "still downloading blocks", n2.smsgregistername, "Rome")
        n2.mocktime = self.mocktime
        self.restart_node(2, [])
        self.connect_nodes(0, 2)
        self.sync_blocks()

    def test_register(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Register: refusals, result, state")
        assert_raises_rpc_error(-8, "not eligible", n0.smsgregistername, "café")
        assert_raises_rpc_error(-8, "not eligible", n0.smsgregistername, "two  spaces")
        assert_raises_rpc_error(-8, "not eligible", n0.smsgregistername, "x" * 65)
        assert_equal(n0.smsgnameinfo("London"), {"normalised": "london", "state": "free", "height": n0.getblockcount()})

        r = n0.smsgregistername("London")
        assert_equal(set(r.keys()), REGISTER_KEYS)  # never a private key
        assert_equal(r["name"], "London")
        assert_equal(r["normalised"], "london")
        assert_equal(r["fee"], FEE)
        assert_equal(r["topic"], "omega.room." + r["txid"][:12])
        assert_equal(r["projected_expiry"], n0.getblockcount() + 1 + LEASE)
        assert_equal([x["name"] for x in n0.getaddressinfo(r["owner_address"])["labels"]], ["roomowner:london"])
        self.london_owner0 = r["owner_pubkey"]
        self.sync_mempools()
        assert_raises_rpc_error(-8, "already in the mempool", n0.smsgregistername, "LONDON")
        assert_raises_rpc_error(-8, "already in the mempool", n1.smsgregistername, "london")
        self.rome = n0.smsgregistername("Rome")
        self.mine(n0)
        h = n0.getblockcount()

        info = self.same_on_both("london")
        assert_equal(info["state"], "owned")
        assert_equal(info["display"], "London")
        assert_equal(info["room_txid"], r["txid"])
        assert_equal(info["owner_pubkey"], r["owner_pubkey"])
        assert_equal(info["owner_address"], r["owner_address"])
        assert_equal(info["flags"], 1)
        assert_equal(info["retention_days"], 31)
        assert_equal(info["reg_height"], h)
        assert_equal(info["expiry"], h + LEASE)
        assert_equal(info["renew_window_start"], h + LEASE - WINDOW)
        assert_equal(info["grace_end"], h + LEASE + GRACE)
        assert_equal(info["blocks_remaining"], LEASE)
        self.london_reg = h
        room = n1.smsggetroominfo(r["txid"])
        assert_equal((room["name"], room["kind"], room["owns_name"]), ("London", "room", True))
        assert_raises_rpc_error(-8, "not free (owned)", n1.smsgregistername, "london")

    def test_duplicate(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Duplicate registration in the same block range: block order wins")
        self.disconnect_nodes(0, 1)
        first = n0.smsgregistername("Paris")["txid"]
        second = n1.smsgregistername("paris")["txid"]
        n0.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        self.mine(n1)  # mines node 1's transaction after node 0's block
        info = self.same_on_both("paris")
        assert_equal(info["room_txid"], first)
        room = n0.smsggetroominfo(second)
        assert_equal((room["name"], room["kind"], room["owns_name"]), ("paris", "room", False))
        self.paris = first

    def test_renew(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Renew: refused before the window, accepted in it")
        expiry = self.london_reg + LEASE
        self.mine_until(expiry - WINDOW - 2)  # next block is E - W - 1
        assert_raises_rpc_error(-8, "Too early to renew", n0.smsgupdatename, "london", {"renew": True})
        assert_raises_rpc_error(-8, "Nothing to update", n0.smsgupdatename, "london", {})
        self.mine(n0)  # next block is E - W
        r = n0.smsgupdatename("London", {"renew": True})
        assert_equal(r["renewed"], True)
        assert_equal(r["fee"], FEE)
        assert_equal(r["projected_expiry"], expiry + LEASE)
        self.mine(n0)
        info = self.same_on_both("london")
        assert_equal(info["expiry"], expiry + LEASE)
        assert_equal(info["reg_height"], self.london_reg)
        room = n0.smsggetroominfo(r["txid"])
        assert_equal(room["kind"], "update")
        assert_equal(room["owns_name"], False)

    def test_transfer(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Transfer to node 1's key; node 1 updates the name")
        new_owner = self.pubkey(n1)
        assert_raises_rpc_error(-4, "owner key of this name is not in this wallet", n1.smsgupdatename, "london", {"flags": 3})
        r = n0.smsgupdatename("london", {"new_owner_pubkey": new_owner})
        assert_equal(r["renewed"], False)
        assert_equal(r["fee"], 0)
        self.mine(n0)
        info = self.same_on_both("london")
        assert_equal(info["owner_pubkey"], new_owner)
        # The receiving wallet labels the owner address to protect the coin.
        n1.setlabel(info["owner_address"], "roomowner:london")
        assert_raises_rpc_error(-4, "owner key of this name is not in this wallet", n0.smsgupdatename, "london", {"flags": 3})
        n1.smsgupdatename("london", {"flags": 3, "retention_days": 7})
        self.mine(n1)
        info = self.same_on_both("london")
        assert_equal((info["flags"], info["retention_days"], info["owner_pubkey"]), (3, 7, new_owner))

    def test_lapse_and_reregister(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Lapse, then re-registration by node 1")
        rome = n0.smsgnameinfo("rome")
        self.mine_until(rome["expiry"])
        assert_equal(self.same_on_both("rome")["state"], "grace")
        assert_raises_rpc_error(-8, "not free (grace)", n1.smsgregistername, "rome")
        self.mine_until(rome["grace_end"] - 1)  # next block: free
        r = n1.smsgregistername("ROME")
        self.mine(n1)
        info = self.same_on_both("rome")
        assert_equal((info["state"], info["display"], info["room_txid"]), ("owned", "ROME", r["txid"]))
        old = n0.smsggetroominfo(self.rome["txid"])
        assert_equal((old["kind"], old["owns_name"]), ("room", False))

    def test_admin_override(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Admin override, 2 of 3 keys")
        ms = n0.createmultisig(2, ADMIN_PUBKEYS)
        assert_raises_rpc_error(-4, "watches no confirmed output to the admin script", n0.smsgadminname, "london", self.pubkey(n0))
        n0.importaddress(ms["redeemScript"], "", False, True)
        n0.sendtoaddress(ms["address"], 5)
        self.mine(n0)
        wifs = [regtest_wif("omega regtest room names admin %d" % i) for i in (1, 2, 3)]

        # PSBT path.
        owner = self.pubkey(n0)
        r = n0.smsgadminname("London", owner)
        assert_equal(r["prevtxs"][0]["redeemScript"], ms["redeemScript"])
        for i in (1, 2):
            n1.createwallet("signer%d" % i)
            n1.get_wallet_rpc("signer%d" % i).importprivkey(wifs[i - 1], "", False)
        p1 = n1.get_wallet_rpc("signer1").walletprocesspsbt(r["psbt"])
        assert_equal(p1["complete"], False)
        p2 = n1.get_wallet_rpc("signer2").walletprocesspsbt(r["psbt"])
        final = n1.finalizepsbt(n1.combinepsbt([p1["psbt"], p2["psbt"]]))
        assert_equal(final["complete"], True)
        n1.unloadwallet("signer1")
        n1.unloadwallet("signer2")
        txid = n0.sendrawtransaction(final["hex"])
        self.mine(n0)
        info = self.same_on_both("london")
        assert_equal((info["owner_pubkey"], info["room_txid"], info["flags"]), (owner, txid, 3))
        assert_equal(info["reg_height"], n0.getblockcount())
        room = n0.smsggetroominfo(txid)
        assert_equal((room["kind"], room["owns_name"]), ("admin", True))

        # Raw path, keys 1 and 3, on a name in another wallet's hands.
        owner = self.pubkey(n1)
        r = n0.smsgadminname("Paris", owner, 2, 14)
        s1 = n1.signrawtransactionwithkey(r["hex"], [wifs[0]], r["prevtxs"])
        assert_equal(s1["complete"], False)
        s2 = n1.signrawtransactionwithkey(s1["hex"], [wifs[2]], r["prevtxs"])
        assert_equal(s2["complete"], True)
        txid = n1.sendrawtransaction(s2["hex"])
        self.mine(n1)
        info = self.same_on_both("paris")
        assert_equal((info["owner_pubkey"], info["room_txid"], info["flags"], info["retention_days"]), (owner, txid, 2, 14))
        assert_equal(n0.smsggetroominfo(self.paris)["owns_name"], False)

    def test_waiting_transactions(self):
        """Only a transaction that would change the outcome stops a name RPC."""
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Waiting transactions: junk is ignored, real conflicts block")
        ms = n0.createmultisig(2, ADMIN_PUBKEYS)
        wifs = [regtest_wif("omega regtest room names admin %d" % i) for i in (1, 2)]
        waiting = "already in the mempool"

        def junk(name):
            """A room transaction with that name that pays no name fee, from somebody else."""
            txid = n1.smsgcreateroom(name)["txid"]
            self.sync_mempools(self.nodes[:2])
            return txid

        def sign(admin):
            signed = {"hex": admin["hex"]}
            for wif in wifs:
                signed = n1.signrawtransactionwithkey(signed["hex"], [wif], admin["prevtxs"])
            assert_equal(signed["complete"], True)
            return signed["hex"]

        # Registration of a free name. The second one spends an unconfirmed coin.
        spam = junk("oslo")
        confirmed = [{"txid": c["txid"], "vout": c["vout"]} for c in n1.listunspent(1)]
        n1.lockunspent(False, confirmed)
        chained = junk("oslo")
        n1.lockunspent(True, confirmed)
        assert any(i["txid"] in n0.getrawmempool() for i in n0.getrawtransaction(chained, True)["vin"])
        r = n0.smsgregistername("Oslo")
        assert spam in n0.getrawmempool()
        self.sync_mempools(self.nodes[:2])
        assert_raises_rpc_error(-8, waiting, n1.smsgregistername, "oslo")  # a valid rival
        self.mine(n0)
        assert_equal(self.same_on_both("oslo")["room_txid"], r["txid"])
        assert_equal(n0.smsggetroominfo(spam)["owns_name"], False)

        # Renewal and settings.
        info = n0.smsgnameinfo("oslo")
        junk("oslo")
        n0.smsgupdatename("oslo", {"flags": 3})
        self.mine(n0)
        assert_equal(self.same_on_both("oslo")["flags"], 3)
        self.mine_until(info["renew_window_start"])
        junk("oslo")
        junk("OSLO")
        r = n0.smsgupdatename("oslo", {"renew": True})
        # The owner's own renewal still waits: another one would pay for nothing.
        assert_raises_rpc_error(-8, waiting, n0.smsgupdatename, "oslo", {"renew": True})
        assert_raises_rpc_error(-8, waiting, n0.smsgupdatename, "oslo", {"flags": 1})
        self.mine(n0)
        after = self.same_on_both("oslo")
        assert_equal((after["expiry"], after["flags"]), (info["expiry"] + LEASE, 3))
        assert_equal(n0.smsggetroominfo(r["txid"])["kind"], "update")

        # Junk does not stop an override; a waiting override stops everything.
        junk("oslo")
        override = sign(n0.smsgadminname("Oslo", self.pubkey(n1)))
        n0.sendrawtransaction(override)
        assert_raises_rpc_error(-8, waiting, n0.smsgupdatename, "oslo", {"flags": 1})
        assert_raises_rpc_error(-8, waiting, n0.smsgadminname, "oslo", self.pubkey(n0))
        self.mine(n0)
        assert self.same_on_both("oslo")["owner_pubkey"] != info["owner_pubkey"]

        # An override of a free name, and one that spends an unconfirmed admin coin.
        r = n0.smsgadminname("Bergen", self.pubkey(n1))
        funding = n0.sendtoaddress(ms["address"], r["prevtxs"][0]["amount"])
        vout = [o["n"] for o in n0.getrawtransaction(funding, True)["vout"] if o["scriptPubKey"]["hex"] == r["prevtxs"][0]["scriptPubKey"]][0]

        def outpoint(txid, n):
            return bytes.fromhex(txid)[::-1].hex() + n.to_bytes(4, "little").hex()
        old = outpoint(r["prevtxs"][0]["txid"], r["prevtxs"][0]["vout"])
        assert_equal(r["hex"].count(old), 1)
        r["hex"] = r["hex"].replace(old, outpoint(funding, vout))
        r["prevtxs"][0].update(txid=funding, vout=vout)
        n0.sendrawtransaction(sign(r))
        assert_raises_rpc_error(-8, waiting, n0.smsgregistername, "bergen")
        self.mine(n0)
        assert_equal(self.same_on_both("bergen")["state"], "owned")

    def test_reorg(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Reorg across a registration and a renewal")
        self.disconnect_nodes(0, 1)
        start = n0.getblockcount()
        n0.smsgregistername("Berlin")
        n0.generate(1)
        expiry = n0.getblockcount() + LEASE
        n0.generate(expiry - WINDOW - 1 - n0.getblockcount())
        assert_equal(n0.smsgupdatename("berlin", {"renew": True})["projected_expiry"], expiry + LEASE)
        n0.generate(1)
        assert_equal(n0.smsgnameinfo("berlin")["expiry"], expiry + LEASE)
        n1.generate(n0.getblockcount() - start + 2)
        expected = n1.smsglistnames({"count": 1000})
        self.connect_nodes(0, 1)
        self.sync_blocks()
        assert_equal(n0.smsglistnames({"count": 1000}), expected)
        assert_equal(self.same_on_both("berlin")["state"], "free")
        # The transactions went back to node 0's mempool; mine them again.
        self.mine(n0)
        self.same_on_both("berlin")
        assert_equal(n0.smsglistnames({"count": 1000}), n1.smsglistnames({"count": 1000}))

    def test_owner_coins(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("Owner coins stay out of automatic coin selection")
        n1.createwallet("w2")
        w2 = n1.get_wallet_rpc("w2")
        n0.sendtoaddress(w2.getnewaddress(), 11)
        self.mine(n0)
        r = w2.smsgregistername("Madrid")
        self.mine(n1)
        owner_coins = [u for u in w2.listunspent() if u["address"] == r["owner_address"]]
        assert_equal([u["amount"] for u in owner_coins], [OWNER_COIN])
        balance = w2.getbalance()
        dest = n0.getnewaddress()
        assert_raises_rpc_error(None, "nsufficient funds", w2.sendtoaddress, address=dest, amount=balance, subtractfeefromamount=True)
        w2.sendtoaddress(address=dest, amount=balance - OWNER_COIN, subtractfeefromamount=True)
        self.mine(n1)
        assert_equal([u["txid"] for u in w2.listunspent() if u["address"] == r["owner_address"]], [owner_coins[0]["txid"]])
        # The owner coin is still there for the next update.
        n0.sendtoaddress(w2.getnewaddress(), 1)
        self.mine(n0)
        u = w2.smsgupdatename("madrid", {"flags": 0})
        self.mine(n1)
        assert_equal(self.same_on_both("madrid")["flags"], 0)
        assert u["txid"] in [x["txid"] for x in w2.listunspent() if x["address"] == r["owner_address"]]
        n1.unloadwallet("w2")

    def test_owner_keys_not_in_smsg(self):
        n0 = self.nodes[0]
        self.log.info("Owner keys stay out of SMSG with -smsgsaddnewkeys")
        r = n0.smsgregistername("Lisbon")
        self.mine(n0)
        normal = n0.getnewaddress("normal")
        self.restart_node(0, ["-smsgsaddnewkeys=1"])
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)
        keys = [k["address"] for k in n0.smsglocalkeys()["wallet_keys"]]
        assert normal in keys
        assert r["owner_address"] not in keys
        self.restart_node(0, [])
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

    def test_lists(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("smsglistnames paging and filters; smsglistrooms include_updates")
        full = n0.smsglistnames({"count": 1000})
        assert_equal(full["height"], n0.getblockcount())
        names = [x["normalised"] for x in full["names"]]
        assert_equal(names, sorted(names))
        assert_equal(full["total"], len(names))
        page1 = n0.smsglistnames({"count": 2})
        page2 = n0.smsglistnames({"start": 2, "count": 2})
        assert_equal(page1["names"] + page2["names"], full["names"][:4])
        assert_equal(page1["total"], full["total"])
        for state in ("free", "owned", "grace"):
            got = n0.smsglistnames({"state": state, "count": 1000})["names"]
            assert_equal(got, [x for x in full["names"] if x["state"] == state])
        london = n0.smsgnameinfo("london")
        mine = n0.smsglistnames({"owner_pubkey": london["owner_pubkey"]})["names"]
        assert_equal([x["normalised"] for x in mine], ["london"])
        soon = n0.smsglistnames({"expiring_within": london["blocks_remaining"], "count": 1000})["names"]
        assert "london" in [x["normalised"] for x in soon]
        assert all(x["state"] != "free" and x["expiry"] - full["height"] <= london["blocks_remaining"] for x in soon)
        assert_raises_rpc_error(-8, "count must be 1-1000", n0.smsglistnames, {"count": 0})
        assert_raises_rpc_error(-8, "state must be", n0.smsglistnames, {"state": "taken"})
        assert_raises_rpc_error(-5, "owner_pubkey must be", n0.smsglistnames, {"owner_pubkey": "02" + "00" * 32})
        assert_raises_rpc_error(-8, "not eligible", n0.smsgnameinfo, "-london")

        rooms = n0.smsglistrooms()
        all_rooms = n0.smsglistrooms(None, True)
        assert all(r["kind"] != "update" for r in rooms)
        updates = [r for r in all_rooms if r["kind"] == "update"]
        assert len(updates) >= 4
        assert_equal(len(all_rooms), len(rooms) + len(updates))
        assert_equal(n1.smsglistrooms(include_updates=True), all_rooms)

    def test_batch(self):
        n0, n1 = self.nodes[0], self.nodes[1]
        self.log.info("100 registrations from one wallet: mempool chain limit")
        n1.createwallet("batch")
        w = n1.get_wallet_rpc("batch")
        n0.sendtoaddress(w.getnewaddress(), 1100)
        self.mine(n0)
        done, error = 0, None
        for i in range(100):
            try:
                w.smsgregistername("batch %03d" % i)
                done += 1
            except JSONRPCException as e:
                error = e.error["message"]
                break
        # Each registration spends the previous one's change: the mempool
        # ancestor limit (25) stops the chain.
        self.log.info("One coin: %d of 100 registrations accepted; then: %s", done, error)
        assert 0 < done < 100
        self.mine(n1)
        self.sync_mempools()
        n1.unloadwallet("batch")

        n1.createwallet("split")
        w = n1.get_wallet_rpc("split")
        n0.sendmany("", {w.getnewaddress(): Decimal("10.5") for _ in range(100)})
        self.mine(n0)
        for i in range(100):
            w.smsgregistername("split %03d" % i)  # every one must be accepted
        self.log.info("100 pre-split coins: 100 of 100 registrations accepted")
        self.mine(n1)
        owned = [x["normalised"] for x in n0.smsglistnames({"state": "owned", "count": 1000})["names"]]
        assert_equal(len([x for x in owned if x.startswith("batch ")]), done)
        assert_equal(len([x for x in owned if x.startswith("split ")]), 100)
        n1.unloadwallet("split")


if __name__ == '__main__':
    RoomNamesTest().main()
