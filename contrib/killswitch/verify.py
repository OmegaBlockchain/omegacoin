#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""
Verify network kill switch sporks from getkillswitch output, without trusting
the node that produced it. Reference implementation for light clients (the Omega
app, omegagateway); full specification in doc/killswitch.md, "Verifying kill
sporks".

  verify.py --keys o...,o...,o... getkillswitch.json [more.json ...]
  omega-cli getkillswitch | verify.py --keys o...,o... -

For every kill and veto message in every source it:
  1. parses the raw spork message (never the node's decoded fields);
  2. computes the signed digest for the network's scheme and recovers the
     signing key from the compact signature;
  3. keeps the message only if the key is one of the pinned --keys;
  4. keeps, per spork and key, the newest verified message across all sources
     (one honest source is enough to see a lift or a kill another source hides);
  5. recomputes each group's network mask with the daemon's rules: OR of live,
     non-vetoed keys; freeze bits need min(2, n) keys; veto with n >= 3.

Exit code 0: every proof checked out and the recomputed masks match what the
first source reports. 2: a mismatch or a rejected proof. 1: bad input.
Pure Python, no dependencies. Run with python3 -I.
"""

import argparse
import base64
import hashlib
import json
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import encode as ks  # noqa: E402  (catalogue, freeze bits, value decoding)

MESSAGE_MAGIC = b"DarkCoin Signed Message:\n"
HASH_SIGNED_NETWORKS = {"main", "test"}  # CSporkMessage::IsHashSigned() (mainnet since 0.21.0)
MAX_FUTURE_SIGNED_SECONDS = 600  # killswitch::MAX_FUTURE_SIGNED_SECONDS: further ahead is held, not applied


class VerifyError(ValueError):
    pass


# --- hashing --------------------------------------------------------------

def sha256d(b):
    return hashlib.sha256(hashlib.sha256(b).digest()).digest()


def _ripemd160_py(msg):
    """Pure Python RIPEMD-160 (hashlib may lack it on OpenSSL 3)."""
    def rol(x, n):
        return ((x << n) | (x >> (32 - n))) & 0xffffffff
    f = [lambda x, y, z: x ^ y ^ z,
         lambda x, y, z: (x & y) | (~x & z),
         lambda x, y, z: (x | ~y) ^ z,
         lambda x, y, z: (x & z) | (y & ~z),
         lambda x, y, z: x ^ (y | ~z)]
    kl = [0x00000000, 0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xa953fd4e]
    kr = [0x50a28be6, 0x5c4dd124, 0x6d703ef3, 0x7a6d76e9, 0x00000000]
    rl = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
          7, 4, 13, 1, 10, 6, 15, 3, 12, 0, 9, 5, 2, 14, 11, 8,
          3, 10, 14, 4, 9, 15, 8, 1, 2, 7, 0, 6, 13, 11, 5, 12,
          1, 9, 11, 10, 0, 8, 12, 4, 13, 3, 7, 15, 14, 5, 6, 2,
          4, 0, 5, 9, 7, 12, 2, 10, 14, 1, 3, 8, 11, 6, 15, 13]
    rr = [5, 14, 7, 0, 9, 2, 11, 4, 13, 6, 15, 8, 1, 10, 3, 12,
          6, 11, 3, 7, 0, 13, 5, 10, 14, 15, 8, 12, 4, 9, 1, 2,
          15, 5, 1, 3, 7, 14, 6, 9, 11, 8, 12, 2, 10, 0, 4, 13,
          8, 6, 4, 1, 3, 11, 15, 0, 5, 12, 2, 13, 9, 7, 10, 14,
          12, 15, 10, 4, 1, 5, 8, 7, 6, 2, 13, 14, 0, 3, 9, 11]
    sl = [11, 14, 15, 12, 5, 8, 7, 9, 11, 13, 14, 15, 6, 7, 9, 8,
          7, 6, 8, 13, 11, 9, 7, 15, 7, 12, 15, 9, 11, 7, 13, 12,
          11, 13, 6, 7, 14, 9, 13, 15, 14, 8, 13, 6, 5, 12, 7, 5,
          11, 12, 14, 15, 14, 15, 9, 8, 9, 14, 5, 6, 8, 6, 5, 12,
          9, 15, 5, 11, 6, 8, 13, 12, 5, 12, 13, 14, 11, 8, 5, 6]
    sr = [8, 9, 9, 11, 13, 15, 15, 5, 7, 7, 8, 11, 14, 14, 12, 6,
          9, 13, 15, 7, 12, 8, 9, 11, 7, 7, 12, 7, 6, 15, 13, 11,
          9, 7, 15, 11, 8, 6, 6, 14, 12, 13, 5, 14, 13, 13, 7, 5,
          15, 5, 8, 11, 14, 14, 6, 14, 6, 9, 12, 9, 12, 5, 15, 8,
          8, 5, 12, 9, 12, 5, 14, 6, 8, 13, 6, 5, 15, 13, 11, 11]
    h = [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0]
    msg = bytes(msg) + b"\x80" + b"\x00" * ((55 - len(msg)) % 64) + struct.pack("<Q", 8 * len(msg))
    for off in range(0, len(msg), 64):
        x = struct.unpack("<16I", msg[off:off + 64])
        al, bl, cl, dl, el = h
        ar, br, cr, dr, er = h
        for j in range(80):
            rnd = j // 16
            t = rol((al + f[rnd](bl, cl, dl) + x[rl[j]] + kl[rnd]) & 0xffffffff, sl[j]) + el
            al, el, dl, cl, bl = el, dl, rol(cl, 10), bl, t & 0xffffffff
            t = rol((ar + f[4 - rnd](br, cr, dr) + x[rr[j]] + kr[rnd]) & 0xffffffff, sr[j]) + er
            ar, er, dr, cr, br = er, dr, rol(cr, 10), br, t & 0xffffffff
        t = (h[1] + cl + dr) & 0xffffffff
        h[1] = (h[2] + dl + er) & 0xffffffff
        h[2] = (h[3] + el + ar) & 0xffffffff
        h[3] = (h[4] + al + br) & 0xffffffff
        h[4] = (h[0] + bl + cr) & 0xffffffff
        h[0] = t
    return struct.pack("<5I", *h)


def hash160(b):
    sha = hashlib.sha256(b).digest()
    try:
        return hashlib.new("ripemd160", sha).digest()
    except ValueError:
        return _ripemd160_py(sha)


# --- secp256k1 public key recovery ----------------------------------------

P = 2**256 - 2**32 - 977
N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
G = (0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
     0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8)


def _add(a, b):
    if a is None:
        return b
    if b is None:
        return a
    if a[0] == b[0]:
        if (a[1] + b[1]) % P == 0:
            return None
        lam = 3 * a[0] * a[0] * pow(2 * a[1], P - 2, P) % P
    else:
        lam = (b[1] - a[1]) * pow(b[0] - a[0], P - 2, P) % P
    x = (lam * lam - a[0] - b[0]) % P
    return (x, (lam * (a[0] - x) - a[1]) % P)


def _mul(k, pt):
    out = None
    while k:
        if k & 1:
            out = _add(out, pt)
        pt = _add(pt, pt)
        k >>= 1
    return out


def recover_pubkey(digest, sig):
    """Serialized public key from a 65-byte compact signature, as CPubKey::RecoverCompact."""
    if len(digest) != 32 or len(sig) != 65:
        raise VerifyError("bad digest or signature length")
    header = sig[0]
    if header < 27 or header > 34:
        raise VerifyError("bad signature header")
    recid = (header - 27) & 3
    compressed = bool((header - 27) & 4)
    r = int.from_bytes(sig[1:33], "big")
    s = int.from_bytes(sig[33:65], "big")
    if not (1 <= r < N and 1 <= s < N):
        raise VerifyError("signature out of range")
    x = r + (recid >> 1) * N
    if x >= P:
        raise VerifyError("signature out of range")
    alpha = (pow(x, 3, P) + 7) % P
    y = pow(alpha, (P + 1) // 4, P)
    if y * y % P != alpha:
        raise VerifyError("signature not on curve")
    if (y & 1) != (recid & 1):
        y = P - y
    e = int.from_bytes(digest, "big") % N
    rinv = pow(r, N - 2, N)
    q = _add(_mul((-e * rinv) % N, G), _mul((s * rinv) % N, (x, y)))
    if q is None:
        raise VerifyError("signature recovers no key")
    if compressed:
        return bytes([2 + (q[1] & 1)]) + q[0].to_bytes(32, "big")
    return b"\x04" + q[0].to_bytes(32, "big") + q[1].to_bytes(32, "big")


# --- spork messages ---------------------------------------------------------

B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def address_key_id(address):
    """20-byte key id of a base58check P2PKH address."""
    n = 0
    for c in address:
        if c not in B58:
            raise VerifyError(f"bad address {address!r}")
        n = n * 58 + B58.index(c)
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    raw = b"\x00" * (len(address) - len(address.lstrip("1"))) + raw
    if len(raw) != 25 or sha256d(raw[:21])[:4] != raw[21:]:
        raise VerifyError(f"bad address {address!r}")
    return raw[1:21]


def compact_size(n):
    if n < 253:
        return bytes([n])
    if n <= 0xffff:
        return b"\xfd" + struct.pack("<H", n)
    if n <= 0xffffffff:
        return b"\xfe" + struct.pack("<I", n)
    return b"\xff" + struct.pack("<Q", n)


def parse_raw(raw_hex):
    """(spork_id, value, time_signed, signature) from a serialized CSporkMessage."""
    try:
        raw = bytes.fromhex(raw_hex)
    except (ValueError, TypeError):
        raise VerifyError("raw is not hex")
    if len(raw) < 21:
        raise VerifyError("raw too short")
    spork_id, value, time_signed = struct.unpack("<iqq", raw[:20])
    n, off = raw[20], 21
    if n >= 253:
        raise VerifyError("signature length not a single-byte compact size")
    if len(raw) != off + n:
        raise VerifyError("raw length mismatch")
    return spork_id, value, time_signed, raw[off:]


def signed_digest(spork_id, value, time_signed, hash_signed):
    """CSporkMessage::GetSignedDigest()."""
    if hash_signed:
        return sha256d(struct.pack("<iqq", spork_id, value, time_signed))
    msg = f"{spork_id}{value}{time_signed}".encode()
    return sha256d(compact_size(len(MESSAGE_MAGIC)) + MESSAGE_MAGIC + compact_size(len(msg)) + msg)


def verify_proof(proof, key_ids, hash_signed):
    """Returns (spork_id, value, time_signed, key_index) or raises VerifyError."""
    if not isinstance(proof, dict) or not isinstance(proof.get("raw"), str):
        raise VerifyError("missing proof")
    spork_id, value, time_signed, sig = parse_raw(proof["raw"])
    digest = signed_digest(spork_id, value, time_signed, hash_signed)
    key_id = hash160(recover_pubkey(digest, sig))
    if key_id not in key_ids:
        raise VerifyError("signed by a key that is not pinned")
    return spork_id, value, time_signed, key_ids.index(key_id)


# --- evaluation (same rules as killswitch::Refresh) -------------------------

def evaluate(latest, n_keys, now, epoch=ks.DEFAULT_KEY_EPOCH):
    """latest: {(spork_id, key_index): (value, time_signed)}. Returns ({group: mask}, vetoed, invalid)."""
    invalid = []
    vetoed = [False] * n_keys
    votes = [0] * n_keys
    invalid_veto = []
    for (sid, idx), (value, _) in latest.items():
        if sid != ks.SPORK_ID_VETO:
            continue
        value_epoch = ks.veto_epoch(value)
        if value_epoch is not None and value_epoch != epoch:
            continue  # stale: signed for another key set, ignored without a warning
        try:
            named = ks.decode_veto(value, n_keys, epoch)
        except ks.KillSwitchError:
            invalid_veto.append((sid, idx))
            continue
        for i in named:
            if i != idx:
                votes[i] += 1
    if n_keys >= ks.MIN_VETO_KEYS:
        vetoed = [v >= n_keys - 1 for v in votes]
    # a vetoed key raises no "invalid value" report either
    invalid += [(sid, idx) for sid, idx in invalid_veto if not vetoed[idx]]
    freeze_keys = max(1, min(ks.FREEZE_MIN_KEYS, n_keys))
    masks = {}
    for gi, (group, bits) in enumerate(ks.GROUPS):
        sid = ks.SPORK_ID_FIRST + gi
        once = twice = 0
        for (s, idx), (value, time_signed) in latest.items():
            if s != sid or vetoed[idx]:
                continue
            try:
                mask, ttl = ks.decode(value)
            except ks.KillSwitchError:
                invalid.append((s, idx))
                continue
            if mask == 0 or time_signed + ttl * 3600 <= now:
                continue
            twice |= once & mask
            once |= mask
        freeze = 0
        for idx, name in bits:
            if ks.is_freeze_bit(group, name):
                freeze |= 1 << idx
        masks[group] = (once & ~freeze) | ((twice if freeze_keys >= 2 else once) & freeze)
    return masks, vetoed, invalid


def collect(sources, key_ids, hash_signed, now=None):
    """Verify every proof in every source; newest verified message per (spork, key) wins.
    With now, messages signed more than MAX_FUTURE_SIGNED_SECONDS ahead are skipped, as
    nodes hold them: a stolen key cannot pin a far-future message that outranks every lift."""
    latest, rejected = {}, []
    for src_no, src in enumerate(sources):
        entries = []
        for group in (src.get("groups") or {}).values():
            entries += group.get("signers") or []
        entries += src.get("vetoes") or []
        for unknown in (src.get("unknown") or {}).values():
            entries += unknown or []
        for e in entries:
            try:
                sid, value, time_signed, idx = verify_proof(e.get("proof"), key_ids, hash_signed)
            except VerifyError as err:
                rejected.append((src_no, e.get("signer"), str(err)))
                continue
            if now is not None and time_signed > now + MAX_FUTURE_SIGNED_SECONDS:
                rejected.append((src_no, e.get("signer"), f"signed {time_signed - now} s ahead of now (nodes hold it)"))
                continue
            cur = latest.get((sid, idx))
            if cur is None or time_signed > cur[1]:
                latest[(sid, idx)] = (value, time_signed)
    return latest, rejected


def main(argv=None):
    p = argparse.ArgumentParser(description="Verify kill switch sporks from getkillswitch output.")
    p.add_argument("sources", nargs="+", help="getkillswitch JSON files ('-' for stdin)")
    p.add_argument("--keys", required=True, help="pinned spork addresses, comma separated, in index order")
    p.add_argument("--network", help="main, test, regtest or devnet (default: from the first source)")
    p.add_argument("--now", type=int, help="unix time for expiry and the future limit (default: this machine's clock; "
                                           "never the source's time, which the node controls)")
    p.add_argument("--epoch", type=int, default=ks.DEFAULT_KEY_EPOCH,
                   help=f"pinned spork key-set epoch for vetoes (default {ks.DEFAULT_KEY_EPOCH})")
    a = p.parse_args(argv)

    try:
        sources = []
        for path in a.sources:
            if path == "-":
                sources.append(json.load(sys.stdin))
            else:
                with open(path, encoding="utf8") as f:
                    sources.append(json.load(f))
        key_ids = [address_key_id(k.strip()) for k in a.keys.split(",") if k.strip()]
        if not key_ids or len(set(key_ids)) != len(key_ids):
            raise VerifyError("--keys must list distinct addresses")
        network = a.network or (sources[0].get("signing") or {}).get("network")
        if network not in ("main", "test", "regtest", "devnet"):
            raise VerifyError("unknown network; pass --network")
        now = a.now if a.now is not None else int(time.time())
        if not 0 <= a.epoch <= ks.MAX_EPOCH:
            raise VerifyError(f"--epoch must be 0..{ks.MAX_EPOCH}")
    except (VerifyError, OSError, json.JSONDecodeError) as err:
        print(f"error: {err}", file=sys.stderr)
        return 1

    latest, rejected = collect(sources, key_ids, network in HASH_SIGNED_NETWORKS, now)
    masks, vetoed, invalid = evaluate(latest, len(key_ids), now, a.epoch)

    ok = not rejected
    for src_no, src in enumerate(sources):
        reported_epoch = src.get("key_epoch")
        if reported_epoch is not None and reported_epoch != a.epoch:
            print(f"source {src_no} reports key epoch {reported_epoch}, pinned {a.epoch}: MISMATCH")
            ok = False
    for src_no, signer, why in rejected:
        print(f"REJECTED source {src_no} signer {signer}: {why}")
    for sid, idx in invalid:
        print(f"invalid value ignored: spork {sid} key {idx}")
    for i, v in enumerate(vetoed):
        if v:
            print(f"key {i} vetoed")
    first = sources[0]
    enabled = first.get("enabled", True)
    for group, _ in ks.GROUPS:
        g = (first.get("groups") or {}).get(group) or {}
        ignored = int(g.get("ignored_mask", "0") or "0", 16)
        reported = int(g.get("network_mask", "0") or "0", 16)
        mine = masks[group] if enabled else 0
        mine &= ~ignored
        status = "ok" if mine == reported else "MISMATCH"
        if mine or reported or status != "ok":
            print(f"{group:16s} verified {mine:012x}  reported {reported:012x}  {status}")
        ok &= mine == reported
    print("all proofs verified, state matches" if ok else "verification FAILED")
    return 0 if ok else 2


if __name__ == "__main__":
    sys.exit(main())
