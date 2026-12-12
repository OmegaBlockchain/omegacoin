#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""
Encode or decode network kill switch spork values. Full guide: doc/killswitch.md.

Kill sporks (SPORK_OMEGA_KILL_<GROUP>, IDs 10100..10111), one int64:
  bits  0..47  kill mask
  bits 48..55  ttl in hours, 1..168 (expiry = nTimeSigned + ttl * 3600)
  bits 56..63  zero
  value 0      lift (this key kills nothing in the group)

Veto spork (SPORK_OMEGA_KILL_VETO, ID 10199), one int64:
  bits  0..47  spork key indices (bit i = key i, in getkillswitch "keys" order)
  bits 48..55  key-set epoch (getkillswitch "key_epoch"; 0 in 0.21.0). A veto
               for another epoch is stale and ignored: a key rotation voids it.
  bits 56..63  zero (a veto has no ttl: it stays until its signer lifts it)
  epoch only   lift (this key vetoes nobody); 0 is the lift in epoch 0
  With 3 or more keys, a key named by every other key has no kill effect.

Examples:
  encode.py SMSG_NET show                 # kill SMSG_NET.show for 168 h
  encode.py TROLLBOX send paid --ttl 24   # two bits, 24 h
  encode.py SMSG_NET --lift               # sign 0 (lift this key's kill)
  encode.py WALLET_RPC send               # freeze bit: needs a second key
  encode.py --decode 47287796087390224 SMSG_NET
  encode.py --veto 2 --signer 0           # key 0 vetoes key 2
  encode.py --veto 2 --epoch 1            # after the first key rotation
  encode.py --veto-lift                   # lift on the veto spork
  encode.py --decode-veto 4
  encode.py --list

