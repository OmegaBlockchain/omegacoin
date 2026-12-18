# Network kill switch

The network kill switch turns off one narrow feature on every node at once,
for a limited time, while a bug in that feature is being fixed. The rule is
**disable first, patch second**: the vulnerable code path stops running on the
network within minutes, and a release with the fix follows.

This guide is for these readers:

- **Node operators**: what a kill does to your node, how to see it and how to
  override it ([Operators](#for-node-operators)).
- **Spork key holders**: how to sign, lift and veto kills
  ([Key holders](#for-spork-key-holders)).
- **Client developers**: how the app or a gateway verifies kills without
  trusting a node ([Verifying kill sporks](#verifying-kill-sporks)).
- **Developers and reviewers**: why every rule exists
  ([Design and rationale](#design-and-rationale)), how the switch is built and
  how to add a bit ([Developers](#for-developers)).

Introduced in Omega Core 0.21.0 (protocol 70236).

---

## Contents

1. [What a kill can and cannot do](#what-a-kill-can-and-cannot-do)
2. [How it works](#how-it-works)
3. [Spork keys: who can kill, freeze and veto](#spork-keys-who-can-kill-freeze-and-veto)
4. [Spork values](#spork-values)
5. [Catalogue of groups and bits](#catalogue-of-groups-and-bits)
6. [For node operators](#for-node-operators)
7. [For spork key holders](#for-spork-key-holders)
8. [Timing rules](#timing-rules)
9. [Verifying kill sporks](#verifying-kill-sporks) (for app and gateway developers)
10. [Troubleshooting](#troubleshooting)
11. [Known limits](#known-limits)
12. [Design and rationale](#design-and-rationale): why every rule is as it is
13. [For developers](#for-developers)

---

## What a kill can and cannot do

A kill **only drops, refuses or skips work** on the node that obeys it:

- an RPC returns `disabled by network kill switch: <GROUP>.<bit>` (error code
  `-1`) before its handler runs;
- a P2P message is ignored silently;
- a transaction is refused by the mempool with reject reason
  `killswitch-<GROUP>.<bit>` (`sendrawtransaction` error code `-26`);
- a local job (a scan, a ZMQ notification, an update check) is skipped;
- a GUI action shows the same "disabled by network kill switch" message.

A kill **never**:

- **changes block or transaction validity.** No kill check is reachable from
  block validation, so a kill cannot split the chain. Blocks containing
  transactions that the mempool refuses stay valid; miners that obey the kill
  simply leave them out. `test/lint/lint-killswitch.sh` (part of
  `test/lint/lint-all.sh`) enforces this.
- **bans or disconnects a peer.** Killed messages are dropped with no
  misbehaviour score. Mempool kills use a reject class that is never
  punished.
- **deletes data.** Stored messages, indexes, wallets and `governance.dat` are
  left alone. A paused feature resumes from where it was.
- **lasts for ever.** Every kill expires at most 168 hours (7 days) after it was
  signed. It must be signed again to continue.
- **moves funds.** No kill can spend, lock or redirect coins. The strongest
  wallet effect is refusing to *create* new sends, and that needs two keys (see
  [Freeze bits](#freeze-bits-two-keys)).

These always keep working whatever is killed:

| Kind | Never killed |
|------|--------------|
| RPC | `getkillswitch`, `spork`, `sporkupdate`, `sporksign`, `sporkrelay`, `stop`, `help`, `getblockchaininfo`, `getnetworkinfo`, `getblockcount`, `getblocktemplate`, `generatetoaddress`, `generatetodescriptor`, `generateblock`, `submitblock`, `submitheader`, `getmininginfo`, `prioritisetransaction` |
| P2P | `version`, `verack`, `ping`, `pong`, `addr`, `addrv2`, `sendaddrv2`, `getaddr`, `inv`, `getdata`, `notfound`, `tx`, `block`, `cmpctblock`, `getblocktxn`, `blocktxn`, `headers`, `getheaders`, `headers2`, `getheaders2`, `sendheaders`, `sendheaders2`, `sendcmpct`, `getblocks`, `spork`, `getsporks`, `mnauth`, `ssc`, `clsig`, `islock`, `isdlock`, and all LLMQ `q*` messages |
| Other | block production and relay, normal transaction relay, sporks themselves |

The unit tests (`never_disable_lists` in `src/test/killswitch_tests.cpp`)
check that no entry of these lists ever appears in a kill table.

---

## How it works

```
 key holder                         every 0.21.0 node
 ----------                         -----------------
 encode.py  ->  value
 sporkupdate SPORK_OMEGA_KILL_<G>   spork message received
      |                                  |  signature checked (unknown key: ban)
      |  signed spork message            |  stored per signer (latest wins)
      +------------ P2P relay ---------> |  saved in sporks.dat
                                         v
                              kill switch snapshot rebuilt
                              (per group: valid, unexpired, not vetoed,
                               freeze bits need two keys,
                               then minus -killswitchignore,
                               plus -killswitchforce)
                                         |
                         hooks read the snapshot (lock-free)
                         RPC dispatch, P2P handlers, mempool, SMSG, Qt, ZMQ
```

- There are **twelve groups**, one spork each: `SPORK_OMEGA_KILL_<GROUP>`,
  IDs 10100 to 10111. Each group has up to 48 bits; each bit switches off one
  feature. IDs 10100 to 10199 are reserved for the kill switch; 10199 is the
  [veto](#veto-three-or-more-keys).
- A spork holds one 64-bit value: the bits to kill and a time to live. See
  [Spork values](#spork-values).
- Each spork key's **latest message** is stored separately. A key can only
  replace its own message, with a newer one.
- Every node rebuilds its kill snapshot when a kill spork arrives, when one is
  signed locally, at startup after `sporks.dat` is loaded, and lazily when a
  kill reaches its expiry. Hooks then read the snapshot without taking locks.
- Kill sporks are relayed and served only to peers at protocol 70236 or later
  (on mainnet), so older nodes never see them.
- A node that was offline catches up on connect: peers send all their sporks
  (`getsporks`), and expiry is recomputed from each message's signing time.
- Kill sporks are **not** read through the normal spork API: `spork show`,
  `spork active`, `IsSporkActive` and `GetSporkValue` ignore IDs 10100 to 10199.
  Use `getkillswitch`.

---

## Spork keys: who can kill, freeze and veto

The network's spork keys are listed in `src/chainparams.cpp`
(`vSporkAddresses`). Mainnet has three keys from 0.21.0, so the veto is active
and consensus sporks need two of them. Testnet and devnet share their own set
of three keys with the same rules; regtest has one key. `getkillswitch` shows them under `"keys"`, in configured
order, with an index starting at 0. On regtest and devnet they can be replaced with
`-sporkaddr` (in the order given) and `-minsporkkeys`. Setting either on
mainnet replaces the built-in keys and signer threshold, so the node may apply
kills, freezes and vetoes differently from the network: startup warns (it does
not refuse).

Kill sporks use their own rules, separate from the consensus sporks:

| Rule | 1 key | 2 keys | 3 keys |
|------|-------|--------|--------|
| Ordinary kill bit applies when set by | the key | either key | any key not vetoed |
| [Freeze bit](#freeze-bits-two-keys) applies when set by | the key | both keys | two keys not vetoed |
| [Veto](#veto-three-or-more-keys) | none | none | a key named by both other keys is vetoed |
| Consensus sporks (2, 3, 9, 17, 19, 21, 23) need | 1 | 2 | `nMinSporkKeys` (2 means two of three) |

### Ordinary bits: any one key

The live mask of a group is the **OR** of the masks of every key's valid,
unexpired, non-vetoed message. Consequences:

- Any one key can add a kill quickly in an emergency.
- A key **cannot remove a kill set by another key**. Lifting a kill needs every
  key that set it to sign 0 (or the kill expires).
- Each key's kill expires on its own, from its own signing time.

### Freeze bits: two keys

Some bits could freeze users' money or masternodes. They apply only when **two
keys** (or the single key, on a one-key network) set the same bit in live,
non-vetoed messages:

| Bit | What it would freeze |
|-----|----------------------|
| `WALLET_RPC.send` | every spend the node wallet builds (send RPCs, the Qt send dialog, paid messages, anchors, ProTx and PSBT funding) |
| `WALLET_RPC.sendraw` | `sendrawtransaction` |
| `WALLET_RPC.protx` | ProTx register, update and revoke RPCs |
| `WALLET_RPC.psbt` | PSBT wallet RPCs |
| `WALLET_RPC.key_io` | key import and export RPCs |
| `MEMPOOL_SPECIAL.prouprev` | relay of ProTx revocations |
| `APP.wallet_send` | sending from the Omega app |
| `APP.escrow` | app escrow actions |

One stolen key therefore cannot freeze wallets. `getkillswitch` shows
`"min_keys": 2` for these bits. Lifting needs only one of the two keys to sign
0, because the bit then falls below two keys. `-killswitchforce` still freezes
a bit locally on one node without any key.

### Veto: three or more keys

The veto lets the honest key holders switch off a stolen key without a new
release.

- The veto spork is `SPORK_OMEGA_KILL_VETO` (ID 10199). Its value names keys by
  index.
- With **three or more keys**, a key that **every other key** names is
  vetoed. With three keys, both other keys must name it.
- A vetoed key's kill messages are ignored entirely: its ordinary bits and its
  share of freeze bits. Nothing is killed in its place: a dispute between keys
  ends with **less** killed, never more (fail-open).
- A veto **does not expire**. It stays until one of the vetoing keys lifts it
  on the veto spork, or until a release changes the key set (the key epoch, see
  below). An attacker who keeps renewing kills gains nothing.
- A key naming itself has no effect; that bit is ignored.
- The vetoed key cannot lift the veto. It can only change its own veto message.
- With one or two keys the veto spork is stored and shown, but has no effect.
  With two keys, a veto would let a thief cancel the owner's kills.
- An active veto appears in the warnings: `Kill switch spork key vetoed: 2 (<address>)`.
- A vetoed key cannot change the warnings either: its invalid kill or veto
  values raise no `Invalid kill switch spork value ignored`.
- **Never sign a veto on mainnet as a drill.** A veto has no expiry; rehearse
  on testnet or regtest only.

Vetoes do not affect consensus sporks. A stolen key alone cannot change those
when `nMinSporkKeys` is 2 or more.

---

## Spork values

Use `contrib/killswitch/encode.py` to build and check values; it refuses
anything a node would ignore.

### Kill value (IDs 10100 to 10111)

```
bits  0..47   kill mask: bit i kills bit i of the group
bits 48..55   time to live in hours, 1..168
bits 56..63   must be 0
value 0       lift: this key kills nothing in the group
```

Expiry is `time signed + ttl * 3600`. A value with a ttl outside 1 to 168, a ttl
with an empty mask, or high bits set is **invalid**: nodes ignore it (as if
0) and show `Invalid kill switch spork value ignored` in their warnings.
`sporkupdate` refuses invalid values before signing.

Examples:

| Value | Meaning |
|-------|---------|
| `0` | lift |
| `47287796087390224` (`0x00a8000000000010`) | bit 4 for 168 h (`SMSG_NET.show`, 7 days) |
| `6755399441055750` (`0x0018000000000006`) | bits 1 and 2 for 24 h |
| `562949953421311` (`0x0001ffffffffffff`) | every bit for 1 h |

### Veto value (ID 10199)

```
bits  0..47   key indices: bit i names key i ("keys" in getkillswitch)
bits 48..55   key epoch: getkillswitch "key_epoch" (0 for the 0.21.0 keys)
bits 56..63   must be 0 (a veto has no time to live)
epoch only    lift: this key vetoes nobody (0 is the lift in epoch 0)
```

Key indices only mean something for one key set. The key epoch
(`CChainParams::SporkKeyEpoch()`) is raised by every release that changes the
spork keys; a veto naming another epoch is **stale**: nodes ignore it without a
warning, and `getkillswitch` shows it with `"state": "stale"`. A rotation
therefore voids every veto signed for the old keys, so an old veto can never
name the replacement key that took a vetoed key's index.

A value that names an index with no key, or sets bits 56 to 63, is invalid and
ignored. With three keys in epoch 0, `4` names key 2, `1` names key 0, `5`
names keys 0 and 2; in epoch 1 the same vetoes are `281474976710660`
(`0x0001000000000004`) and so on (`encode.py --veto 2 --epoch 1`).

### encode.py

Run it with `python3 -I contrib/killswitch/encode.py`.

| Command | Prints |
|---------|--------|
| `encode.py --list` | every group, spork ID and bit; freeze bits are marked |
| `encode.py SMSG_NET show` | kill `SMSG_NET.show` for 168 h |
| `encode.py TROLLBOX send paid --ttl 24` | two bits for 24 h |
| `encode.py SMSG_NET --lift` | `0` for the group |
| `encode.py WALLET_RPC send` | a freeze bit, with a note that a second key must sign it too |
| `encode.py --decode 47287796087390224 SMSG_NET` | `mask 000000000010, ttl 168 h`, `bits: SMSG_NET.show` |
| `encode.py --veto 2 --signer 0` | veto naming key 2, to be signed by key 0 |
| `encode.py --veto-lift` | `0` for the veto spork |
| `encode.py --decode-veto 4` | `vetoes key(s): 2` |

Each command ends with the `omega-cli sporkupdate ...` line to run on the
signer node. `--keys N` sets the number of spork keys (default 3) for veto
checks. `encode.py` warns for broad bits (`SMSG_NET.all`,
`MEMPOOL_SPECIAL.proupserv`), for freeze bits, for a self-veto and when a veto
cannot take effect (fewer than three keys).

---

## Catalogue of groups and bits

Bits not listed are reserved: setting them has no effect today, and newer
releases may give them a meaning.

### `SMSG_NET` (10100): secure messaging P2P

| Bit | Name | Stops | Still works |
|-----|------|-------|-------------|
| 0 | `all` | all SMSG P2P messages, in and out | the local message database. Last resort |
| 1 | `recv_free` | accepting free (v2) messages from peers | paid and topic messages |
| 2 | `recv_paid` | accepting paid (v3) messages, including the funding lookup | free and topic messages |
| 3 | `inv` | processing peers' `smsgInv` | serving peers |
| 4 | `show` | answering `smsgShow` | receiving |
| 5 | `have` | processing `smsgHave` | serving |
| 6 | `want` | answering `smsgWant` (sending message data) | receiving |
| 7 | `msg` | processing `smsgMsg` bodies | serving |
| 8 | `match` | processing `smsgMatch` | everything else |
| 9 | `peer_control` | processing `smsgIgnore` and `smsgDisabled` | everything else |
| 10 | `announce` | this node's own bucket announcements; the node becomes a leaf | receiving |

`smsgPing` and `smsgPong` have no bit of their own, because the SMSG handshake
needs them. Use `all`.

Each connection sends its handshake once. A handshake message dropped by `all`
is remembered for that connection: after the lift this node answers the peer's
dropped `smsgPing`, and pings again if its own `smsgPong` was dropped. Peers that
connected during the kill then exchange messages without reconnecting
(`feature_killswitch_smsg_handshake.py`, both directions).

#### Receive kills and sync traffic

SMSG nodes sync by comparing hourly buckets. When a peer's bucket changes (a new
message, or a new connection), the peer lists every message token in it
(`smsgHave`) and this node asks (`smsgWant`) for the ones it lacks.

A receive kill drops messages before they are stored, so the killed node never
has them, and without help it would ask for **every** dropped message again on
each change: 1, then 2, then 3 messages, and so on, per peer.

To prevent this, the node remembers the token of each message dropped by a
receive kill and leaves it out of `smsgWant` while the bit that dropped it is
still killed:

- Tokens are kept per kind (free, paid, topic), so lifting `recv_paid` lets paid
  messages be fetched again while free ones stay suppressed.
- At most 65 536 tokens are kept, and only for messages inside the retention
  window. The dropped messages are not validated (that is what the kill
  avoids), so a peer could fill the list with junk; once it is full, new drops
  are simply requested again, as without the filter.
- Expired tokens are pruned by the SMSG maintenance thread. All are forgotten as
  soon as no receive bit is killed.
- After the lift, the messages are fetched on the same connections (see below).

#### After a lift: buckets announced again

A node announces each bucket to a peer once, and again only when the bucket
changes. An announcement or message dropped by a kill would otherwise wait for
the next change in that hour's bucket, or a reconnection.

So whenever a bit of `SMSG_NET` or `ROOMS` stops being killed (lift, expiry or
veto), the node announces every bucket to every peer again, 1 minute and again
10 minutes after its own lift. Peers apply the lift a little later (spork relay,
clock differences for an expiry), which is why there are two rounds. A node
that keeps the bit live with `-killswitchignore` or `-killswitch=0` does the same
when the network lifts it (or the kill expires), because its peers dropped its
traffic.

Only the sender can repair the gap: a node pulls a bucket when a peer announces
more than it holds. Messages from peers running an older version, or from a
peer whose lift comes more than about 9 minutes after this node's (clock
skew on an expiry), still wait for a bucket change or a reconnection.

Each round costs one `smsgInv` per peer (16 bytes per non-empty bucket, about
12 KB for the whole retention window). For every bucket that differs, the peer
then fetches the token list (`smsgHave`, up to about 256 KiB) and the missing
messages, as on a new connection. `feature_killswitch_smsg_reannounce.py` checks
it for `inv` and `recv_free`; `feature_killswitch_smsg.py` checks the
reconnection path in both directions.

### `SMSG_LOCAL` (10101): secure messaging on this node

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `scan` | decrypt attempts on incoming messages; they are still stored and relayed. After the lift, `smsgscanbuckets` processes them |
| 1 | `send` | `smsgsend` and direct sends (the trollbox has its own bits) |
| 2 | `send_anon` | anonymous sends, `smsgsendanon` |
| 3 | `import` | `smsgimport` |
| 4 | `paid_fund` | `smsgfund` and funding of paid messages |
| 5 | `block_scan` | public key extraction when a block is connected (local index only; `smsgscanchain` recovers it) |
| 6 | `chain_scan` | `smsgscanchain` |
| 7 | `bucket_scan` | `smsgscanbuckets` |
| 8 | `zmq_hash` | ZMQ `hashsmsg` notifications |
| 9 | `zmq_raw` | ZMQ `rawsmsg` notifications |
| 10 | `key_io` | `smsgimportprivkey`, `smsgdumpprivkey`, `smsgremoveprivkey` |
| 11 | `destructive` | `smsgpurge`, `smsgclearbuckets`, `smsg` with `{"delete": true}`, `smsginbox` and `smsgoutbox` in `clear` mode (positional or named parameters), and Delete and Purge in the Qt Messages page |
| 12 | `qt_messages` | sending from the Qt Messages page (reading still works) |
| 13 | `read` | decrypting stored messages for reading: `smsginbox`, `smsgoutbox`, `smsgview` and the Qt inbox, outbox and trollbox views (they show the kill message instead; messages already shown stay). Use it with `scan` for a decrypt bug, because stored messages are decrypted again whenever they are read |

### `TROLLBOX` (10102)

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `store` | decrypting, storing and showing trollbox messages (they are still relayed) |
| 1 | `send` | `trollboxsend` and trollbox sends from the GUI |
| 2 | `paid` | paid trollbox messages |
| 3 | `list` | `trollboxlist` |

### `ROOMS` (10103)

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `recv_topic` | accepting topic (v4) messages from peers |
| 1 | `topic_scan` | decrypt attempts with topic keys |
| 2 | `topic_index` | topic index writes |
| 3 | `getmessages` | `smsggetmessages` |
| 4 | `subscribe` | `smsgsubscribe`, `smsgunsubscribe`, `smsgjoinroom` |
| 5 | `create` | `smsgcreateroom`, `smsgregistername`, `smsgupdatename`, `smsgadminname` |
| 6 | `room_read` | `smsglistrooms`, `smsggetroominfo`, `smsgnameinfo`, `smsglistnames` |

Bit 7 is reserved: the room index has no catch-up after skipped blocks, so it
cannot be paused safely. For the same reason nothing pauses the room name
index: bits 5 and 6 stop the name RPCs only, and blocks keep being indexed.

`smsgbucketindex` and `smsgbucketmessages` are reviewed as not killable.
`smsgbucketmessages` returns stored messages still encrypted, the same bytes
any SMSG peer receives; the kill for DM relay is the gateway's
(`GATEWAY` `messages_read`).

### `ANCHOR` (10104): message anchoring

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `queue` | `anchormsg` |
| 1 | `commit` | `anchorcommit` |
| 2 | `autocommit` | automatic anchor commits (the queue is kept and committed after the lift) |
| 3 | `verify` | `verifymsg`, `getmsgproof` |

### `P2P_SERVICES` (10105): services for light clients

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `bloom` | `filterload`, `filteradd`, `filterclear` and serving filtered blocks (`merkleblock`). A filter a peer loaded before the kill is not evaluated: that peer gets no transaction announcements while the kill lasts. The `NODE_BLOOM` service flag stays set |
| 1 | `cfilters` | BIP157 `getcfilters`, `getcfheaders`, `getcfcheckpt` |
| 2 | `mempool_msg` | answering `mempool` |
| 3 | `mnlistdiff` | answering `getmnlistd` |
| 4 | `qrotation` | answering `getqrinfo` |
| 5 | `legacy_txlock` | legacy `ix` transaction lock requests |

### `MEMPOOL_SPECIAL` (10106): special transactions in the mempool

Mempool policy only: blocks containing these transactions stay valid. Applies to
transactions from peers and from local RPCs. Transactions already in the mempool
when a `MEMPOOL_SPECIAL` or `MEMPOOL_SCRIPT` bit is killed are removed (with their
descendants) by a task that runs every 30 seconds, so mining nodes stop
including them; the run-time `large_elements` check is applied at admission only.
The task walks the mempool only when a bit of these groups is killed that was
not killed at its last run, or when one of them was lifted since (a bit lifted
and engaged again in between). While the kill state stays the same nothing new
can match, because admission already refuses it, so an engaged kill does not
hold `cs_main` for a mempool walk every 30 seconds.

| Bit | Name | Refuses | Note |
|-----|------|---------|------|
| 0 | `smsg_room` | type 8 (room registration) | |
| 1 | `proreg` | type 1 (ProRegTx) | |
| 2 | `proupserv` | type 2 (ProUpServTx) | broad: also blocks masternodes reviving from PoSe bans |
| 3 | `proupreg` | type 3 (ProUpRegTx) | |
| 4 | `prouprev` | type 4 (ProUpRevTx) | freeze bit: needs two keys |
| 5 | `mnhf` | type 7 (MNHF signal) | |

### `MEMPOOL_SCRIPT` (10107): script and size policy

| Bit | Name | Refuses |
|-----|------|---------|
| 0 | `large_elements` | transactions with any push larger than 520 bytes in an input or output script, or whose input scripts build a stack element larger than 520 bytes while they run (`OP_CAT`, `OP_NUM2BIN`). The second check runs the input scripts again without the large-element flag, only while the bit is killed. Since 0.21.0 items over 520 bytes are never standard (and invalid from block 3,580,000), so on 0.21.0 this bit only matters if a later release makes them standard again |
| 1 | `big_tx` | transactions larger than 100 000 bytes |

Bits 2 (`checkdatasig`) and 3 (`schnorr`) are reserved until their policy flag
has been reviewed.

### `WALLET_RPC` (10108): wallet

**Every bit in this group is a freeze bit and needs two keys.**

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `send` | `sendtoaddress`, `sendmany`, `instantsendtoaddress`, the Qt send dialog, and every other spend the wallet builds (paid messages, anchors, ProTx and PSBT funding: checked where the wallet creates a transaction) |
| 1 | `sendraw` | `sendrawtransaction` |
| 2 | `protx` | `protx register*`, `protx update_*`, `protx revoke` (`protx list`, `info` and `diff` keep working) |
| 3 | `psbt` | `walletprocesspsbt`, `walletcreatefundedpsbt` |
| 4 | `key_io` | `importprivkey`, `importwallet`, `importelectrumwallet`, `importmulti`, `upgradetohd`, `dumpprivkey`, `dumpwallet`, `dumphdinfo` |

`key_io` does not stop `backupwallet` or the Qt **Backup Wallet** menu, by
design. A backup copies the whole wallet file with its keys (encrypted only if
the wallet is encrypted), and it must stay available during any incident: it may
be what the owner needs before upgrading or restoring. Keeping backups safe, and
keeping wallet RPC access closed, is the wallet owner's responsibility. Anyone
who can call wallet RPCs already controls the wallet.

### `QT` (10109): desktop wallet

| Bit | Name | Stops |
|-----|------|-------|
| 0 | `update_check` | the GitHub release check, and hides a download link already shown |
| 1 | `mn_wizard` | the masternode wizard |
| 2 | `uri_handler` | `omega:` URI and payment request handling |

### `GATEWAY` (10110) and `APP` (10111)

The daemon does not act on these groups. It reports them in `getkillswitch` for
omegagateway and the Omega app, which enforce them. Both verify every kill
themselves against pinned spork keys (see
[Verifying kill sporks](#verifying-kill-sporks)): the gateway for its GATEWAY
routes, and the app for APP bits, whether they come from its own daemon or from
a gateway's `/health`, which passes the signed messages on.

| `GATEWAY` bit | Name | | `APP` bit | Name |
|---------------|------|-|-----------|------|
| 0 | `send` | | 0 | `wallet_send` (freeze bit) |
| 1 | `trollbox_send` | | 1 | `escrow` (freeze bit) |
| 2 | `new_sessions` | | 2 | `marketplace_publish` |
| 3 | `ws` | | 3 | `marketplace_browse` |
| 4 | `pubkey` | | 4 | `dm_send` |
| 5 | `rooms_read` | | 5 | `dm_read` |
| 6 | `messages_read` | | 6 | `room_send` |
| 7 | `trollbox_read` | | 7 | `room_create` |
| | | | 8 | `trollbox_read` |
| | | | 9 | `trollbox_send` |
| | | | 10 | `anchor` |
| | | | 11 | `shared_mode` |
| | | | 12 | `zmq_push` |

---

## For node operators

You do not need to do anything for the kill switch to work: it is on by
default and obeys the network's spork keys.

### Seeing what is killed

- **`getnetworkinfo`** `"warnings"`, the **Qt alert bar** and `-alertnotify`
  show `Network kill switch active: <GROUP>.<bit>, ...` while anything is killed,
  plus any veto or invalid value. Expiry is checked every 30 seconds, so the
  warning also clears for bits the daemon never checks itself (`GATEWAY`, `APP`).
- **`debug.log`** logs one line per change:
  `killswitch: TROLLBOX mask 000000000000 -> 000000000008 (network ..., forced ..., ignored ...)`.
- **`getkillswitch`** shows everything:

```
$ omega-cli getkillswitch
{
  "enabled": true,                  // false with -killswitch=0
  "adjusted_time": 1800000000,      // time used for expiry
  "signing": {                      // how this network signs sporks
    "network": "main", "scheme": "message", "message_magic": "DarkCoin Signed Message:\n"
  },
  "keys": [                         // spork keys, in index order
    { "index": 0, "address": "o...", "key_id": "<40 hex>", "vetoed": false },
    ...
  ],
  "veto_active": true,              // 3 or more keys
  "vetoes": [                       // veto messages held, per signer
    { "signer": "o...", "value": 4, "time_signed": ..., "keys": [2], "state": "active",
      "proof": { ... } }
  ],
  "groups": {
    "TROLLBOX": {
      "spork_id": 10102,
      "signers": [                  // each key's latest message for this group
        { "signer": "o...", "vetoed": false, "value": ..., "value_hex": "...",
          "time_signed": ..., "mask": "000000000008", "ttl_hours": 168,
          "expires": ..., "expires_iso": "...", "state": "active",
          "proof": {                // see "Verifying kill sporks"
            "raw": "<hex>", "sighash": "<64 hex>", "signature": "<base64>",
            "message": "<id><value><time>" } }
      ],
      "network_mask": "000000000008",   // live network kills
      "forced_mask": "000000000000",    // -killswitchforce
      "ignored_mask": "000000000000",   // -killswitchignore
      "effective_mask": "000000000008", // what this node obeys
      "expires": ...,                    // next expiry, when network_mask is not 0
      "bits": [
        { "bit": 3, "name": "list", "min_keys": 1, "killed": true, "source": "network" },
        ...
      ]
    },
    ...
  },
  "unknown": {}                     // other IDs in 10100..10199, reported raw
}
```

A signer's `state` is `active`, `expired`, `lifted` (value 0) or `invalid`.
A bit's `source` is `network`, `forced`, `ignored` or `none`.

### Overriding the network

Each option takes `<GROUP>.<bit>` names as printed by `encode.py --list`. An
unknown name stops the node at startup, so a typo never goes unnoticed.

| Option | Effect |
|--------|--------|
| `-killswitch=0` | ignore every network kill. `-killswitchforce` still applies |
| `-killswitchignore=<GROUP.bit>` | ignore one network bit; repeat for more |
| `-killswitchforce=<GROUP.bit>` | kill one feature on this node only, with no expiry; repeat for more |

Example `omega.conf`:

```
# Keep the trollbox readable here even if the network kills the list
killswitchignore=TROLLBOX.list
# This node never runs the masternode wizard
killswitchforce=QT.mn_wizard
```

When to override:

- **A kill you believe is malicious** (for example from a stolen key before
  the other key holders veto it): `-killswitchignore` the affected bits, or
  `-killswitch=0`, and restart.
- **A feature you never want on your node**: `-killswitchforce`. This works
  even with `-killswitch=0`.
- **Testing a kill locally** before asking for a network kill:
  `-killswitchforce` on a test node.

Overrides need a restart. They are local: they change nothing for your peers.

---

## For spork key holders

### Before an incident

- Keep each key offline, at its own location, in its own encrypted wallet.
  Never put a spork key in `omega.conf` on an always-on node, and never keep two
  keys on the same machine.
- Keep the signing machine's clock synchronised (NTP). Kill sporks dated more
  than 10 minutes ahead are held by every node until they are within 10 minutes,
  so a fast clock delays the kill (and blocks a later lift by the same key).
- Rehearse on testnet or devnet: sign, check, lift, veto. Never rehearse a
  veto on mainnet.
- Prefer **offline signing** (below): the key never touches a machine that is
  online.

### Choosing what to kill

1. Find the narrowest bit that stops the bug. `encode.py --list` shows them all.
2. Prefer one bit to a group, and a short ttl you can renew to a long one.
3. Avoid broad bits (`SMSG_NET.all`, `MEMPOOL_SPECIAL.proupserv`) unless
   nothing narrower works.
4. For SMSG receive bugs, `SMSG_NET.recv_free`, `recv_paid` and
   `ROOMS.recv_topic` are the narrow choice: peers keep relaying and serving
   everything else. Do not add `SMSG_NET.want` to them: network-wide, `want`
   stops every node from serving message data. See
   [Receive kills and sync traffic](#receive-kills-and-sync-traffic).
5. For a freeze bit, arrange for a second key holder to sign the same bit.

### Signing a kill

On a 0.21.0 node that is synced and connected:

```
# 1. Start the signer with the key, for this ceremony only
omegad -sporkkey=<WIF> -daemon

# 2. Build the value
python3 -I contrib/killswitch/encode.py TROLLBOX list --ttl 24
#   value 6755399441055752 (0x0018000000000008)
#   kills: TROLLBOX.list for 24 h
#   omega-cli sporkupdate SPORK_OMEGA_KILL_TROLLBOX 6755399441055752

# 3. Sign and broadcast
omega-cli sporkupdate SPORK_OMEGA_KILL_TROLLBOX 6755399441055752
#   "success"

# 4. Check it locally and on another node
omega-cli getkillswitch | jq '.groups.TROLLBOX.effective_mask'
omega-cli getnetworkinfo | jq '.warnings'

# 5. Stop the signer and restart it without -sporkkey
omega-cli stop
```

`sporkupdate` prints `"success"` when it signed. Otherwise it fails with an
error giving the reason (invalid value, signing failure, or a signing time that
would fall outside the 10-minute window), and nothing was signed.

### Signing offline (sporksign and sporkrelay)

The key can stay on a machine that is never connected:

```
# Offline machine: a node with no connections, started for the ceremony only
omegad -connect=0 -listen=0 -dnsseed=0 -sporkkey=<WIF> -daemon
omega-cli sporksign SPORK_OMEGA_KILL_TROLLBOX 6755399441055752
#   { "hex": "76270000...", "hash": "...", "spork_id": 10102, "value": ..., "time_signed": ..., "signer": "o..." }
omega-cli stop

# Carry only "hex" to an online node (no key there) and broadcast it
omega-cli sporkrelay 76270000...
```

- `sporksign` signs and stores the message on the offline node but never sends
  it. It refuses values nodes would ignore, like `sporkupdate`.
- `sporkrelay` checks the message with the rules peers apply (known spork, valid
  value, signed by a spork key of this network, not more than 10 minutes ahead
  of this node's time, a kill not already expired, newer than that key's message
  here), stores it and relays it. It needs no key. It also accepts `proof.raw`
  from `getkillswitch`, to re-broadcast a message.
- The offline machine's clock must be right: the message carries its signing
  time. `sporkrelay` refuses a message signed more than 10 minutes ahead, and a
  kill whose ttl has already run out.
- The offline node only knows its own earlier messages; sign each spork from the
  same offline node (or keep its `sporks.dat`) so a lift is always signed after
  the kill it replaces. `sporkrelay` reports `already has a message ... signed at
  or after` otherwise: sign again.

### Renewing and lifting

- **Renew** before expiry by signing the value again; the new signing time
  starts a new ttl.
- **Lift** by signing 0 for the group (`encode.py <GROUP> --lift`) with
  **every key that has a kill active** in that group. `getkillswitch` lists each
  signer's state. For a freeze bit, one of the two keys signing 0 is enough.
- A kill and its lift can be signed back to back: `sporkupdate` always signs at
  least one second after that key's previous message, so the lift is never
  mistaken for an old message.
- Changing a kill (adding or removing bits) means signing the whole new mask:
  each key's message replaces its previous one for the group.

### Freezing wallets (two keys)

1. Key holder 1 signs, for example, `encode.py WALLET_RPC send sendraw`.
2. `getkillswitch` now shows the message, but `killed` stays false and
   `min_keys` is 2.
3. Key holder 2 signs the same bits. The freeze applies on every node.
4. To unfreeze, either key holder signs `encode.py WALLET_RPC --lift`.

Only the bits both keys set are frozen. If key 1 sets `send` and `sendraw` and
key 2 sets only `send`, only `send` is frozen.

### A stolen key

If a key may be compromised:

1. **Veto it** (three or more keys). Each other key holder signs a veto naming
   the stolen key's index (from `getkillswitch` `"keys"`):

   ```
   python3 -I contrib/killswitch/encode.py --veto 2 --signer 0 --epoch <key_epoch>   # on key 0's signer
   omega-cli sporkupdate SPORK_OMEGA_KILL_VETO 4
   python3 -I contrib/killswitch/encode.py --veto 2 --signer 1 --epoch <key_epoch>   # on key 1's signer
   omega-cli sporkupdate SPORK_OMEGA_KILL_VETO 4
   ```

   (`4` is for epoch 0; `getkillswitch` shows `"key_epoch"`.)

   As soon as both vetoes reach a node, every kill from key 2 stops applying
   there, including its share of freeze bits. `getkillswitch` shows
   `"vetoed": true` for key 2 and the warnings name it.
2. **Tell operators**, in case the veto is slow to arrive: they can
   `-killswitchignore` the bits the stolen key killed.
3. **Re-sign any honest kills** that are still needed (the vetoed key's
   messages count for nothing, including kills it shared with you).
4. **Rotate the key** in the next release, the same way 0.21.0 rotated the
   old key: move it from `vSporkAddresses` to `vRetiredSporkAddresses` (its
   sporks are then dropped without banning the peers that relay them), put the
   replacement key in the same position of `vSporkAddresses` so every key keeps
   its index (veto values name keys by index), **raise the key epoch**
   (`nSporkKeyEpoch` in `chainparams.cpp`, `MainnetSporkKeyEpoch` in the
   gateway, `MAINNET_KEY_EPOCH` in the app) so every old veto becomes stale, and
   gate spork relay on the new protocol version so nodes that do not know the
   new key are never sent its sporks. Old vetoes stop applying once nodes run
   the release; nothing needs to be lifted.

To lift a veto, either vetoing key signs `encode.py --veto-lift --epoch
<key_epoch>`. The key's kills apply again at once if they are still live.

With two keys there is no veto: use step 2, wait for the kill to expire (at
most 7 days, renewable by the thief) and rotate the key in a release. One stolen
key out of two still cannot freeze wallets.

If **two keys** are stolen, the thieves can veto the honest key and kill
anything, including freeze bits, until a release changes the keys. Operators
can then protect themselves only with `-killswitchignore` or `-killswitch=0`.

---

## Timing rules

| Rule | Value |
|------|-------|
| Time to live | 1 to 168 hours, counted from the message's signing time |
| Expiry check | against the node's network-adjusted time (peers can shift it by at most 5 minutes) |
| Sporks dated in the future (every spork, since 0.21.0) | more than 10 minutes ahead: held without penalty (newest per spork and key) and accepted, relayed and applied once within 10 minutes (checked every 30 seconds) |
| Any spork dated more than 2 hours ahead | dropped, not held, no penalty (clocks differ between nodes; a penalty would let one message split honest peers) |
| Update pace | per spork and key: 3 updates at once, then one per minute; faster updates are held (newest only) and accepted as the pace allows. The node's own `sporkupdate`, `sporksign` and `sporkrelay` are not paced |
| Unknown spork IDs | IDs outside the known sporks and 10100 to 10199 are dropped without penalty, never stored or relayed |
| Signing time | `sporkupdate` / `sporksign` sign at `max(now, previous stored or held message of this key + 1 s)`; they refuse if that is more than 10 minutes ahead |
| Replacement | a key's message replaces its previous one only if its signing time is strictly later; the replaced message is no longer stored or served |
| Veto | no expiry; void when a release raises the key epoch |

Because the ttl counts from the signing time, a replayed old kill arrives
already expired, and an old lift can never override a newer kill from the same
key.

## Verifying kill sporks

`getkillswitch` includes a **proof** with every kill and veto message, so a
light client (the Omega app, omegagateway, a monitoring script) can check the
kill state itself instead of trusting the node it talks to.
`contrib/killswitch/verify.py` is the reference implementation, with no
dependencies:

```
omega-cli getkillswitch > a.json
python3 -I contrib/killswitch/verify.py --keys <addr0>,<addr1>,<addr2> a.json [b.json ...]
```

It exits 0 when every proof verifies and the recomputed masks match what the
first source reports, and 2 on a rejected proof or a mismatch.

### The proof object

| Field | Content |
|-------|---------|
| `raw` | the serialized spork message, exactly as sent on the P2P network: `nSporkID` (int32, little endian), `nValue` (int64 LE), `nTimeSigned` (int64 LE), then the signature as a compact-size length (always 1 byte, 65) followed by its bytes |
| `sighash` | the 32-byte digest the signature covers, in the byte order passed to ECDSA (not reversed) |
| `signature` | the 65-byte compact signature, base64 |
| `message` | message scheme only: the signed text |

A client must use **only `raw`** and recompute everything else. The other
fields, and the node's decoded `value`, `time_signed`, `signer`, `state`,
`mask` and `vetoed`, are conveniences for people and must not be trusted.

The top-level `signing` object says which scheme the network uses. A client
should hard-code the scheme of the network it is built for, not read it from
the node.

### Digest and signature

Let `id`, `value` and `time` be the three integers from `raw`, and `sig` its 65
signature bytes.

- **Message scheme** (regtest, devnet; mainnet before 0.21.0):

  ```
  text   = decimal(id) + decimal(value) + decimal(time)      e.g. "10102" + "47287796087390224" + "1800000000"
  digest = SHA256(SHA256( cs(25) + "DarkCoin Signed Message:\n" + cs(len(text)) + text ))
  ```

  `cs(n)` is the Bitcoin compact-size encoding (one byte for n < 253). This is the
  same digest as `signmessage` / `verifymessage` for `text`.

- **Hash scheme** (mainnet since 0.21.0, testnet):

  ```
  digest = SHA256(SHA256( int32_le(id) + int64_le(value) + int64_le(time) ))
  ```

- **Signer:** the compact signature recovers a public key from `digest`:
  `sig[0]` is `27 + recid` plus 4 when the key is compressed; `sig[1..33]` is r and
  `sig[33..65]` is s (big endian). The key id is `RIPEMD160(SHA256(pubkey))`
  with the pubkey serialized compressed or uncompressed according to that flag.
  The message is genuine if the key id is one of the client's **pinned** keys.

Test vectors (shared by `src/test/killswitch_tests.cpp` and
`contrib/killswitch/test_verify.py`), for `id` 10102, `value` 47287796087390224,
`time` 1800000000:

| Scheme | Digest |
|--------|--------|
| message | `113ec231b92bef9ffbdee4b5868b415d433d226ffc76ff1e1af6683065b7750a` |
| hash | `cd7fb1b34c27f0da7cb4e278f8acf87c3c47164150c16a26fd4bf9171c6cf25a` |
| message, veto (`id` 10199, `value` 4) | `55737e964e526a8e93c0994d3e4a660588dbd16f7dc692ffa0486b475bf96113` |
| hash, veto (`id` 10199, `value` 4) | `d13142a6bddf69820da1fe7b2b7b9b17a7d637cacf6d1158188d98b50744543c` |

Mainnet moved to the hash scheme with the 0.21.0 key set: the message scheme
signs the same bytes as `signmessage` for an undelimited decimal text, so a
`signmessage` signature over a suitable text would be a valid spork, and one
text can split into id, value and time more than one way.

Key ids are written in byte order (as `key_id` in `getkillswitch`). Note that
`uint160::GetHex()` strings, as in some test comments, are byte-reversed.

### Pinned keys

The client ships with the network's spork addresses (or 20-byte key ids, or
public keys) **in index order**, and the **key epoch**: veto values name keys by
index for one epoch. It never takes the key list or the epoch from a node. When
a release rotates a key, the client needs an update too (keys and epoch).

A client should ignore messages signed more than 10 minutes ahead of its own
clock, as nodes do: kept, such a message would outrank every later lift from the
same key. `verify.py` uses this machine's clock unless `--now` is given; it
never takes the time from the source it is checking.

| Client | Where the keys are pinned |
|--------|---------------------------|
| Omega app | `KillSwitchTrust.MAINNET` (core-network), mainnet addresses |
| omegagateway | `killswitch.MainnetSporkPubKeys` (built in), or `[killswitch] spork_pubkeys` with `network` for other networks |
| `contrib/killswitch/verify.py` | `--keys` |

A public key pins the same identity as its address only in the form the
signature uses: a compressed key matches signatures with the compressed flag,
as in the daemon.

### Computing the state

After verifying, a client applies the same rules as the daemon:

1. **Merge sources.** For each spork id and key, keep the verified message with
   the **largest `time`** across every source and every poll. Never let an older
   message replace a newer one. One honest source is then enough to see a lift
   that a dishonest source hides, and to stop it replaying a lifted kill.
2. **Vetoes** (three or more pinned keys only): decode each key's veto value
   (bits 0 to 47, index below the number of keys, bits 48 to 63 zero; otherwise
   ignore it). A key named by every other key is vetoed; a key's bit for itself
   does not count.
3. **Per group**, over the non-vetoed keys: decode each value (ttl 1 to 168,
   non-empty mask, bits 56 to 63 zero; otherwise ignore it) and keep it while
   `time + ttl * 3600 > now`, using the client's own clock.
   - Ordinary bits: killed if any key sets them.
   - Freeze bits: killed only if `min(2, number of keys)` keys set them.
4. Apply local choices last (the app's own overrides, if any).

### What verification does and does not protect against

| A dishonest node | With verification |
|------------------|-------------------|
| invents a kill | rejected: no pinned key signed it |
| alters a value, time or bits | rejected: the signature no longer recovers a pinned key |
| reports a freeze or veto with only one key's message | not applied: the rules are recomputed from verified messages |
| replays an old kill that was lifted | defeated by newest-wins merging, as soon as any source or earlier poll had the lift |
| hides a kill, a lift or a veto | **not detectable from that source alone**; other sources restore it. A source that later omits a message it showed before changes nothing: the client keeps it |
| lies about the time | not used: expiry uses the client's clock |

---

## Troubleshooting

| Symptom | Cause and fix |
|---------|---------------|
| `sporkupdate` returns `Invalid kill switch value` or `Invalid veto value` | Build the value with `encode.py`. A kill value needs a ttl; a veto value has none and may only name existing keys |
| `sporkupdate` fails with `signing failed` or `would be signed … ahead` | Not signed: `-sporkkey` missing or not a spork key, or the previous message of this key is dated too far ahead (retry once the clock has passed it) |
| The kill is active on the signer but not elsewhere | Signer's clock more than 10 minutes fast (fix NTP, sign again); signer not connected to 0.21.0 peers; or the bit is a freeze bit and only one key signed it |
| A freeze bit shows the message but `killed` is false | It needs a second key (`min_keys` 2), or the other key is vetoed |
| A veto has no effect | Fewer than three keys (`veto_active` false), or not every other key names the key yet |
| `Invalid kill switch spork value ignored` in the warnings | A key signed a value nodes cannot decode. That key's message counts as 0 until it signs a valid value |
| A transaction refused during a mempool kill does not reappear after the lift | Peers that already announced it do not announce it again. It returns with the next peer that announces it, a wallet rebroadcast, or a block |
| SMSG token lists (`smsgHave`) still exchanged during a receive kill | Expected: the node's buckets differ from its peers', so each bucket change is still compared. Message bodies are not downloaded again (see [Receive kills and sync traffic](#receive-kills-and-sync-traffic)) |
| Node will not start: `Unknown kill switch bit` | A `-killswitchignore` or `-killswitchforce` name is wrong. Check `encode.py --list` |

---

## Known limits

- **Mempool kills are not consensus.** They stop relay and inclusion by miners
  that obey them, not the same transaction inside a block someone else mined.
  Nodes with different kill state have different mempools, so compact block
  reconstruction needs a few more round trips.
- **A client that skips verification trusts its source.** A node can report
  kills that are not there, or hide real ones. Clients should verify the proofs
  and merge sources as described in
  [Verifying kill sporks](#verifying-kill-sporks). Even then a source can
  *withhold* messages; only another, honest source can make up for that.
- **SMSG receive kills** keep the node's buckets out of step with its peers.
  Message bodies are not fetched again, but bucket comparisons (16 bytes per
  message) still run whenever a peer's bucket changes. See
  [Receive kills and sync traffic](#receive-kills-and-sync-traffic).
- **Freeze bits and vetoes** cannot stop a node operator who uses
  `-killswitchignore` or `-killswitch=0`. That is by design: operators always
  have the last word on their own node.

---

## Design and rationale

This section explains **why** the kill switch behaves as it does: every rule,
the reason for it, and where it lives in the code. Read it before changing any
of them.

### Principles

Every rule below follows from these eight.

1. **Disable first, patch second.** When a bug is found in live code, the
   fastest safe action is to stop that code path everywhere, then ship a fix.
   A release takes days to reach most nodes; a spork takes minutes.
2. **Minimum disability.** Each kill switches off the smallest possible piece:
   one P2P handler, one message version, one RPC family, one GUI action. Twelve
   small groups, not a few big switches, so a kill never takes more than the
   bug needs.
3. **Never consensus.** No kill can change which blocks or transactions are
   valid. A switch that touched validity could split the chain, which is worse
   than almost any bug it could contain.
4. **Drop, never punish.** A kill only drops, refuses or skips work. It never
   bans or disconnects a peer and never deletes data. Peers that still run a
   killed feature are doing nothing wrong; data kept intact lets the feature
   resume exactly where it stopped.
5. **Every kill expires.** A forgotten kill, or one signed by a thief, lapses on
   its own. Keeping a kill needs a fresh signature at least every 7 days.
6. **Fail open on doubt.** Anything malformed, unverifiable, ambiguous or
   disputed kills **nothing**: invalid values, bad signatures, unknown keys,
   keys that veto each other, missing data, old software. A kill switch that
   fails closed would itself be an attack surface.
7. **Operators have the last word.** Every node can ignore any network kill or
   force any bit locally. The network proposes; each operator decides for
   their own node.
8. **Trust signatures, not nodes.** Clients (the app, gateways) accept a kill
   only when its signature by a pinned key checks out, never because a node
   says so.

### Transport and encoding

| Rule | Why |
|------|-----|
| Kills travel as **sporks** (IDs 10100 to 10199) | Sporks are already signed, relayed, persisted in `sporks.dat`, and fetched by every peer on connect (`getsporks`). No new P2P message, storage format or relay logic was needed. |
| One spork per group, one **int64** value: 48-bit mask, 8-bit ttl, top 8 bits zero | A spork value is a single int64; the encoding fits it without changing serialization. Signing one group can never affect another group. |
| IDs 10100 to 10199 are reserved; unknown IDs in that range are stored, relayed and shown raw in `getkillswitch` | A newer client group (for example a new app feature) works through older daemons: only the signer needs the newer build. |
| Kill sporks are **invisible to the normal spork API** (`SporkValueIfActive`, `IsSporkActive`, `spork show`) | The normal API uses "value < now means active" and the consensus-spork threshold. A kill value of 0 would read as "active", and a kill must use its own per-key rule. Mixing them would be a latent bug (`spork.cpp`). |
| **Invalid values count as 0** and raise a warning | Fail open (principle 6). A typo by a key holder must never kill more than intended, and the warning makes the mistake visible. |
| An expiry that would overflow is treated as invalid | Integer overflow in time arithmetic must not create a kill that never ends (`ExpiryTime`). |

### Keys and thresholds

| Rule | Why |
|------|-----|
| **Any one key can add a kill** (the live mask is the OR of every key's live message) | Speed in an emergency. Requiring several key holders to meet before a kill could leave a live exploit open for hours; losing one key would remove the ability to kill at all. |
| **A key cannot lift another key's kill**; each key that set a kill must sign 0 | A stolen key must not be able to undo the owners' kill during an incident. |
| Each key's message is kept separately; **a key's newer message replaces only its own** | Per-signer latest-wins is what makes "one key adds, it lifts only its own" possible, and stops replay of an older lift over a newer kill. |
| **Freeze bits need two keys**: all `WALLET_RPC` bits, `MEMPOOL_SPECIAL.prouprev`, `APP.wallet_send`, `APP.escrow` | These bits can stop people spending or managing their money and masternodes. With one key enough, a single stolen key would be an extortion lever ("install this build to unfreeze your wallet"). Blocking ProTx revocations is included because revoking is how a masternode owner reacts to a compromised operator key. |
| A freeze needs `min(2, number of keys)` keys; **one key lifting is enough** | On a one-key network (regtest) freeze bits still work for drills. Unfreezing should be as easy as possible: when either key withdraws, the bit falls below two. |
| **Veto** (spork 10199): with **three or more** keys, a key named by **every other key** has no kill effect | Without it, a stolen key could renew kills every 7 days until a release rotated keys. The honest holders need a way to contain it at once, from the network. Requiring every other key means a thief holding one key can veto nobody. |
| **No veto with fewer than three keys** | With two keys, "the other key vetoes" would let a thief cancel the owner's kills: a stolen key would be able to block the emergency brake. |
| A vetoed key's **kills count for nothing**, and nothing is killed in their place | Fail open: a dispute between keys ends with less killed, never more. |
| **A veto does not expire**; it stays until a vetoing key signs 0 | An attacker re-signing kills every 7 days would otherwise force the honest holders to re-sign vetoes weekly. One ceremony should be enough. |
| A key's veto bit **for itself is ignored**; veto values naming a key that does not exist are invalid | Self-veto has no meaning. A value naming key 3 on a three-key network is a mistake, so it fails open. |
| **Key order is part of the protocol** (index 0, 1, 2 in `vSporkAddresses`) | Veto values name keys by index. A rotation must keep the remaining keys at their index, or old veto messages would name the wrong key. |
| **Consensus sporks need two of three keys** (`nMinSporkKeys = 2`) | One stolen key cannot change ChainLocks, InstantSend or superblock sporks, and losing one key no longer freezes them. The spork manager only allows a majority threshold. |
| **Governance pause and CoinJoin removal are code defaults, not sporks** | A stolen key must not be able to switch them back on. They return only through a later release. |

### Time

| Rule | Why |
|------|-----|
| A kill's expiry is **`nTimeSigned + ttl`**, ttl 1 to 168 hours | Counting from the signature (not from when a node received it) makes every node agree on the end, makes a replayed old kill arrive already expired, and survives restarts (expiry is recomputed from `sporks.dat`). |
| Maximum and default **7 days** | Long enough to prepare and ship a fix; short enough that a forgotten or stolen-key kill lapses. Longer kills are re-signed on purpose. |
| Expiry is checked against **network-adjusted time** | Same clock as the rest of the spork system; peers can shift it by at most 5 minutes. |
| Expiry is applied **lazily**, plus a **30-second scheduler check**: the snapshot is rebuilt when a read finds a passed expiry, or when the scheduler does | The first hook to look sees the expiry at once; the scheduler clears warnings, the Qt banner and the `GATEWAY`/`APP` groups, which no daemon hook reads. It also accepts held future-dated kill sporks. |
| Sporks (every spork, kill sporks included) signed **more than 10 minutes ahead** are held **without a penalty**, and accepted once they are within 10 minutes | A future-dated kill would both block a later lift by the same key (the lift looks older) and stretch the kill. 10 minutes matches the block time limit of the same release. No penalty, because the relaying peer may have accepted it under a slightly different clock. |
| Any spork **more than 2 hours ahead** is dropped, not held, and **without a penalty** (changed from upstream, which banned the relaying peer) | Clocks differ between nodes: a ban here would let one message signed near the limit make honest peers ban each other. Not remembered as seen, so a later announcement is fetched again and may then be inside the window. |
| `sporkupdate` and `sporksign` sign a spork at **max(now, this key's previous stored or held message + 1 s)**, and refuse if that is more than 10 minutes ahead | Peers keep a key's message only if it is strictly newer. Without this, a kill and its lift in the same second, or a lift after a future-dated message, would be dropped as "seen". Refusing is better than signing something peers will silently drop. |
| On an **equal signing time**, the message a node saw first stays | Deterministic for honest signers (who never tie, thanks to the +1 s rule). Only a thief could create ties, and a tie can only make nodes disagree briefly. |

### Inside the node

| Rule | Why |
|------|-----|
| **No kill check in block or transaction validity code**; `test/lint/lint-killswitch.sh` enforces it | Principle 3. The lint stops a future change from adding one by accident. |
| Mempool kills reject with the **non-standard** reason class and `killswitch-<bit>` | That class is never punished, so peers relaying a killed transaction keep their connection. Blocks containing it stay valid (unit test `killed_txs_rejected_by_mempool_accepted_in_block`). |
| Kill rejections are **kept out of `recentRejects`** | That filter would otherwise stop the node fetching the transaction again after a lift, until the next block. Skipping the insert was chosen over clearing the filter on a lift: it is simpler and needs no signal from the kill switch to net processing. |
| The check sits **at the top of each handler, before parsing** | The parser is often the buggy code. Killing after parsing would still run it. |
| SMSG receive kills drop messages **before `Validate`** and before the paid funding lookup | Those are the code paths most likely to contain the bug. |
| `SMSG_LOCAL.scan` stops decryption but **keeps storing and relaying** | The network keeps converging; `smsgscanbuckets` processes the messages after the lift. |
| Messages dropped by a receive kill are **remembered and left out of `smsgWant`** while the kill lasts | Otherwise each change of a peer's bucket would make the node download every dropped message again (1, 2, 3, ... per change, per peer). The dropped messages are not validated (skipping validation is the point of the kill), so the list is capped at 65 536 tokens inside the retention window and cleared as soon as no receive bit is killed. When full, it falls back to the old behaviour rather than growing. |
| RPC kills are checked in the **RPC dispatcher**, before the handler runs; `help` stays available | One table covers every RPC, and a killed handler never runs at all. |
| `WALLET_RPC.protx` kills only the **write** subcommands | `protx list`, `info` and `diff` are read only and needed for monitoring. |
| **Never-disable lists** for RPC and P2P (block relay, sporks, `getkillswitch`, mining, LLMQ messages) | The switch must never be able to stop the chain, its own lift, or the visibility of what is killed. Unit tests check that no kill table names an entry of these lists. |
| `P2P_SERVICES.bloom` drops the messages but **keeps the `NODE_BLOOM` service flag** | A peer that sends `filterload` to a node without `NODE_BLOOM` gets banned. Clearing the flag would get innocent light clients banned. |
| `ROOMS` bit 7 and `MEMPOOL_SCRIPT` bits 2 and 3 are **reserved** | The room index has no catch-up after skipped blocks, so pausing it would corrupt it. The script bits would need a policy-only interpreter flag that has not been reviewed; it sits too close to consensus code. |
| The snapshot is **atomics per group**; `IsKilled` takes no lock | Hooks sit on hot paths (every P2P message, every mempool transaction). |
| `Refresh` reads the spork messages **while holding its own mutex** (lock order: refresh mutex, then the spork manager lock) | Reading them before taking the mutex let a refresh holding an older read publish after a newer one, undoing a kill or a lift until the next expiry. Regression test `concurrent_refresh_never_publishes_stale_state`. |
| One log line and one warning **per change**, never per message; `-alertnotify` text is built from bit names and sanitised | No log flooding under load, and no attacker-controlled text reaches a shell command. |
| **Unknown names in `-killswitchignore` / `-killswitchforce` stop startup** | A typo in an override must not silently leave a node unprotected or unexpectedly killed. |
| `-killswitchforce` has **no expiry**; `-killswitch=0` does not cancel it | It is the operator's own decision on their own node. |

### Keys over time and network compatibility

| Rule | Why |
|------|-----|
| Sporks are relayed and served **only to peers at protocol 70236 or later** (mainnet) | Older nodes know only the old key and ban whoever relays a spork from a key they do not know. Gating relay keeps upgraded nodes connected to them until they are cut off at the fork. |
| Sporks signed by a **retired key** are **dropped silently** (no ban) | During a rotation, older peers still relay them. Penalising those peers would split the network before the enforcement height. |
| A rotation needs a **release** that changes `vSporkAddresses` (and the clients' pinned keys) | Keys are a trust root; they are never taken from the network. |

### Clients (app and gateway)

| Rule | Why |
|------|-----|
| A client verifies the **raw signed message** (`proof.raw`) and ignores every decoded field | A node or gateway could otherwise invent kills, alter bits or times, or fake a freeze with one key's message. |
| Spork keys are **pinned in the client**, in index order | A key list taken from a node would let that node choose who may kill. |
| **Newest verified message per key wins**, across every source and every poll; a source that omits a message changes nothing | One honest source is then enough: it shows a kill that another source hides, and its newer lift beats a replayed older kill. If omission lifted a kill, any dishonest source could hide kills. |
| Expiry uses the **client's own clock**, capped at **170 hours after the message was first seen** | A source cannot lie about time. The cap stops a device clock that runs slow from making a kill last for ever. A clock that runs fast only ends kills early (fail open). |
| In the app, a node operator's **forced bits** (unsigned) are honoured **one hour per answer**; the gateway honours its own daemon's forced bits while the daemon reports them | They are that operator's local choice, which cannot be verified; in the app the short lifetime means they stop soon after the source stops reporting them. |
| The gateway **passes the signed messages on** in `/health` and keeps its summary fields consistent with the same rules | The app verifies them itself; older app versions that read the summary still get the freeze and veto rules applied. |
| The gateway applies its own daemon's ignore and force settings to **its own routes only** | Those are the gateway operator's settings. The signed messages reach the app unchanged, so one operator cannot switch off app protections for everyone. |
| Clients keep **one message per key for each spork they use** (the app: APP and veto; the gateway: GATEWAY, APP and veto) and never prune lifts | A pruned lift would let an older kill be replayed. With so few messages there is nothing to gain from pruning. |
| Saved client state is **verified again on load** | Tampering with local storage cannot add a kill. |

### Threat model

| Attacker | Can | Cannot |
|----------|-----|--------|
| **Any peer or node, no key** | refuse service; withhold sporks from its own clients (other sources restore them) | create, alter or extend a kill; lift a kill; get a peer banned for relaying a kill |
| **One stolen key (of three)** | kill ordinary bits for up to 7 days at a time, renewable, until the other two holders veto it | freeze wallets or ProTx revocations; lift or veto the owners' kills; change consensus sporks; touch block validity; outlast a veto |
| **One stolen key on a two-key network** (regtest, devnet set-ups; no veto) | kill ordinary bits, renewable, until operators ignore them or a release rotates the key | freeze wallets; change consensus sporks |
| **Two stolen keys (of three)** | veto the honest key; kill anything, freeze bits included; change consensus sporks | touch block validity; stop operators using `-killswitchignore` / `-killswitch=0`; re-enable governance payouts or CoinJoin |
| **A dishonest gateway or remote node (for the app)** | hide messages it never showed (other sources restore them); stop serving | invent, alter, replay or re-time kills; fake a freeze or a veto |
| **A key holder making a mistake** | kill more than intended, for at most the chosen ttl | sign an invalid value (refused, and ignored if forced through); kill another group by accident |

### Alternatives considered and not taken

| Alternative | Why not |
|-------------|---------|
| Kill checks inside block or transaction validation | Could split the chain (principle 3). |
| Banning peers that relay killed content | Peers running the feature are innocent; bans would fragment the network during an incident. |
| A majority of keys for every kill | Too slow in an emergency, and losing one key would remove the ability to kill. Two keys are required only where a kill can freeze money. |
| Veto with two keys | A thief could cancel the owner's kills. |
| A veto with a ttl | The honest holders would have to re-sign weekly against a thief who re-signs too. |
| Clearing `NODE_BLOOM` for the bloom kill | Light clients would be banned. |
| Clearing `recentRejects` when a kill is lifted | Needs a signal from the kill switch into net processing; leaving kill rejections out of the filter is simpler and has the same effect. |
| Clients trusting the node's decoded fields or the gateway's summary | A dishonest node could invent or hide kills. |
| Clients converting expiry through the source's clock | A source could stretch or shorten kills by lying about its time. |
| Clearing a kill when a source stops reporting it | A dishonest source could hide any kill. |

### Where each rule lives

| Rule | Code | Tests |
|------|------|-------|
| Catalogue, decoding, OR rule, freeze bits, veto, snapshot, `getkillswitch`, RPC table | `src/killswitch.{h,cpp}` | `src/test/killswitch_tests.cpp` |
| Per-key storage, 10 minute window, signing time, retired keys, relay gate, hiding kill sporks from the spork API, signed digest | `src/spork.{h,cpp}` | `killswitch_spork_tests`, `killswitch_veto_tests`, `killswitch_testnet_tests` |
| Mempool kills | `src/validation.cpp` (`KillSwitchMempoolReject`) | `killswitch_block_tests` |
| `recentRejects`, P2P handler kills | `src/net_processing.cpp` | `feature_killswitch.py` |
| SMSG kills, dropped-token memory | `src/smsg/smessage.{h,cpp}` | `smsg_tests` (`receive_kill_*`), `feature_killswitch_smsg.py` |
| RPC dispatch | `src/rpc/server.cpp`, `src/rpc/misc.cpp` | `rpc_table`, `feature_killswitch.py` |
| Keys and thresholds per network | `src/chainparams.cpp` | `mainnet_spork_keys_set` |
| No kill in consensus code | | `test/lint/lint-killswitch.sh` |
| Value tool, reference verifier | `contrib/killswitch/encode.py`, `verify.py` | `test_encode.py`, `test_verify.py` |
| Gateway verification | omegagateway `internal/killswitch` | `killswitch_test.go`, `internal/api/killswitch_test.go` |
| App verification | omegaapp `core-crypto/SporkProof.kt`, `core-network/killswitch/` | `KillSwitchTest.kt` (includes a real daemon answer and the daemon to gateway to app chain) |

---

## For developers

- Code: `src/killswitch.h` and `src/killswitch.cpp` (catalogue, decoding,
  snapshot, RPC table, `getkillswitch`), hooks at the call sites listed in the
  catalogue above, spork handling in `src/spork.cpp`.
- Hot path: `killswitch::IsKilled(bit::...)` reads atomics; it takes a lock
  only when a network-killed bit may have expired.
- **Never call `IsKilled` from block or transaction validity code**
  (`ConnectBlock`, `CheckBlock`, `ContextualCheckBlock*`, `CheckSpecialTx`,
  `ProcessSpecialTxsInBlock`, `BuildNewListFromBlock`, `IsBlockValueValid`,
  `IsBlockPayeeValid`, `CSuperblockManager`, script flags).
  `test/lint/lint-killswitch.sh` checks this.
- Lock order: `g_refresh_mutex` before `CSporkManager::cs`. Never call
  `Refresh()` while holding `CSporkManager::cs`.

### Adding a bit

1. Pick the next free index in the group (never reuse a retired index), add it
   to `GetGroupDefs()` in `src/killswitch.cpp`, and add a constant in
   `namespace bit` in `src/killswitch.h`. Mark it `true` if it is a freeze bit.
2. Add the same entry to `GROUPS` (and `FREEZE_BITS`) in
   `contrib/killswitch/encode.py`.
3. Add the hook. It must only drop, refuse or skip work, and must not ban,
   disconnect or delete. Check that it is not on a never-disable path.
4. For an RPC bit, add the method to `RpcTable()`. For a P2P bit, add it to
   `P2PHookTable()`.
5. Add tests: a unit test that the hook works, and a functional test if the bit
   is visible over RPC or P2P.
6. Document the bit in this file and in the release notes.

Older nodes ignore unknown bits, so a new bit takes effect only on nodes that
know it.

**Adding an RPC.** Every registered RPC must sit in exactly one of three
lists: `RpcTable()` (killable), `NeverDisableRPC()`, or
`ReviewedNotKillableRPC()` in `src/test/killswitch_tests.cpp`, with the reason
in its group comment. The unit test `rpc_every_method_classified` fails until
the new method is placed. In the app, `KillSwitchCoverageTest` fails when an
`AppKillBit` has no enforcement site (`isKilled`/`ensureAlive`) outside the
banner, unless the bit is exempted there with a guard.

### Tests

| Test | Covers |
|------|--------|
| `src/test/killswitch_tests.cpp` | decoding, catalogue, never-disable lists, RPC table, every registered RPC classified, overrides, the OR rule, expiry, persistence, retired and unknown keys, future-dated sporks, signing time, a concurrency regression, freeze bits, veto (three keys), and that blocks containing killed transactions stay valid |
| `test/functional/feature_killswitch.py` | two keys on regtest: propagation, OR rule, lift, expiry, mempool and wallet kills, restart, overrides, no bans |
| `test/functional/feature_killswitch_veto.py` | three keys: 2-of-3 consensus sporks, veto, veto persistence, freeze bits with a vetoed key |
| `test/functional/feature_killswitch_relay.py` | offline `sporksign`, keyless `sporkrelay`, refusals, no bans |
| `test/functional/feature_killswitch_smsg.py` | an SMSG receive kill does not re-download dropped messages; they arrive after the lift |
| `src/test/smsg_tests.cpp` (`receive_kill_*`) | remembered tokens: match, per-kind lift, window, cap, pruning |
| `src/test/killswitch_hardening_tests.cpp` | RPC dispatch with named and positional parameters; every SMSG delete path under `SMSG_LOCAL.destructive`; ProTx write sub-commands; spork message edge cases and a skewed signer clock; the SMSG handshake across `SMSG_NET.all`; `sporkupdate` errors; lift tracking per group (also when ignored locally) and the SMSG re-announcement rounds; the mainnet `-sporkaddr` / `-minsporkkeys` warning |
| `test/functional/feature_killswitch_scenarios.py` | propagation timing, partial propagation and a node that ignores kills (no split, ban or disconnect), reorg across the engagement, restart while engaged, IBD and `-reindex` (same tip and UTXO set), optional mixed versions (`KILLSWITCH_PREVIOUS_OMEGAD`), `SMSG_LOCAL.destructive` in every parameter form, `sporkupdate` errors |
| `test/functional/feature_killswitch_smsg_handshake.py` | peers that connected during an `SMSG_NET.all` kill exchange messages after the lift, both directions, without reconnecting |
| `test/functional/feature_killswitch_smsg_reannounce.py` | messages sent during an `SMSG_NET.inv` or `recv_free` kill arrive after the lift on the same connection |
| `test/functional/feature_killswitch_stress.py` (extended) | kill sporks toggled rapidly while mining and sending, for debug (lock order) and TSan builds: no crash or deadlock, one tip, one UTXO set |
| Fuzz targets `killswitch_values`, `sporkmessage_deserialize`, `process_message_spork`, `process_message_getsporks` | value codecs (no crash or overflow, round trips) and spork messages from the network |
| `contrib/killswitch/test_encode.py` | `encode.py` encoding, CLI, and that its catalogue and freeze bits match `killswitch.cpp` |
| `contrib/killswitch/test_verify.py` | `verify.py`: both signature schemes, digest vectors, tampering, unpinned keys, newest-wins merging, expiry, freeze bits, veto |
| `test/lint/lint-killswitch.sh` | no kill checks in consensus code |

Run them with:

```
src/test/test_dash --run_test=killswitch_tests,killswitch_spork_tests,killswitch_veto_tests,killswitch_block_tests,killswitch_testnet_tests,governance_pause_tests,killswitch_hardening_tests
test/functional/feature_killswitch.py
test/functional/feature_killswitch_veto.py
test/functional/feature_killswitch_smsg.py
test/functional/feature_killswitch_relay.py
test/functional/feature_killswitch_scenarios.py
test/functional/feature_killswitch_smsg_handshake.py
test/functional/feature_killswitch_smsg_reannounce.py
test/functional/feature_killswitch_stress.py   # extended: rapid toggling under load
src/test/test_dash --run_test=smsg_tests
python3 -I contrib/killswitch/test_encode.py
python3 -I contrib/killswitch/test_verify.py
test/lint/lint-killswitch.sh
```

The fuzz targets need a build configured with `--enable-fuzz` (the wallet stays
enabled, because the secure messaging module needs it), then for example:

```
FUZZ=killswitch_values src/test/fuzz/fuzz
```
