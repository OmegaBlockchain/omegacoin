# Omega Core 0.21.0

**Status: draft** — release planned for early December 2026. Update this file
before tagging.

Omega Core 0.21.0 is a security, secure-messaging and **mandatory fork**
release.

- **Hard fork at block 3,580,000** (expected around 1 February 2027): faster
  recovery when hash power suddenly leaves the network, and a 10 minute limit
  on block timestamps in the future. **Every node must upgrade before block
  3,578,500**, when older nodes are disconnected. See "Stall-recovery fork".
- New secure-messaging (SMSG) network rules. 0.21.0 nodes exchange SMSG only
  with other 0.21.0 nodes; 0.20.x nodes keep messaging among themselves until
  they upgrade.
- **Network kill switch**: twelve narrow spork groups that switch off one
  feature at a time during an incident, with a 7 day maximum lifetime. See
  "Network kill switch".
- **New spork keys.** The spork key is replaced by three new keys: two of
  three for consensus sporks, and two keys can veto the third.
- **Governance and superblocks paused** on mainnet from block 3,580,000, and
  **CoinJoin removed** from mainnet.

`PROTOCOL_VERSION` is `70236` (70235: fork rules; 70236: new spork key set). `MIN_PEER_PROTO_VERSION` stays `70232` until
the fork enforcement height, so 0.21.0 nodes sync with 0.20.9 nodes until then.
**Upgrade all masternodes, miners, pools, exchanges and messaging users.**

## Stall-recovery fork (block 3,580,000)

When a large miner leaves the network after pushing the difficulty up, the
remaining miners can need days to find the next blocks; the difficulty
algorithm only lowers the difficulty a little for each slow block. From block
3,580,000:

- **Difficulty relief.** If a block is timestamped more than 20 minutes after
  the previous block, the difficulty required for it is halved, and halved
  again for every further 10 minutes, but never below the network's minimum
  difficulty. Blocks found within 20 minutes are unaffected. In normal running
  a 20 minute gap does not occur, so the rule only acts during a stall.
- **Future block time limit 10 minutes** (was 2 hours). A block whose
  timestamp is more than 10 minutes ahead of the node's clock is not accepted
  until that time is reached. This stops miners from claiming the relief by
  stamping blocks in the future. **Keep your clock synchronised (NTP,
  `systemd-timesyncd` or `chrony`).** A node whose clock is more than 10
  minutes slow will not accept new blocks until it is corrected.
