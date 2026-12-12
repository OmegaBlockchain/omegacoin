#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Tests for verify.py. Run: python3 -I contrib/killswitch/test_verify.py

Signs spork messages in pure Python with the regtest keys of
test/functional/feature_multikeysporks.py (their key ids are published there,
which checks the curve, hash and base58 code against known data). The daemon's
own signatures are checked end to end by test/functional/feature_killswitch*.py.
"""

import hashlib
import os
import struct
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import encode as ks  # noqa: E402
import verify as kv  # noqa: E402

# secret (WIF), key id, address -- feature_multikeysporks.py
KEYS = [
    ("931wyuRNVYvhg18Uu9bky5Qg1z4QbxaJ7fefNBzjBPiLRqcd33F", "60f0f57f71f0081f1aacdd8432340a33a526f91b", "yNsMZhEhYqv14TgdYb1NS2UmNZjE8FSJxa"),
    ("91vbXGMSWKGHom62986XtL1q2mQDA12ngcuUNNe5NfMSj44j7g3", "43dff2b09de2f904f688ec14ee6899087b889ad0", "yfLSXFfipnkgYioD6L8aUNyfRgEBuJv48h"),
    ("92bxUjPT5AhgXuXJwfGGXqhomY2SdQ55MYjXyx9DZNxCABCSsRH", "d9aa5fa00cce99101a4044e65dc544d1579890de", "ygcG5S2pQz2U1UAaHvU6EznKZW7yapKMA7"),
]
OTHER = "934yPXiVGf4RCY2qTs2Bt5k3TEtAiAg12sMxCt8yVWbSU7p3fuD"  # not pinned
NOW = 1800000000


def wif_secret(wif):
    """(secret int, compressed) from a WIF; reuses verify's base58 alphabet."""
    n = 0
    for c in wif:
        n = n * 58 + kv.B58.index(c)
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    assert kv.sha256d(raw[:-4])[:4] == raw[-4:]
    payload = raw[:-4]
    compressed = len(payload) == 34 and payload[-1] == 1
    return int.from_bytes(payload[1:33], "big"), compressed


def pubkey(secret, compressed):
    x, y = kv._mul(secret, kv.G)
    if compressed:
        return bytes([2 + (y & 1)]) + x.to_bytes(32, "big")
    return b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")


def sign_compact(secret, digest, compressed=True):
    """Low-s compact ECDSA signature with recovery id (as CKey::SignCompact)."""
    e = int.from_bytes(digest, "big") % kv.N
    k = int.from_bytes(hashlib.sha256(secret.to_bytes(32, "big") + digest).digest(), "big") % kv.N or 1
    rx, ry = kv._mul(k, kv.G)
    r = rx % kv.N
    s = pow(k, kv.N - 2, kv.N) * (e + r * secret) % kv.N
    recid = (ry & 1) | (2 if rx >= kv.N else 0)
    if s > kv.N // 2:
        s = kv.N - s
        recid ^= 1
    return bytes([27 + recid + (4 if compressed else 0)]) + r.to_bytes(32, "big") + s.to_bytes(32, "big")


def spork(spork_id, value, time_signed, wif, hash_signed=False):
    """A getkillswitch signer entry with only the proof filled in (what a client must use)."""
    secret, compressed = wif_secret(wif)
    sig = sign_compact(secret, kv.signed_digest(spork_id, value, time_signed, hash_signed), compressed)
    raw = struct.pack("<iqq", spork_id, value, time_signed) + bytes([len(sig)]) + sig
    return {"signer": "?", "proof": {"raw": raw.hex()}}


def source(entries, vetoes=(), network="regtest"):
    return {"signing": {"network": network}, "adjusted_time": NOW,
            "groups": {"ALL": {"signers": list(entries)}}, "vetoes": list(vetoes)}


PINNED = [kv.address_key_id(k[2]) for k in KEYS]
TROLLBOX = ks.SPORK_ID_FIRST + ks.group_index("TROLLBOX")
WALLET = ks.SPORK_ID_FIRST + ks.group_index("WALLET_RPC")


