#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Tests for encode.py. Run: python3 -I contrib/killswitch/test_encode.py"""

import os
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import encode as ks  # noqa: E402

KILLSWITCH_CPP = os.path.join(HERE, "..", "..", "src", "killswitch.cpp")


class EncodeTests(unittest.TestCase):
    def test_vectors_shared_with_cpp(self):
        # Same vectors as test_vectors_shared_with_encode_py in src/test/killswitch_tests.cpp.
        self.assertEqual(ks.encode(1 << 4, 168), 0x00A8000000000010)
        self.assertEqual(ks.encode((1 << 1) | (1 << 2), 24), 0x0018000000000006)
        self.assertEqual(ks.encode(ks.MASK_ALL, 1), 0x0001FFFFFFFFFFFF)
        self.assertEqual(ks.encode(0, 168), 0)

    def test_round_trip(self):
        for ttl in (1, 7, 24, 168):
            for mask in (1, 0x10, ks.MASK_ALL):
                self.assertEqual(ks.decode(ks.encode(mask, ttl)), (mask, ttl))

    def test_invalid(self):
        for bad in (1, (169 << 48) | 1, 168 << 48, (1 << 56) | (1 << 48) | 1, -1, 4070908800):
            with self.assertRaises(ks.KillSwitchError):
                ks.decode(bad)
        for mask, ttl in ((1, 0), (1, 169), (ks.MASK_ALL + 1, 1), (-1, 1)):
            with self.assertRaises(ks.KillSwitchError):
                ks.encode(mask, ttl)
        with self.assertRaises(ks.KillSwitchError):
            ks.bit_index("SMSG_NET", "nosuch")
        with self.assertRaises(ks.KillSwitchError):
            ks.group_index("NOSUCH")

    def test_cli(self):
        self.assertEqual(ks.main(["SMSG_NET", "show"]), 0)
        self.assertEqual(ks.main(["SMSG_NET", "--lift"]), 0)
        self.assertEqual(ks.main(["SMSG_NET", "show", "--ttl", "0"]), 1)
        self.assertEqual(ks.main(["SMSG_NET", "bogus"]), 1)
        self.assertEqual(ks.main(["--decode", str(0x00A8000000000010), "SMSG_NET"]), 0)
        self.assertEqual(ks.main(["--decode", "1"]), 1)

    def test_catalogue_matches_cpp(self):
        with open(KILLSWITCH_CPP, encoding="utf8") as f:
            src = f.read()
        start = src.index("GetGroupDefs()")
        end = src.index("return defs;", start)
        body = src[start:end]
        cpp = []
        freeze = set()
        for m in re.finditer(r'\{Group::(\w+), "(\w+)", \{(.*?\})\}\}', body, re.S):
            self.assertEqual(m.group(1), m.group(2))
            bits = []
            # {index, "name"} or {index, "name", true} (freeze bit)
            for i, n, flag in re.findall(r'\{(\d+), "(\w+)"(, true)?\}', m.group(3)):
                bits.append((int(i), n))
                if flag:
                    freeze.add((m.group(2), n))
            cpp.append((m.group(2), bits))
        self.assertEqual(cpp, ks.GROUPS)
        self.assertEqual(freeze, ks.FREEZE_BITS)
        # Every group parsed, and every bit def in the source was understood.
        self.assertEqual(len(cpp), 12)
        self.assertEqual(sum(len(b) for _, b in cpp), len(re.findall(r'\{\d+, "\w+"', body)))

    def test_veto(self):
        self.assertEqual(ks.encode_veto([2], 3), 4)
        self.assertEqual(ks.encode_veto([0, 2], 3), 5)
        self.assertEqual(ks.encode_veto([], 3), 0)
        self.assertEqual(ks.decode_veto(5, 3), [0, 2])
        self.assertEqual(ks.decode_veto(0, 3), [])
        self.assertEqual(ks.decode_veto(ks.MASK_ALL, 48), list(range(48)))
        # Key-set epoch in bits 48..55 (shared with killswitch_tests.cpp veto_value_and_freeze_bits).
        e1 = 1 << 48
        self.assertEqual(ks.encode_veto([0, 2], 3, 2), (2 << 48) | 0b101)
        self.assertEqual(ks.encode_veto([], 3, 1), e1)
        self.assertEqual(ks.decode_veto(e1 | 0b10, 3, 1), [1])
        self.assertEqual(ks.decode_veto(e1, 3, 1), [])
        self.assertEqual(ks.decode_veto((0xFF << 48) | 1, 3, 0xFF), [0])
        self.assertEqual(ks.veto_epoch(e1 | 1), 1)
        self.assertIsNone(ks.veto_epoch(1 << 56))
        self.assertIsNone(ks.veto_epoch(-1))
        for value, epoch in ((e1, 0), (0b10, 1), ((1 << 56) | 1, 0)):
            with self.assertRaises(ks.KillSwitchError):
                ks.decode_veto(value, 48 if value == e1 else 3, epoch)
        for bad_epoch in (-1, 256):
            with self.assertRaises(ks.KillSwitchError):
                ks.encode_veto([0], 3, bad_epoch)
        for bad_idx, n in (([3], 3), ([-1], 3), ([0], 0), ([0], 49)):
            with self.assertRaises(ks.KillSwitchError):
                ks.encode_veto(bad_idx, n)
        for bad in (8, -1, 1 << 48, ks.encode(1, 1)):
            with self.assertRaises(ks.KillSwitchError):
                ks.decode_veto(bad, 3)
        # A kill value is never a valid veto, and a veto is never a valid kill.
        with self.assertRaises(ks.KillSwitchError):
            ks.decode(ks.encode_veto([0, 1], 3))

    def test_veto_cli(self):
        self.assertEqual(ks.main(["--veto", "2", "--signer", "0"]), 0)
        self.assertEqual(ks.main(["--veto", "0", "2", "--signer", "0"]), 0)  # self bit: warning only
        self.assertEqual(ks.main(["--veto-lift"]), 0)
        self.assertEqual(ks.main(["--decode-veto", "4"]), 0)
        self.assertEqual(ks.main(["--decode-veto", "8"]), 1)
        self.assertEqual(ks.main(["--veto", "2", "--epoch", "1"]), 0)
        self.assertEqual(ks.main(["--veto-lift", "--epoch", "1"]), 0)
        self.assertEqual(ks.main(["--decode-veto", str((1 << 48) | 4), "--epoch", "1"]), 0)
        self.assertEqual(ks.main(["--decode-veto", str((1 << 48) | 4)]), 1)   # stale on epoch 0
        self.assertEqual(ks.main(["--veto", "2", "--epoch", "256"]), 1)
        self.assertEqual(ks.main(["--veto", "3"]), 1)
        self.assertEqual(ks.main(["--veto", "3", "--keys", "4"]), 0)
        self.assertEqual(ks.main(["--veto", "1", "--keys", "2"]), 0)   # allowed, warns: no effect
        self.assertEqual(ks.main(["--veto", "1", "--signer", "5"]), 1)
        with self.assertRaises(SystemExit):
            ks.main(["--veto", "1", "--veto-lift"])
        with self.assertRaises(SystemExit):
            ks.main(["SMSG_NET", "--veto", "1"])

    def test_freeze_bits(self):
        self.assertTrue(ks.is_freeze_bit("WALLET_RPC", "send"))
        self.assertTrue(ks.is_freeze_bit("APP", "escrow"))
        self.assertFalse(ks.is_freeze_bit("APP", "dm_send"))
        for g, b in ks.FREEZE_BITS:
            ks.bit_index(g, b)  # every freeze bit exists in the catalogue
        self.assertEqual(ks.main(["WALLET_RPC", "send"]), 0)


if __name__ == "__main__":
    unittest.main()