- The default `-maxtimeadjustment` (how far peers may move the node's clock)
  is now 5 minutes (was 70 minutes).
- Blocks may carry any difficulty between the normal value and the relief
  value for their timestamp, so miners that roll the block time forward keep
  producing valid blocks. `getblocktemplate` reports the relief value for
  `curtime` in `bits`; **pools must refresh templates** (as they already do) to
  pick up the relief during a stall.
- Peers older than protocol `70236` (0.21.0) are disconnected from block 3,578,500.
  Nodes that have not upgraded by block 3,580,000 reject the first relief
  block and stop following the network.

The internal miner (`generatetoaddress`) now also refreshes the block time and
difficulty while it searches, and stops working on a block whose parent has
been replaced by a peer's block.

## Network kill switch

A kill switch turns off one small feature on every node at once while a bug is
being fixed: disable first, patch second. The full guide for operators and key
holders is [doc/killswitch.md](../killswitch.md). Each group has one spork
(`SPORK_OMEGA_KILL_<GROUP>`, IDs 10100–10111):

| Group | Covers |
|-------|--------|
| `SMSG_NET` | SMSG P2P handlers (`inv`, `show`, `have`, `want`, `msg`, `match`, `peer_control`), acceptance of free or paid messages, own announcements, or all SMSG P2P |
| `SMSG_LOCAL` | Decrypt attempts, sending, anonymous sending, `smsgimport`, paid funding, block and chain scans, bucket scans, ZMQ `hashsmsg`/`rawsmsg`, SMSG key RPCs, `smsgpurge`/`smsgclearbuckets`, Qt Messages send, reading stored messages (`smsginbox`, `smsgoutbox`, `smsgview`, Qt views) |
| `TROLLBOX` | Storing, sending, paid messages, `trollboxlist` |
| `ROOMS` | Accepting topic messages, topic decrypt, topic index, `smsggetmessages`, subscribe/join, room creation, room reads |
| `ANCHOR` | `anchormsg`, `anchorcommit`, auto-commit (queue kept), `verifymsg`/`getmsgproof` |
| `P2P_SERVICES` | Bloom filters and `merkleblock`, BIP157 filters, `mempool`, `getmnlistd`, `getqrinfo`, legacy `ix` |
| `MEMPOOL_SPECIAL` | Mempool acceptance per special transaction type |
| `MEMPOOL_SCRIPT` | Mempool acceptance of transactions with pushes over 520 bytes, or over 100 000 bytes |
| `WALLET_RPC` | Wallet sends and the Qt send dialog, `sendrawtransaction`, `protx` writes, PSBT, key import/export |
| `QT` | Update check, masternode wizard, `omega:` URI handling |
| `GATEWAY`, `APP` | Reported for omegagateway and the app, which enforce them |

- **No kill touches block or transaction validity.** Mempool kills are
  relay policy only: blocks containing such transactions stay valid.
- A kill only drops, refuses or skips work. It never bans, disconnects or
  deletes anything. Killed RPCs fail with `disabled by network kill switch:
  <group>.<bit>`.
- Every kill expires: at most 168 hours (7 days) after it was signed.
- SMSG receive kills (`SMSG_NET.recv_free`, `recv_paid`, `ROOMS.recv_topic`)
  remember the messages they drop, so the node does not download them again
  on every bucket change; they are fetched normally after the lift.
- Block production and the RPCs `getblocktemplate`, `submitblock`,
  `generatetoaddress`, `getkillswitch`, `spork`, `sporkupdate`, `sporksign`,
  `sporkrelay`, `stop`, `help`, `getblockchaininfo`, `getnetworkinfo` and
  `getblockcount` can never be killed.
- Mempool kills (`MEMPOOL_SPECIAL`, `MEMPOOL_SCRIPT`) also remove matching
  transactions already in the mempool (checked every 30 seconds; the mempool
  is walked only after the kill state changes), so mining nodes stop
  including them. `WALLET_RPC.send` stops every spend the node wallet builds.
- New RPCs `sporksign` and `sporkrelay` for **offline signing**: `sporksign`
  signs and stores a spork value on a node that is never connected and returns
  the signed message; `sporkrelay` checks that message on an online node
  (which holds no key) with the rules peers apply and broadcasts it.
- New RPC `getkillswitch` shows every kill spork held, per signer, and each
  bit's state and source. Each message comes with a proof (the raw signed
  spork), so the app and other clients can verify kills against pinned spork
  keys without trusting the node; `contrib/killswitch/verify.py` is the
  reference verifier. An active kill appears in the `getnetworkinfo`
  warnings, the Qt alert bar, `debug.log` (once per change) and
  `-alertnotify`.
- New options, each taking `<group>.<bit>` names (an unknown name stops the
  node at startup):
  - `-killswitch=0`: ignore all network kills.
  - `-killswitchignore=<group.bit>`: ignore one network bit (repeatable).
  - `-killswitchforce=<group.bit>`: kill one feature locally, no expiry
    (repeatable).
- `sporkupdate` now fails with an error giving the reason when it does not
  sign (no `-sporkkey`, or a stored message of this key dated too far ahead).
  It used to return null. Scripts that tested for null must check for the
  error instead.
- After a secure messaging kill is lifted (or expires), nodes announce their
  message buckets to their peers again, so messages that 0.21.0 nodes sent
  during the kill arrive without a reconnection.
- Setting `-sporkaddr` or `-minsporkkeys` on mainnet now gives a startup
  warning: the node then applies sporks, including kills and vetoes, with other
  keys than the rest of the network.

## New spork keys

- The previous spork key is retired and replaced by **three new keys with
  equal rights**, in this order (the veto names keys by index):

  | Index | Address |
  |-------|---------|
  | 0 | `ofqW5u6h6cMkgTADPQM4BeiGXEtfKSq482` |
  | 1 | `oX431wkdnzGDQSDmvvfZbRVDzyD2oJejJV` |
  | 2 | `oZdVmQQb7cD3wps1c52kdiFsRedUK2XCC2` |

  Sporks signed by a retired key are ignored without penalising the peer that
  relays them.