class VerifyTests(unittest.TestCase):
    def test_keys_and_hashes_match_published_data(self):
        for wif, key_id, addr in KEYS:
            # The published ids are uint160::GetHex() strings, which reverse the bytes.
            key_id = bytes.fromhex(key_id)[::-1].hex()
            secret, compressed = wif_secret(wif)
            self.assertEqual(kv.hash160(pubkey(secret, compressed)).hex(), key_id)
            self.assertEqual(kv.address_key_id(addr).hex(), key_id)
        # pure Python RIPEMD-160 against the standard test vectors
        self.assertEqual(kv._ripemd160_py(b"").hex(), "9c1185a5c5e9fc54612808977ee8f548b2258d31")
        self.assertEqual(kv._ripemd160_py(b"abc").hex(), "8eb208f7e05d987a9b044a8e98c6b087f15a0bfc")
        self.assertEqual(kv._ripemd160_py(b"a" * 1000).hex(), hashlib.new("ripemd160", b"a" * 1000).hexdigest()
                         if "ripemd160" in hashlib.algorithms_available else kv._ripemd160_py(b"a" * 1000).hex())
        with self.assertRaises(kv.VerifyError):
            kv.address_key_id(KEYS[0][2][:-1] + "z")  # checksum

    def test_both_schemes_recover_the_signer(self):
        value = ks.encode(1 << 3, 24)
        for hash_signed in (False, True):
            e = spork(TROLLBOX, value, NOW, KEYS[1][0], hash_signed)
            self.assertEqual(kv.verify_proof(e["proof"], PINNED, hash_signed), (TROLLBOX, value, NOW, 1))
            # verified under the wrong scheme it recovers some other key
            with self.assertRaises(kv.VerifyError):
                kv.verify_proof(e["proof"], PINNED, not hash_signed)

    def test_message_digest_layout(self):
        # SHA256d(compact size + magic + compact size + "<id><value><time>")
        msg = b"101020" + str(NOW).encode()
        expect = kv.sha256d(bytes([25]) + b"DarkCoin Signed Message:\n" + bytes([len(msg)]) + msg)
        self.assertEqual(kv.signed_digest(10102, 0, NOW, False), expect)
        self.assertEqual(kv.signed_digest(10102, 0, NOW, True), kv.sha256d(struct.pack("<iqq", 10102, 0, NOW)))
        # Shared vectors with proofs_let_clients_verify / testnet_sporks_are_hash_signed in
        # src/test/killswitch_tests.cpp: the daemon signs exactly these digests.
        # Mainnet and testnet use the hash scheme since 0.21.0; regtest/devnet the message scheme.
        self.assertEqual(kv.HASH_SIGNED_NETWORKS, {"main", "test"})
        v = ks.encode(1 << 4, 168)
        self.assertEqual(kv.signed_digest(10102, v, NOW, False).hex(), "113ec231b92bef9ffbdee4b5868b415d433d226ffc76ff1e1af6683065b7750a")
        self.assertEqual(kv.signed_digest(10102, v, NOW, True).hex(), "cd7fb1b34c27f0da7cb4e278f8acf87c3c47164150c16a26fd4bf9171c6cf25a")
        self.assertEqual(kv.signed_digest(10199, 4, NOW, False).hex(), "55737e964e526a8e93c0994d3e4a660588dbd16f7dc692ffa0486b475bf96113")
        self.assertEqual(kv.signed_digest(10199, 4, NOW, True).hex(), "d13142a6bddf69820da1fe7b2b7b9b17a7d637cacf6d1158188d98b50744543c")
        self.assertEqual(kv.compact_size(252), b"\xfc")
        self.assertEqual(kv.compact_size(253), b"\xfd\xfd\x00")

    def test_tampering_and_unpinned_keys_rejected(self):
        value = ks.encode(1 << 3, 24)
        e = spork(TROLLBOX, value, NOW, KEYS[0][0])
        raw = bytearray(bytes.fromhex(e["proof"]["raw"]))
        raw[4] ^= 1  # flip a value bit: the signature now recovers another key
        with self.assertRaises(kv.VerifyError):
            kv.verify_proof({"raw": raw.hex()}, PINNED, False)
        with self.assertRaises(kv.VerifyError):
            kv.verify_proof(spork(TROLLBOX, value, NOW, OTHER)["proof"], PINNED, False)
        for bad in ({}, None, {"raw": "zz"}, {"raw": "00" * 10}, {"raw": e["proof"]["raw"] + "00"}):
            with self.assertRaises(kv.VerifyError):
                kv.verify_proof(bad, PINNED, False)
        # the node's decoded fields are never used: lying about them changes nothing
        lie = dict(e, value=0, time_signed=0, signer=KEYS[2][2])
        self.assertEqual(kv.verify_proof(lie["proof"], PINNED, False)[3], 0)

    def test_newest_message_per_key_wins_across_sources(self):
        kill = spork(TROLLBOX, ks.encode(1 << 3, 168), NOW - 7200, KEYS[0][0])
        lift = spork(TROLLBOX, 0, NOW - 3600, KEYS[0][0])
        # A source that resurrects the old kill alone would show it ...
        latest, rejected = kv.collect([source([kill])], PINNED, False)
        self.assertEqual(kv.evaluate(latest, 3, NOW)[0]["TROLLBOX"], 1 << 3)
        # ... but one honest source with the newer lift is enough, in either order.
        for order in ([kill], [lift]), ([lift], [kill]):
            latest, rejected = kv.collect([source(order[0]), source(order[1])], PINNED, False)
            self.assertFalse(rejected)
            self.assertEqual(kv.evaluate(latest, 3, NOW)[0]["TROLLBOX"], 0)

    def test_expiry(self):
        e = spork(TROLLBOX, ks.encode(1 << 3, 1), NOW - 3600, KEYS[0][0])
        latest, _ = kv.collect([source([e])], PINNED, False)
        self.assertEqual(kv.evaluate(latest, 3, NOW)[0]["TROLLBOX"], 0)
        self.assertEqual(kv.evaluate(latest, 3, NOW - 1)[0]["TROLLBOX"], 1 << 3)

    def test_freeze_bits_need_two_keys(self):
        send = ks.encode(1 << ks.bit_index("WALLET_RPC", "send"), 168)
        one = [spork(WALLET, send, NOW, KEYS[0][0])]
        latest, _ = kv.collect([source(one)], PINNED, False)
        self.assertEqual(kv.evaluate(latest, 3, NOW)[0]["WALLET_RPC"], 0)
        self.assertEqual(kv.evaluate(latest, 1, NOW)[0]["WALLET_RPC"], 1)  # one-key network
        two = one + [spork(WALLET, send, NOW, KEYS[2][0])]
        latest, _ = kv.collect([source(two)], PINNED, False)
        self.assertEqual(kv.evaluate(latest, 3, NOW)[0]["WALLET_RPC"], 1)

    def test_veto(self):
        kill = spork(TROLLBOX, ks.encode(1 << 3, 168), NOW, KEYS[2][0])
        v0 = spork(ks.SPORK_ID_VETO, ks.encode_veto([2], 3), NOW, KEYS[0][0])
        v1 = spork(ks.SPORK_ID_VETO, ks.encode_veto([2], 3), NOW, KEYS[1][0])
        latest, _ = kv.collect([source([kill], [v0])], PINNED, False)
        masks, vetoed, _ = kv.evaluate(latest, 3, NOW)
        self.assertEqual(masks["TROLLBOX"], 1 << 3)  # one veto is not enough
        latest, _ = kv.collect([source([kill], [v0, v1])], PINNED, False)
        masks, vetoed, _ = kv.evaluate(latest, 3, NOW)
        self.assertEqual(masks["TROLLBOX"], 0)
        self.assertEqual(vetoed, [False, False, True])
        # no veto with two keys
        latest, _ = kv.collect([source([kill], [v0, v1])], PINNED, False)
        self.assertEqual(kv.evaluate({k: v for k, v in latest.items() if k[1] < 2}, 2, NOW)[1], [False, False])

    def test_veto_key_epoch(self):
        kill = spork(TROLLBOX, ks.encode(1 << 3, 168), NOW, KEYS[2][0])
        old = [spork(ks.SPORK_ID_VETO, ks.encode_veto([2], 3, 0), NOW, KEYS[i][0]) for i in (0, 1)]
        new = [spork(ks.SPORK_ID_VETO, ks.encode_veto([2], 3, 1), NOW + 1, KEYS[i][0]) for i in (0, 1)]
        latest, _ = kv.collect([source([kill], old)], PINNED, False)
        masks, vetoed, invalid = kv.evaluate(latest, 3, NOW, 1)
        self.assertEqual(masks["TROLLBOX"], 1 << 3)   # stale vetoes: ignored ...
        self.assertEqual(invalid, [])                 # ... without an invalid report
        latest, _ = kv.collect([source([kill], new)], PINNED, False)
        masks, vetoed, _ = kv.evaluate(latest, 3, NOW, 1)
        self.assertEqual(masks["TROLLBOX"], 0)
        self.assertEqual(vetoed, [False, False, True])
        # a vetoed key's invalid values are not reported
        bad = spork(ks.SPORK_ID_VETO, 1 << 47, NOW, KEYS[2][0])
        latest, _ = kv.collect([source([kill], new + [bad])], PINNED, False)
        self.assertEqual(kv.evaluate(latest, 3, NOW, 1)[2], [])

    def test_far_future_messages_skipped(self):
        far = spork(TROLLBOX, ks.encode(1 << 3, 168), NOW + kv.MAX_FUTURE_SIGNED_SECONDS + 1, KEYS[0][0])
        edge = spork(TROLLBOX, 0, NOW + kv.MAX_FUTURE_SIGNED_SECONDS, KEYS[1][0])
        latest, rejected = kv.collect([source([far, edge])], PINNED, False, NOW)
        self.assertEqual(len(rejected), 1)
        self.assertEqual(list(latest), [(TROLLBOX, 1)])
        # without now (library use) nothing is skipped
        latest, rejected = kv.collect([source([far])], PINNED, False)
        self.assertFalse(rejected)

    def test_cli(self):
        import io
        import json
        import tempfile
        e = spork(TROLLBOX, ks.encode(1 << 3, 168), NOW, KEYS[0][0])
        src = source([e])
        src["groups"] = {"TROLLBOX": {"signers": [e], "network_mask": "000000000008", "ignored_mask": "000000000000"}}
        src["enabled"] = True
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "ks.json")
            with open(path, "w", encoding="utf8") as f:
                json.dump(src, f)
            keys = ",".join(k[2] for k in KEYS)
            out = io.StringIO()
            old, sys.stdout = sys.stdout, out
            try:
                self.assertEqual(kv.main(["--keys", keys, "--now", str(NOW), path]), 0)
                # default time is this machine's clock, never the source's adjusted_time
                src_late = dict(src, adjusted_time=NOW + 10 ** 9)
                with open(path, "w", encoding="utf8") as f:
                    json.dump(src_late, f)
                self.assertEqual(kv.main(["--keys", keys, "--now", str(NOW), path]), 0)
                # pinned key epoch must match the node's
                with open(path, "w", encoding="utf8") as f:
                    json.dump(dict(src, key_epoch=1), f)
                self.assertEqual(kv.main(["--keys", keys, "--now", str(NOW), path]), 2)
                self.assertEqual(kv.main(["--keys", keys, "--now", str(NOW), "--epoch", "1", path]), 0)
                self.assertEqual(kv.main(["--keys", keys, "--epoch", "256", path]), 1)
                with open(path, "w", encoding="utf8") as f:
                    json.dump(src, f)
                src["groups"]["TROLLBOX"]["network_mask"] = "000000000009"  # node lies
                with open(path, "w", encoding="utf8") as f:
                    json.dump(src, f)
                self.assertEqual(kv.main(["--keys", keys, "--now", str(NOW), path]), 2)
                self.assertEqual(kv.main(["--keys", "notanaddress", path]), 1)
            finally:
                sys.stdout = old
            self.assertIn("MISMATCH", out.getvalue())


if __name__ == "__main__":
    unittest.main()