The printed command must be run on the signer node (-sporkkey loaded only for
the ceremony); for offline signing use sporksign there and sporkrelay online. To lift a kill, every key that has a kill active must sign 0.
Keep this catalogue (including the freeze bits) identical to GetGroupDefs() in
src/killswitch.cpp (test_encode.py checks it).
"""

import argparse
import sys

MASK_BITS = 48
MASK_ALL = (1 << MASK_BITS) - 1
MAX_TTL_HOURS = 168
DEFAULT_TTL_HOURS = 168
SPORK_ID_FIRST = 10100
SPORK_ID_VETO = 10199
VETO_SPORK_NAME = "SPORK_OMEGA_KILL_VETO"
MIN_VETO_KEYS = 3          # fewer keys: vetoes are stored but have no effect
FREEZE_MIN_KEYS = 2        # freeze bits need this many keys (capped at the number of keys)
DEFAULT_KEYS = 3           # mainnet target layout; pass --keys for other networks
EPOCH_SHIFT = 48           # veto: key-set epoch in bits 48..55
MAX_EPOCH = 0xFF
DEFAULT_KEY_EPOCH = 0      # CChainParams::SporkKeyEpoch() in 0.21.0

# (group, [(bit index, bit name), ...]) in group order; spork id = 10100 + position.
GROUPS = [
    ("SMSG_NET", [(0, "all"), (1, "recv_free"), (2, "recv_paid"), (3, "inv"), (4, "show"), (5, "have"),
                  (6, "want"), (7, "msg"), (8, "match"), (9, "peer_control"), (10, "announce")]),
    ("SMSG_LOCAL", [(0, "scan"), (1, "send"), (2, "send_anon"), (3, "import"), (4, "paid_fund"), (5, "block_scan"),
                    (6, "chain_scan"), (7, "bucket_scan"), (8, "zmq_hash"), (9, "zmq_raw"), (10, "key_io"),
                    (11, "destructive"), (12, "qt_messages"), (13, "read")]),
    ("TROLLBOX", [(0, "store"), (1, "send"), (2, "paid"), (3, "list")]),
    ("ROOMS", [(0, "recv_topic"), (1, "topic_scan"), (2, "topic_index"), (3, "getmessages"), (4, "subscribe"),
               (5, "create"), (6, "room_read")]),
    ("ANCHOR", [(0, "queue"), (1, "commit"), (2, "autocommit"), (3, "verify")]),
    ("P2P_SERVICES", [(0, "bloom"), (1, "cfilters"), (2, "mempool_msg"), (3, "mnlistdiff"), (4, "qrotation"),
                      (5, "legacy_txlock")]),
    ("MEMPOOL_SPECIAL", [(0, "smsg_room"), (1, "proreg"), (2, "proupserv"), (3, "proupreg"), (4, "prouprev"),
                         (5, "mnhf")]),
    ("MEMPOOL_SCRIPT", [(0, "large_elements"), (1, "big_tx")]),
    ("WALLET_RPC", [(0, "send"), (1, "sendraw"), (2, "protx"), (3, "psbt"), (4, "key_io")]),
    ("QT", [(0, "update_check"), (1, "mn_wizard"), (2, "uri_handler")]),
    ("GATEWAY", [(0, "send"), (1, "trollbox_send"), (2, "new_sessions"), (3, "ws"), (4, "pubkey"), (5, "rooms_read"),
                 (6, "messages_read"), (7, "trollbox_read")]),
    ("APP", [(0, "wallet_send"), (1, "escrow"), (2, "marketplace_publish"), (3, "marketplace_browse"), (4, "dm_send"),
             (5, "dm_read"), (6, "room_send"), (7, "room_create"), (8, "trollbox_read"), (9, "trollbox_send"),
             (10, "anchor"), (11, "shared_mode"), (12, "zmq_push")]),
]

# Freeze bits: live only when FREEZE_MIN_KEYS keys set them (BitDef::two_keys in killswitch.cpp).
FREEZE_BITS = {("WALLET_RPC", "send"), ("WALLET_RPC", "sendraw"), ("WALLET_RPC", "protx"), ("WALLET_RPC", "psbt"),
               ("WALLET_RPC", "key_io"), ("MEMPOOL_SPECIAL", "prouprev"), ("APP", "wallet_send"), ("APP", "escrow")}

# Bits that switch off a lot at once: ask for confirmation in interactive use.
BROAD_BITS = {("SMSG_NET", "all"), ("MEMPOOL_SPECIAL", "proupserv")}


class KillSwitchError(ValueError):
    pass


def group_index(group):
    for i, (name, _) in enumerate(GROUPS):
        if name == group:
            return i
    raise KillSwitchError(f"unknown group '{group}' (use --list)")


def spork_name(group):
    group_index(group)
    return "SPORK_OMEGA_KILL_" + group


def bit_index(group, bit):
    bits = GROUPS[group_index(group)][1]
    for idx, name in bits:
        if name == bit:
            return idx
    raise KillSwitchError(f"unknown bit '{group}.{bit}' (use --list)")


def encode(mask, ttl_hours):
    if not isinstance(mask, int) or not isinstance(ttl_hours, int):
        raise KillSwitchError("mask and ttl must be integers")
    if mask == 0:
        return 0
    if mask < 0 or mask & ~MASK_ALL:
        raise KillSwitchError("mask must fit in 48 bits")
    if ttl_hours < 1 or ttl_hours > MAX_TTL_HOURS:
        raise KillSwitchError(f"ttl must be 1..{MAX_TTL_HOURS} hours")
    return (ttl_hours << MASK_BITS) | mask


def decode(value):
    """Returns (mask, ttl_hours); raises KillSwitchError when the node would ignore the value."""
    if value == 0:
        return 0, 0
    if value < 0 or value >> 56:
        raise KillSwitchError("invalid: bits 56..63 must be zero")
    ttl = (value >> MASK_BITS) & 0xFF
    mask = value & MASK_ALL
    if mask == 0:
        raise KillSwitchError("invalid: ttl set with an empty mask")
    if ttl < 1 or ttl > MAX_TTL_HOURS:
        raise KillSwitchError(f"invalid: ttl {ttl} outside 1..{MAX_TTL_HOURS}")
    return mask, ttl


def _check_epoch(epoch):
    if not isinstance(epoch, int) or epoch < 0 or epoch > MAX_EPOCH:
        raise KillSwitchError(f"key epoch must be 0..{MAX_EPOCH}")


def encode_veto(indices, n_keys, epoch=DEFAULT_KEY_EPOCH):
    """Veto value naming key indices for a key-set epoch. Raises KillSwitchError for a value the node would reject."""
    if not isinstance(n_keys, int) or n_keys < 1 or n_keys > MASK_BITS:
        raise KillSwitchError(f"number of keys must be 1..{MASK_BITS}")
    _check_epoch(epoch)
    value = 0
    for i in indices:
        if not isinstance(i, int) or i < 0 or i >= n_keys:
            raise KillSwitchError(f"key index {i} outside 0..{n_keys - 1}")
        value |= 1 << i
    return value | (epoch << EPOCH_SHIFT)


def veto_epoch(value):
    """Key-set epoch of a veto value, or None when bits 56..63 are not zero."""
    if value < 0 or value >> (EPOCH_SHIFT + 8):
        return None
    return (value >> EPOCH_SHIFT) & MAX_EPOCH


def decode_veto(value, n_keys, epoch=DEFAULT_KEY_EPOCH):
    """Returns the sorted key indices; raises KillSwitchError when the node would ignore the value."""
    if not isinstance(n_keys, int) or n_keys < 1 or n_keys > MASK_BITS:
        raise KillSwitchError(f"number of keys must be 1..{MASK_BITS}")
    _check_epoch(epoch)
    value_epoch = veto_epoch(value)
    if value_epoch is None:
        raise KillSwitchError("invalid veto: bits 56..63 must be zero (a veto has no ttl)")
    if value_epoch != epoch:
        raise KillSwitchError(f"stale veto: key epoch {value_epoch}, network key epoch {epoch}")
    mask = value & MASK_ALL
    if mask >> n_keys:
        raise KillSwitchError(f"invalid veto: names a key index >= {n_keys}")
    return [i for i in range(n_keys) if mask & (1 << i)]


def is_freeze_bit(group, bit):
    return (group, bit) in FREEZE_BITS


def bit_names(group, mask):
    out = []
    names = dict(GROUPS[group_index(group)][1])
    for i in range(MASK_BITS):
        if mask & (1 << i):
            out.append(f"{group}.{names.get(i, str(i))}")
    return out


def main(argv=None):
    p = argparse.ArgumentParser(description="Encode a network kill switch spork value.")
    p.add_argument("group", nargs="?", help="group name, e.g. SMSG_NET")
    p.add_argument("bits", nargs="*", help="bit names in the group, e.g. show have")
    p.add_argument("--ttl", type=int, default=DEFAULT_TTL_HOURS, help=f"hours, 1..{MAX_TTL_HOURS} (default {DEFAULT_TTL_HOURS})")
    p.add_argument("--lift", action="store_true", help="encode 0 (lift this key's kill for the group)")
    p.add_argument("--decode", type=int, metavar="VALUE", help="decode a value (needs GROUP to name the bits)")
    p.add_argument("--list", action="store_true", help="list groups and bits")
    p.add_argument("--veto", type=int, nargs="+", metavar="INDEX", help="encode a veto naming these spork key indices")
    p.add_argument("--veto-lift", action="store_true", help="encode the lift on the veto spork (this key vetoes nobody)")
    p.add_argument("--decode-veto", type=int, metavar="VALUE", help="decode a veto value")
    p.add_argument("--keys", type=int, default=DEFAULT_KEYS,
                   help=f"number of spork keys on the network (default {DEFAULT_KEYS}); see getkillswitch \"keys\"")
    p.add_argument("--signer", type=int, metavar="INDEX", help="index of the key that will sign (warns on a self-veto)")
    p.add_argument("--epoch", type=int, default=DEFAULT_KEY_EPOCH,
                   help=f"spork key-set epoch for vetoes (default {DEFAULT_KEY_EPOCH}); see getkillswitch \"key_epoch\"")
    a = p.parse_args(argv)

    try:
        if a.list:
            for i, (g, bits) in enumerate(GROUPS):
                print(f"{SPORK_ID_FIRST + i}  {spork_name(g)}")
                for idx, name in bits:
                    mark = "  [freeze: needs 2 keys]" if is_freeze_bit(g, name) else ""
                    print(f"    {idx:2d}  {g}.{name}{mark}")
            print(f"{SPORK_ID_VETO}  {VETO_SPORK_NAME}  (value: key index mask and key epoch, no ttl)")
            return 0
        if a.veto is not None or a.veto_lift or a.decode_veto is not None:
            return veto_main(p, a)
        if a.decode is not None:
            mask, ttl = decode(a.decode)
            if mask == 0:
                print("0: nothing killed (lift)")
                return 0
            print(f"mask {mask:012x}, ttl {ttl} h")
            if a.group:
                print("bits: " + ", ".join(bit_names(a.group, mask)))
            return 0
        if not a.group:
            p.error("GROUP is required")
        if a.lift:
            if a.bits:
                p.error("--lift takes no bits")
            value = 0
        else:
            if not a.bits:
                p.error("at least one bit is required (or --lift)")
            mask = 0
            for b in a.bits:
                mask |= 1 << bit_index(a.group, b)
            value = encode(mask, a.ttl)
            broad = [b for b in a.bits if (a.group, b) in BROAD_BITS]
            if broad:
                print(f"WARNING: broad kill: {', '.join(broad)}. Start narrow (doc/killswitch.md).", file=sys.stderr)
            freeze = [b for b in a.bits if is_freeze_bit(a.group, b)]
            if freeze:
                print(f"NOTE: freeze bit(s) {', '.join(a.group + '.' + b for b in freeze)}: they apply only when "
                      f"{FREEZE_MIN_KEYS} keys sign them. A second key holder must sign the same bits.", file=sys.stderr)
        decode(value)  # never print a value the node would ignore
        print(f"value {value} (0x{value:016x})")
        if value:
            print("kills: " + ", ".join(bit_names(a.group, value & MASK_ALL)) + f" for {a.ttl} h")
        print(f"omega-cli sporkupdate {spork_name(a.group)} {value}")
        return 0
    except KillSwitchError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


def veto_main(p, a):
    if a.group or a.bits:
        p.error("veto options take no GROUP or bits")
    if sum(x is not None and x is not False for x in (a.veto, a.veto_lift or None, a.decode_veto)) != 1:
        p.error("use one of --veto, --veto-lift, --decode-veto")
    if a.keys < MIN_VETO_KEYS:
        print(f"WARNING: with {a.keys} key(s) a veto has no effect (needs {MIN_VETO_KEYS} or more).", file=sys.stderr)
    if a.decode_veto is not None:
        idx = decode_veto(a.decode_veto, a.keys, a.epoch)
        print("vetoes nobody (lift)" if not idx else "vetoes key(s): " + ", ".join(map(str, idx)))
        return 0
    if a.veto_lift:
        value = encode_veto([], a.keys, a.epoch)
    else:
        value = encode_veto(a.veto, a.keys, a.epoch)
        if a.signer is not None:
            if a.signer < 0 or a.signer >= a.keys:
                raise KillSwitchError(f"signer index {a.signer} outside 0..{a.keys - 1}")
            if value & (1 << a.signer):
                print(f"WARNING: key {a.signer} names itself; that bit is ignored.", file=sys.stderr)
    decode_veto(value, a.keys, a.epoch)  # never print a value the node would ignore
    print(f"value {value} (0x{value:016x}), key epoch {a.epoch}")
    if value & MASK_ALL:
        named = "vetoes key(s): " + ", ".join(map(str, decode_veto(value, a.keys, a.epoch)))
        if a.keys >= MIN_VETO_KEYS:
            named += f"; a key is vetoed once all {a.keys - 1} other keys name it"
        print(named)
    print(f"omega-cli sporkupdate {VETO_SPORK_NAME} {value}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