- Kill switch sporks need **any one** key; the live mask is the combination of
  all keys' kills. Lifting a kill needs each key that set one to sign 0.
- **Freeze bits need two keys**: `WALLET_RPC.*` (send, sendraw, protx, psbt,
  key_io, and the Qt send dialog), `MEMPOOL_SPECIAL.prouprev`,
  `APP.wallet_send` and `APP.escrow` apply only when two keys set them, so one
  stolen key cannot freeze wallets. `getkillswitch` shows `min_keys` per bit.
- **Key veto** (`SPORK_OMEGA_KILL_VETO`, ID 10199), active with three or more
  spork keys: its value names keys by index (bit *i* = key *i* in the order of
  `getkillswitch` `"keys"`). A key named by every other key has no kill effect
  until one of them lifts it; a veto does not expire. Bits 48 to 55 of a veto
  value carry the **key epoch** (`getkillswitch` `"key_epoch"`, 0 for these
  keys): a release that changes the spork keys raises it, which voids every
  veto signed for the old keys. Example with three keys: keys 0 and 1 each run
  `sporkupdate SPORK_OMEGA_KILL_VETO 4` to veto key 2.
  `contrib/killswitch/encode.py --veto 2` builds the value.
- **Mainnet sporks are signed with the hash scheme** (as on testnet): the
  signature covers SHA256d of the serialised id, value and time, no longer the
  `signmessage` digest of their decimal text. Clients that verify sporks
  (`verify.py`, omegagateway, the app) must use the new scheme on mainnet.
- Sporks signed more than 10 minutes ahead of a node's clock are held (no
  penalty) until they are within 10 minutes; more than 2 hours ahead they are
  dropped, **no longer penalised** (clocks differ between nodes). Keep the
  signing machine's clock synchronised. `sporkupdate` signs at least one
  second after that key's previous message, so a kill and its lift may be sent
  back to back.
- Spork relay is bounded: IDs outside the known sporks and the kill switch
  range are dropped, a key's message replaces its previous one in storage, and
  one key's updates to one spork are paced (3 at once, then one per minute;
  faster ones are held, never dropped).
- All other sporks need **two of the three** keys.
- On mainnet, sporks are relayed only to peers at protocol `70236` or later.
  0.20.x nodes therefore keep their current spork values and never see the new
  keys; they are disconnected at block 3,578,500 anyway.

## Governance paused, CoinJoin removed (mainnet)

- **Superblocks cannot pay from block 3,580,000**, whatever `SPORK_9` says,
  until a later mandatory release sets a resume height. This matches the chain
  today: there are no proposals or triggers and `SPORK_9` is off. Historical
  superblocks remain valid.
- Governance objects and votes are no longer accepted or relayed, the
  masternode sync skips its governance stage, and `gobject
  prepare|submit|vote-*` and `voteraw` are refused. `governance.dat` is kept
  unchanged.
- CoinJoin is removed from mainnet: `DS*` messages and `dstx` are ignored, the
  masternode CoinJoin server does not run, the `coinjoin` RPC is refused and
  the CoinJoin UI is hidden. Testnet, devnet and regtest are unchanged.

## Script items back to 520 bytes (block 3,580,000)

- **Consensus (soft fork):** from block 3,580,000 a stack item may be at most
  520 bytes again, as before block 3,200,000. The 4096-byte limit
  (`SCRIPT_ENABLE_LARGE_ELEMENTS`) applies only to blocks 3,200,000 to 3,579,999.
  A scan of every mainnet block from 3,200,000 to 3,491,698 found no item over
  520 bytes and no use of `OP_CAT`, `OP_NUM2BIN` or `OP_CHECKDATASIG`, so no
  existing transaction or output is affected.
- Mempool policy: transactions that use an item over 520 bytes are no longer
  standard, from this release on (also before the fork). Peers relaying one are
  not penalised.
- Testnet: the same soft fork, from the rule's start (block 100), so items over
  520 bytes were never valid on testnet; a testnet chain with such an item must
  be reset. Devnet and regtest keep the 4096-byte consensus rule.

## SMSG network changes (protocol 70234)

