#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Address index: disconnecting a block that spends P2PK, P2PKH and P2SH outputs.

The index must go back to exactly what it was before the block: the outputs
are unspent again and the spends are gone.
"""

from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxOut
from test_framework.script import CScript, OP_CHECKSIG
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, hex_str_to_bytes

FEE = 10000


class AddressIndexReorgTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [["-addressindex"]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def send(self, inputs, outputs):
        """Sign and send a transaction; return its id."""
        node = self.nodes[0]
        tx = CTransaction()
        tx.vin = [CTxIn(COutPoint(int(txid, 16), n)) for txid, n in inputs]
        tx.vout = [CTxOut(amount, script) for amount, script in outputs]
        signed = node.signrawtransactionwithwallet(tx.serialize().hex())
        assert signed["complete"]
        return node.sendrawtransaction(signed["hex"], 0)

    def index_state(self, address):
        node = self.nodes[0]
        query = {"addresses": [address]}
        return [node.getaddressbalance(query), node.getaddressutxos(query),
                node.getaddressdeltas(query), node.getaddresstxids(query)]

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)

        pubkey_address = node.getnewaddress()
        p2pk = CScript([hex_str_to_bytes(node.getaddressinfo(pubkey_address)["pubkey"]), OP_CHECKSIG])
        p2pkh_address = node.getnewaddress()
        p2pkh = CScript(hex_str_to_bytes(node.getaddressinfo(p2pkh_address)["scriptPubKey"]))
        key = node.getaddressinfo(node.getnewaddress())["pubkey"]
        p2sh_address = node.addmultisigaddress(1, [key])["address"]
        p2sh = CScript(hex_str_to_bytes(node.getaddressinfo(p2sh_address)["scriptPubKey"]))
        sink = CScript(hex_str_to_bytes(node.getaddressinfo(node.getnewaddress())["scriptPubKey"]))

        self.log.info("Fund one output of each kind")
        coin = node.listunspent()[0]
        change = int(coin["amount"] * COIN) - 6 * COIN - FEE
        outputs = [(1 * COIN, p2pk), (2 * COIN, p2pkh), (3 * COIN, p2sh), (change, sink)]
        funding = self.send([(coin["txid"], coin["vout"])], outputs)
        node.generate(1)

        addresses = [pubkey_address, p2pkh_address, p2sh_address]
        funded = [self.index_state(a) for a in addresses]
        for i, (_, utxos, deltas, txids) in enumerate(funded):
            assert_equal([(u["txid"], u["outputIndex"], u["satoshis"]) for u in utxos], [(funding, i, (i + 1) * COIN)])
            assert_equal(len(deltas), 1)
            assert_equal(txids, [funding])

        self.log.info("Spend them, each in its own input position")
        spend = self.send([(funding, 2), (funding, 0), (funding, 1)], [(6 * COIN - FEE, sink)])
        block = node.generate(1)[0]
        assert spend in node.getblock(block)["tx"]
        spent = [self.index_state(a) for a in addresses]
        for balance, utxos, deltas, txids in spent:
            assert_equal(balance["balance"], 0)
            assert_equal(utxos, [])
            assert_equal(len(deltas), 2)
            assert_equal(txids, [funding, spend])

        self.log.info("Disconnect the block: back to the funded state")
        node.invalidateblock(block)
        assert_equal([self.index_state(a) for a in addresses], funded)

        self.log.info("Connect it again")
        node.reconsiderblock(block)
        assert_equal([self.index_state(a) for a in addresses], spent)


if __name__ == '__main__':
    AddressIndexReorgTest().main()
