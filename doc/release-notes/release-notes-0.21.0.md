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

`PROTOCOL_VERSION` is `70235`. `MIN_PEER_PROTO_VERSION` stays `70232` until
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
- Peers older than protocol `70235` are disconnected from block 3,578,500.
  Nodes that have not upgraded by block 3,580,000 reject the first relief
  block and stop following the network.

The internal miner (`generatetoaddress`) now also refreshes the block time and
difficulty while it searches, and stops working on a block whose parent has
been replaced by a peer's block.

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
- **Upgrade before block 3,578,500** (about 31 January 2027). Check that the
  system clock is synchronised.
- Masternodes: please upgrade promptly — they carry most SMSG relay. Block
  relay and LLMQ participation are unaffected by the version bump.
- Downloads are published under the GitHub tag `v0.21.0` (the in-app update
  check parses the tag numerically).
