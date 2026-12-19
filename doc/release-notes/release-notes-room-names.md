# Room names (for the next release notes)

To be merged into the release notes of the next release (after 0.21.1).
Room names ship there inactive on mainnet; activation (height 3,600,000 and the
real budget and admin scripts) follows as its own small release.

Room names add unique, leased names to on-chain messaging rooms. **They change
no consensus rule**: name ownership is an index over the existing room
transactions (type 8), computed the same way by every node. The rules are in
`doc/ROOM_NAMES_SPEC.md`.

**Not active yet on mainnet.** The activation height and the budget and admin
scripts come in a later release. Until then the new RPCs refuse to register,
renew or override names, and every room stays a plain room. On testnet,
which is restarted from genesis, names are active from height 100 (with
rooms), with public test keys for the budget and admin scripts (anyone can
act as budget or admin there) and short leases: 1,440 blocks (a day),
renewal window and grace 120 blocks each. On regtest, names are active from height 1.

## New RPCs

- `smsgnameinfo "name"`: state of a name (`free`, `owned` or `grace`), owner
  key and address, owning room and topic, flags, retention, registration
  height, expiry, renewal window, grace end and blocks remaining, all at the
  reported `height`.
- `smsglistnames ( options )`: all names in normalised order, filtered by
  owner key, state or "expiring within", paged with `start` and `count`.
- `smsgregistername "name" ( flags retention_days "owner_pubkey" subscribe
  owner_coin )`: registers a free name. It pays the 10 OMEGA name fee to the
  budget and leaves a 0.001 OMEGA owner coin for later updates. Without
  `owner_pubkey`, the owner key is a new key from the wallet, labelled
  `roomowner:<name>`. `subscribe` defaults to false.
- `smsgupdatename "name" {options}`: renews (only inside the renewal window or
  in grace), changes flags or retention, or transfers a name whose owner key
  is in the wallet.
- `smsgadminname "name" "owner_pubkey" ( flags retention_days )`: builds an
  unsigned admin override for 2-of-3 signing, as a PSBT and as raw hex.

Before sending, each of these checks the transaction it built against the
name rules for the next block, and sends nothing if it would not do what was
asked. No RPC returns a private key.

They also refuse while the node is not in sync, because a node that is behind
can show an owned name as free, and the fee would be lost. They refuse in
initial block download, when the node knows block headers with more work than
its tip, when it has no peers, and while the name index is not at the tip.
If the chain tip changes while `smsgregistername` or `smsgupdatename` is
building its transaction, nothing is sent ("Chain changed …; try again").
A disabled or rebuilding name index gives an error at once; no name RPC
waits for it. `smsgnameinfo` and `smsglistnames` still answer, at the
`height` they report.

## Changed RPCs

Only new fields and one new optional argument; existing output is unchanged.

- `smsglistrooms ( flags_filter include_updates )` and `smsggetroominfo`:
  each room also has `name` (or `name_hex` if the name is not valid UTF-8),
  `kind` (`room`, `update` or `admin`) and `owns_name`. Owner updates are not
  rooms: `smsglistrooms` hides them unless `include_updates` is true.
- `smsgcreateroom` is unchanged. Its rooms pay no name fee, so they never own
  a name.

Clients show a room that does not own its name as
`<name>#<first 12 hex digits of the txid>`, and must escape every displayed
name: rooms can carry any bytes.

## Wallet

- **Owner coins are protected.** Automatic coin selection and CoinJoin skip
  outputs to addresses labelled `roomowner:<name>`. `listunspent` still shows
  them, and a coin selected explicitly can still be spent.
- **Owner keys stay out of SMSG**, also with `-smsgsaddnewkeys`.
- **Back up the wallet after registering.** Wallets are not HD by default, so
  a backup only holds the keys that existed when it was taken.
- **Receiving a name** (a sale or a transfer): create the key with
  `getnewaddress "roomowner:<name>"` and give the seller the `pubkey` from
  `getaddressinfo`. The label then exists before the owner coin arrives.

## The name index

- Stored in `indexes/smsgnameindex`, built automatically at start-up. On
  mainnet it starts at block 3,508,843, the first room. Building it from there
  takes under a second today.
- About 3 MB per 10,000 names. A lookup is a key read: under 0.05 ms, and the
  same at 1,000 or 10,000 names. A block with 100 registrations is indexed in
  under 1 ms.