- **Topic messages (rooms) work.** Up to 0.20.9 a topic message carried its
  topic hint in the header `nonce`, which the proof of work then overwrote, so
  no node ever matched a topic message to its topic; nodes not subscribed to a
  topic also dropped its messages instead of relaying them. Now every node
  stores and relays topic messages like any other, and a subscriber finds its
  messages by trying its subscribed topic keys. Topic messages live 2 days on
  the network like other free messages (their lifetime used to be read from the
  PoW counter, i.e. random). Posting to a topic no longer requires subscribing to
  it.
- **Free-message proof of work is the documented 19 bits** (it was effectively
  ~16.2). New messages always carry the 19-bit proof; messages timestamped
  from 2026-12-01 00:00 UTC on must carry it, older ones stay valid.
- **Messages can no longer be blocked by a look-alike.** A message is
  identified for deduplication and sync by its timestamp and a hash of the
  whole message; it used to be its first 8 payload bytes, which a relay could
  copy into a junk message to have the real one refused everywhere.
- **SMSG only between 0.21.0 nodes** (`MIN_SMSG_PROTO_VERSION` 70234), so that
  old and new rules never meet and re-request each other's messages forever.

## Fixes

### SMSG keys "disappear" after a restart (BUG-01)

Since 0.20.4, SMSG address registrations were lost on every restart: the
messaging page, the trollbox "From" list and `smsglocalkeys` no longer showed
an address after omega-qt/omegad was closed and opened again. Topic
subscriptions were not restored at start either.

The private keys were never lost — they are in the wallet — only the SMSG
registration in `smsg.ini` was not read at start and was then overwritten on
shutdown. After upgrading, re-register an affected address once with
`smsgaddlocaladdress <address>` (omega-qt RPC console or `omega-cli`); it now
persists.

Users on 0.20.4–0.20.9 can work around the bug by starting with
`-smsgsaddnewkeys=1`, which re-registers every wallet address (note: this
enables SMSG receiving on all wallet addresses).

### Messages from some nodes were never relayed (BUG-02)

A node whose clock is behind its peers' clocks (negative `timeoffset` in
`getnetworkinfo`) did not announce new messages to its peers: with an offset of
-1 second about half of its messages stayed on the node, with -2 or lower all
of them, including messages it should have relayed. Such a node still received
messages normally. Fixed by using the same clock for both sides of the
announcement check. Until upgraded, an affected node can push a stuck message
by reconnecting a peer (`disconnectnode "<peer>"`) or restarting.

### Mining: block templates failed for 30 seconds after every block

Since the LWMA fork (block 3,200,000) a block must be timestamped at least
30 seconds after its parent. The block template code did not apply that rule,
so `generatetoaddress` and `getblocktemplate` failed with
`TestBlockValidity failed: time-too-close` until 30 seconds had passed since
the previous block. Templates are now stamped no earlier than 30 seconds after
the parent, and `getblocktemplate` reports that value as `mintime`. Pool
software should not set a block time below `mintime`. No consensus rule
changed.

### Secure messaging hardening

- `smsgimport` rejects a message whose header payload length does not match
  the data supplied (previously the node could read past the message buffer).
- A peer can no longer lock message buckets or inflate request counters with
  unsolicited `smsgHave` messages; only buckets this node asked the peer about
  are acted on.
- A peer can no longer make the node send the same message index again and
  again: `smsgShow` is answered only for buckets this node advertised to that
  peer, once per advertisement (one small request could previously pull the
  same large bucket hundreds of times).
- The purged-message check had an inverted condition; purged messages are
  now recognised by the cheap pre-check again.
- Trollbox: expired rows are pruned from the database; `trollboxlist` reads
  newest-first and stops at the requested count or the retention limit; the
  number of messages stored per bucket is capped.

### ZMQ

- If a ZMQ publisher address is already in use, the node now logs "ZMQ
  publishing is disabled" and keeps running instead of aborting with an
  assertion. Note: all ZMQ publishers are still enabled by default on
  `127.0.0.1:7780` and readable by any local process.

## Operator notes

- No reindex, no wallet upgrade and no configuration change is required.
- `-disablegovernance` is not needed for the governance pause, and should not
  be used: it also turns off masternode payment validation.
- **Upgrade before block 3,578,500** (about 31 January 2027). Check that the
  system clock is synchronised.
- Masternodes: please upgrade promptly — they carry most SMSG relay. Block
  relay and LLMQ participation are unaffected by the version bump.
- Downloads are published under the GitHub tag `v0.21.0` (the in-app update
  check parses the tag numerically).
