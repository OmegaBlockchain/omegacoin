#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""smsgbucketindex / smsgbucketmessages: read-only access to the stored,
still encrypted messages, for relays such as a messaging gateway.

- every node lists the same message under the same id, the id smsgsend
  returned and the recipient's inbox uses;
- a message read from one node is accepted by smsgimport on another;
- paging returns every message once, and the fingerprint is stable across
  pages and changes when the bucket changes;
- unknown buckets, bad parameters, expiry and a disabled SMSG module.
"""

import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

RPC_INVALID_PARAMETER = -8
RPC_TYPE_ERROR = -3
RPC_INTERNAL_ERROR = -32603
HDR_LEN = 104


class SmsgBucketReadTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        self.extra_args = [["-debug=smsg"]] * 3

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_network(self):
        self.setup_nodes()  # node 2 stays unconnected: it only imports

    def tick(self, seconds):
        self.bump_mocktime(seconds)
        for n in self.nodes:
            n.mockscheduler(min(seconds, 31))

    def wait(self, predicate, seconds_per_step=3, steps=20):
        for _ in range(steps):
            if predicate():
                return True
            self.tick(seconds_per_step)
            time.sleep(0.5)
        return predicate()

    def count(self, node):
        return sum(b["count"] for b in node.smsgbucketindex())

    def all_messages(self, node, bucket):
        page = node.smsgbucketmessages(bucket)
        assert "next" not in page
        return page

    def check_message(self, m):
        raw = bytes.fromhex(m["hex"])
        assert len(raw) >= HDR_LEN
        assert_equal(int.from_bytes(raw[100:104], "little"), len(raw) - HDR_LEN)  # nPayload
        assert_equal(int.from_bytes(raw[7:15], "little", signed=True), m["timestamp"])
        assert_equal(len(m["msgid"]), 56)
        assert_equal(int(m["msgid"][:16], 16), m["timestamp"])

    def run_test(self):
        n0, n1, n2 = self.nodes
        self.bump_mocktime(3600 - self.mocktime % 3600 + 10)  # early in a bucket
        # Out of IBD (SMSG waits for it). Unequal heights: the longer chain wins
        # when nodes 0 and 1 connect (equal work would never reorganise).
        n0.generate(2)
        n1.generate(3)
        n2.generate(2)
        self.connect_nodes(0, 1)
        self.sync_blocks([n0, n1])

        self.log.info("Empty store: no buckets")
        assert_equal(n0.smsgbucketindex(), [])

        self.log.info("A direct message: same id on both nodes, in smsgsend and the inbox")
        a = n0.getnewaddress()
        n0.smsgimportprivkey(n0.dumpprivkey(a))
        b = n1.getnewaddress()
        n1.smsgimportprivkey(n1.dumpprivkey(b))
        n0.smsgaddaddress(b, n1.getaddressinfo(b)["pubkey"])
        self.tick(31)
        sent = n0.smsgsend(a, b, "bucket read")
        assert self.wait(lambda: self.count(n1) == 1), "message did not reach node 1"

        index = n1.smsgbucketindex()
        assert_equal(len(index), 1)
        assert_equal(index[0]["count"], 1)
        bucket = index[0]["bucket"]
        assert_equal(bucket % 3600, 0)
        assert_equal(n0.smsgbucketindex(), index)  # same tokens -> same fingerprint

        page = self.all_messages(n1, bucket)
        assert_equal(page["bucket"], bucket)
        assert_equal(page["total"], 1)
        assert_equal(page["fingerprint"], index[0]["fingerprint"])
        m = page["messages"][0]
        self.check_message(m)
        assert_equal(m["msgid"], sent["msgid"])
        assert_equal(self.all_messages(n0, bucket)["messages"], page["messages"])
        inbox = [x["msgid"] for x in n1.smsginbox("all")["messages"]]
        assert m["msgid"] in inbox

        self.log.info("The message read back is accepted by smsgimport on another node")
        assert_equal(n2.smsgimport(m["hex"])["msgid"], m["msgid"])
        assert_equal(self.all_messages(n2, n2.smsgbucketindex()[0]["bucket"])["messages"], page["messages"])

        self.log.info("Paging over three messages")
        first_fp = index[0]["fingerprint"]
        for text in ("two", "three"):
            self.tick(31)  # one send per 30 s
            n0.trollboxsend(text)
        assert self.wait(lambda: self.count(n1) == 3), "messages did not reach node 1"
        assert_equal(len(n1.smsgbucketindex()), 1)  # still the same bucket
        full = self.all_messages(n1, bucket)
        assert_equal(full["total"], 3)
        assert full["fingerprint"] != first_fp
        ts = [x["timestamp"] for x in full["messages"]]
        assert_equal(ts, sorted(ts))
        seen, skip = [], 0
        while True:
            p = n1.smsgbucketmessages(bucket, skip, 1)
            assert_equal(p["fingerprint"], full["fingerprint"])
            assert_equal(len(p["messages"]), 1)
            seen += p["messages"]
            if "next" not in p:
                break
            assert_equal(p["next"], skip + 1)
            skip = p["next"]
        assert_equal(seen, full["messages"])
        for x in seen:
            self.check_message(x)
        assert_equal(len({x["msgid"] for x in seen}), 3)

        self.log.info("Past the end, an unknown bucket, bad parameters")
        past = n1.smsgbucketmessages(bucket, 3)
        assert_equal((past["total"], past["messages"]), (3, []))
        assert "next" not in past
        unknown = n1.smsgbucketmessages(bucket + 3600)
        assert_equal((unknown["total"], unknown["messages"]), (0, []))
        assert "next" not in unknown
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "count must be between 1 and 100", n1.smsgbucketmessages, bucket, 0, 0)
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "count must be between 1 and 100", n1.smsgbucketmessages, bucket, 0, 101)
        assert_raises_rpc_error(RPC_INVALID_PARAMETER, "skip must not be negative", n1.smsgbucketmessages, bucket, -1)
        assert_raises_rpc_error(RPC_TYPE_ERROR, None, n1.smsgbucketmessages, "abc")
        assert_raises_rpc_error(-1, None, n1.smsgbucketindex, 1)

        self.log.info("omega-cli converts the numeric arguments")
        assert_equal(n1.cli("smsgbucketmessages", str(bucket), "1", "1").send_cli()["messages"], full["messages"][1:2])

        self.log.info("Reading changes nothing")
        assert_equal(self.all_messages(n1, bucket), full)
        assert_equal(len(n1.smsginbox("all")["messages"]), len(inbox))

        self.log.info("Expired messages are not listed (free messages live 2 days)")
        self.tick(3 * 24 * 3600)
        assert_equal(n1.smsgbucketindex(), [])
        expired = n1.smsgbucketmessages(bucket)
        assert_equal((expired["total"], expired["messages"]), (0, []))

        self.log.info("SMSG disabled: refused")
        n1.smsgdisable()
        assert_raises_rpc_error(RPC_INTERNAL_ERROR, "Secure messaging is disabled", n1.smsgbucketindex)
        assert_raises_rpc_error(RPC_INTERNAL_ERROR, "Secure messaging is disabled", n1.smsgbucketmessages, bucket)


if __name__ == '__main__':
    SmsgBucketReadTest().main()
