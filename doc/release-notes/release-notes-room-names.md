# Room names (for the next release notes)

To be merged into the release notes of the next release (after 0.21.1).
Room names ship there inactive on mainnet; activation (height 3,600,000 and the
real budget and admin scripts) follows as its own small release.

Room names add unique, leased names to on-chain messaging rooms. **They change
no consensus rule**: name ownership is an index over the existing room
transactions (type 8), computed the same way by every node. The rules are in
`doc/ROOM_NAMES_SPEC.md`.

**Not active yet on mainnet or testnet.** The activation height and the budget
and admin scripts come in a later release. Until then the new RPCs refuse to
register, renew or override names, and every room stays a plain room. On
regtest, names are active from height 1.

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
- **Pruned nodes** need block data from block 3,508,843, and undo data from
  activation. If pruning has removed data the index needs, the index is
  disabled and the node keeps running. A later release adds a prune lock.

## Other changes

- Mempool policy: for `OP_CHECKDATASIG` with an empty signature, the public
  key encoding is checked again under `STRICTENC`, as before `da61ce0`. Block
  validation is unchanged.

## Operator notes

- No reindex, no wallet upgrade and no configuration change is required.
- `-debug=bench` logs the name index's time per block that holds room
  transactions, and per flush.
- For services that register many names, such as RoomService:
  - Register from a small, dedicated wallet. Coin selection over a wallet of
    about 20,000 coins takes about 0.4 s per registration.
  - Keep one confirmed coin per registration in a batch. Registrations that
    spend each other's change stop at the 25-transaction mempool chain limit.