- **It never stops the node.** On any error it logs, disables itself, and
  rebuilds at the next start. If it cannot confirm at start-up that its
  position is on the active chain (for example after a crash), it rebuilds.
- **Pruned nodes.** Pruning never deletes block or undo data that the room
  index or the name index has not yet processed: each index holds a prune
  lock at its position on disk, and pruning (automatic or `pruneblockchain`)
  keeps everything from the lowest lock. `pruneblockchain` first flushes, so
  the indexes can release what they have already processed.
- **Indexes never need blocks below their start.** The room index now skips
  blocks below its floor (3,508,843 on mainnet), as the name index does, so a
  node that pruned older blocks can still build both. Before, the room index
  read every block from genesis and stopped a pruned node.
- **A rebuild on a pruned node needs blocks that are gone.** An index that has
  to rebuild (after a crash with the index ahead of the chain, a failure, or
  a format change) disables itself and logs the reason; the node keeps
  running, and `smsglistrooms` / `smsggetroominfo` or the name RPCs report it.
  Restart with `-reindex` to rebuild it (this downloads the chain again).
- **Gateways and RoomService must run unpruned**, so that a rebuild always
  works. At today's block sizes, the blocks from 3,508,843 on grow by about
  0.4 GB a year.

## Other changes

- **Masternode liveness ban has its own consensus parameter.** The ban
  (masternodes with no successful DKG within the lookback are banned) took
  its lookback, check interval and registration grace from the superblock
  cycle. They now derive from a lookback set per network: check every
  lookback / 2 blocks, grace 2 × lookback (lookback / 4 after the phantom
  purge).
  - Mainnet: unchanged: lookback 17,500, check every 8,750, grace 35,000
    (4,375 after the purge).
  - Testnet: from genesis (testnet is restarted from genesis), lookback
    about two days (2,880), a daily check and four days' grace.
  - Regtest: off by default (the 5-block lookback banned most test
    masternodes); `-mnlivenesslookback=<n>` switches it on.
- **Index initial sync saved its position one block ahead.** During the
  first build of an index, the periodic save recorded the block about to be
  read instead of the last one written. A crash in between left that block
  out of the index for good, without any error. An index stopped before its
  first block also recorded the chain tip as its position. Both are fixed for
  every index (room index, `-txindex`, `-blockfilterindex`).
  - **The room index rebuilds once on upgrade** (format version 1; under a
    second on mainnet), which restores any room it skipped. On a pruned node
    whose blocks from the floor are gone, it keeps the old index and logs a
    warning at each start; restart with `-reindex` to rebuild it.
  - **`-txindex` and `-blockfilterindex` are not rebuilt.** Only an index
    built from scratch and interrupted by a crash can be affected. If
    `getrawtransaction` reports a confirmed transaction as not found, or
    `getblockfilter` fails for a block on the active chain: stop the node,
    delete `indexes/txindex` (or `indexes/blockfilter/basic`) from the data
    directory, and start it again. The index rebuilds from genesis in the
    background. Neither index can run on a pruned node, so the blocks are
    always there.
- Mempool policy: for `OP_CHECKDATASIG` with an empty signature, the public
  key encoding is checked again under `STRICTENC`, as before `da61ce0`. Block
  validation is unchanged.

## Operator notes

- No reindex, no wallet upgrade and no configuration change is required.
  The room index rebuilds itself once at the first start (see above).
- If the node was killed or lost power and then keeps stopping or aborting at
  every start, run it once with `-reindex-chainstate`. This rebuilds the
  chainstate from the blocks on disk and can take hours. A pruned node needs
  a full `-reindex` instead, which downloads the chain again. The node does not
  always suggest this itself: after some crashes the only message is an
  assertion failure (`IsMiningPhase`) right after `Replaying blocks`. The
  problem is not new in this release.
- `-debug=bench` logs the name index's time per block that holds room
  transactions, and per flush.
- For services that register many names, such as RoomService:
  - Register from a small, dedicated wallet. Coin selection over a wallet of
    about 20,000 coins takes about 0.4 s per registration.
  - Keep one confirmed coin per registration in a batch. Registrations that
    spend each other's change stop at the 25-transaction mempool chain limit.
