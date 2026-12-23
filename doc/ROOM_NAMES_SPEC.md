Omega Room Names — Specification v1
====================================

Status: agreed design, 17 December 2026. Applies to omegacoin (daemon index
and RPC), every gateway, the mobile app and RoomService (RS).

Base: omegacoin `master` at `dcbd2dd`. Code facts below were checked against
that commit; re-check them if the code has moved on.


0. Principles
-------------

| ID | Principle |
|----|-----------|
| RN-01 | **No consensus change.** `CheckSmsgRoomTx` and the `TRANSACTION_SMSG_ROOM` (type 8) payload stay as they are. Every rule here is an index rule: a deterministic function of chain data only. |
| RN-02 | Every node, gateway and app that runs the same index code reaches the same answer for every name at every height. Gateways serve name state from their own omegad; they never reimplement the rules. |
| RN-03 | SMSG message activity never affects ownership. Messages are off-chain, free ones live 48 hours, and nodes see different histories. |
| RN-04 | The banned list and the reserved lists are policy (display and registration). They never change ownership. Ownership changes only through the transactions in §3–§5. |
| RN-05 | Units are blocks. Mainnet and testnet target 60 s per block (`nPowTargetSpacing = 60`). |


1. Parameters (chainparams)
---------------------------

| Name | Mainnet | Testnet | Regtest | Meaning |
|------|---------|---------|---------|---------|
| `nRoomNamesHeight` | **TBD by Rob** | 100 (testnet restarts from genesis) | 1 | First height at which room transactions take part in names. Earlier rooms keep working as rooms and own no names. |
| `nRoomNameFee` | 10 OMEGA | 10 OMEGA | 10 OMEGA | Paid per registration and per renewal to the budget script. |
| `budgetScript` | **placeholder** | test key | test key | Budget wallet. A P2SH 2-of-3 multisig is recommended. |
| `adminScript` | **placeholder** | test keys | test key | Admin override address. P2SH 2-of-3 multisig, keys held offline. |
| `nRoomNameLease` | 525 600 | 1 440 | 200 | One year of blocks (testnet: a day). |
| `nRoomNameRenewWindow` | 43 200 | 120 | 20 | Renewal opens this many blocks before expiry (30 days). |
| `nRoomNameGrace` | 43 200 | 120 | 20 | Owner-only renewal after expiry (30 days). |

Changing any value later is a new rule version with its own activation height.


2. Names
--------

### 2.1 Source

The room name is the first push of the single OP_RETURN output that
`smsgcreateroom` writes today (max 64 bytes). The daemon index does not store
it today; `smsglistrooms` does not return it (TASK_mobileapp.md D-23).

### 2.2 Normalisation `N(s)`

1. Reject (ineligible) if any byte is ≥ 0x80.
2. ASCII lowercase.
3. Replace `-` and `_` with a space.

Nothing else changes: no collapsing, no trimming. Only the ASCII space
(0x20) is a separator. Tabs, newlines and other control characters, and
leading, trailing or double spaces (including those made by step 3, such as
`new--york` or `-london`), make the name ineligible under §2.3.

### 2.3 Eligibility

A name is **eligible** if `N(s)` matches `^[a-z0-9]+( [a-z0-9]+)*$` and is
1–64 characters long. Ineligible names never own a name.

Clients must still escape every displayed room name. Rooms without a name
(ineligible, duplicate, pre-activation) can carry any bytes in the OP_RETURN.

### 2.4 Display

| Room | Shown as |
|------|----------|
| The room that currently owns name `n` | the on-chain name as written (for example `London`) |
| Any other room (duplicate, ineligible, lapsed, pre-activation) | `<name as written>#<first 12 hex of txid>` |
| Owner room in grace (§6) | name plus an "expired" badge |

`#` can never appear in an eligible name, so a suffixed display cannot be
spoofed by registering a look-alike literal name. The 12 hex characters are
the same ones used in the topic `omega.room.<txid[0:12]>`.


3. Registration transaction (R)
-------------------------------

A type 8 transaction at height `h ≥ nRoomNamesHeight` is a registration for
`N(name)` when **all** hold:

1. The name is eligible.
2. One output pays at least `nRoomNameFee` to `budgetScript`.
3. The name is **free** at `h` (§6). Within one block, transactions are taken
   in block order, so the first valid one wins.

Effect: the name is owned by `owner = payload.vchRoomPubKey`. The room is this
transaction (`room_txid`, topic `omega.room.<txid[0:12]>`). `expiry = h +
nRoomNameLease`. Flags and retention come from the payload.

If any condition fails, the transaction is an ordinary room without a name.
A fee already paid is not refunded, so clients must check availability first
(§9).

Anyone may register a name for any public key. RS uses this to register on
behalf of a buyer, and buyers never send a private key to anyone.


4. Owner update transaction (U)
-------------------------------

A type 8 transaction is an update for name `n` when:

1. `N(name) = n` and `n` is **owned** or in **grace**.
2. At least one input spends an output whose `scriptPubKey` is exactly
   P2PKH(`Hash160(current owner pubkey)`).

**Check condition 2 against the spent output, read from block undo data.**
Never trust a public key pushed in a `scriptSig`: a P2SH output with a
trivial redeem script would let anyone push the owner's public key.

Effects, applied in this order:

| Step | Condition | Effect |
|------|-----------|--------|
| Renew | An output pays ≥ `nRoomNameFee` to `budgetScript` **and** `expiry − nRoomNameRenewWindow ≤ h < expiry + nRoomNameGrace` | `expiry += nRoomNameLease` (from the old expiry, never from `h`) |
| Settings | always | `flags = payload.nFlags`; `retention = payload.nRetentionDays` |
| Transfer | `payload.vchRoomPubKey ≠ owner` | `owner = payload.vchRoomPubKey` |

An update never creates a room. The name keeps its original `room_txid` and
topic. A fee paid outside the window renews nothing, so the RPC must refuse
to build that transaction.

Renewal therefore works only in the last 30 days before expiry and the 30
days of grace. That enforces "1 year only": nobody can stack years.

A type 8 transaction that fails condition 2 is treated as a registration
attempt (§3).


5. Admin override transaction (A)
---------------------------------

A type 8 transaction is an admin override for `N(name)` when the name is
eligible and at least one input spends an output whose `scriptPubKey` equals
`adminScript` (checked from undo data; consensus has already checked the
multisig signatures).

Effect, in any state: the name moves to **this** transaction's room (new
`room_txid` and topic). `owner = payload.vchRoomPubKey`, flags and retention
come from the payload, `expiry = h + nRoomNameLease`, and no fee is
needed. The previous room keeps working, displayed with its suffix.

Used for trademark disputes, for revoking abusive names (override to a key
the admin holds), and for court orders.

**Procedure** for a name that RoomService (RS) holds. An override that lands while a
sale is being signed leaves a buyer who paid and got nothing (§15.6), so the name comes
off sale first:

1. Delist the name in RS. RS withdraws the listing and makes and completes no more
   offers for it.
2. Wait until RS shows no open offer and no unconfirmed transaction for the name.
   If it was sold in the meantime, the override concerns the buyer: decide again.
3. Only then sign the override with 2 of the 3 admin keys, and send it.
4. Once it is confirmed, check the new owner with `smsgnameinfo`. RS reports the owner
   change; confirm there that it was yours.


6. Lease states
---------------

For an owned name with expiry `E`, evaluated at height `h`:

| State | Range | What is possible |
|-------|-------|------------------|
| owned | `h < E` | Owner updates; renewal only when `h ≥ E − W` |
| grace | `E ≤ h < E + G` | Owner can renew (from `E`); registrations by others fail; shown as expired |
| free | `h ≥ E + G`, or never registered | The next valid registration takes the name; the old room stays, suffixed |

`W = nRoomNameRenewWindow`, `G = nRoomNameGrace`. An admin override applies
in every state.


7. Keys
-------

| ID | Rule |
|----|------|
| RN-20 | **Owner key**: the key in the current ownership record. It proves control (spends the owner coin in updates), signs moderation commands and rekey messages, and is **never shared**. |
| RN-21 | **Owner coin**: every R, U and A transaction built by our tools leaves one small output (default 0.001 OMEGA) at P2PKH(owner). The next update spends it. Tools must keep owner coins out of normal coin selection. omegad does this for every output to an address labelled `roomowner:<name>`: automatic coin selection and CoinJoin skip it, `listunspent` still shows it, and a coin selected explicitly can be spent; SMSG never scans with such a key. |
| RN-22 | **Member key** (private mode only): a random secp256k1 key made by the owner's app for each epoch. It is never on-chain. Members import it to read private-mode messages, which are sent to its address. |
| RN-23 | Today's private-room invite hands out the room private key (TASK_mobileapp.md §4.3, §4.6), so every member holds the owner key. That must stop before names are sold: invites carry the member key only. |
| RN-24 | **The name index is the only source** of a name's owner key, flags and retention: `smsgnameinfo` / `smsglistnames`. The room transaction never changes, so `pubkey`, `room_address`, `flags` and `retention_days` from `smsglistrooms` / `smsggetroominfo` still show the **first** owner's key and settings after an update or a transfer. Using them would let a former owner moderate, hide a sold room as private, or send messages only the former owner can read. |


8. Private mode and member removal
----------------------------------

### 8.1 Mode

The mode is the OPEN bit of the current flags (§4). Open: messages go to the
room topic. Private: messages go to the current member key's address, and
apps ignore anything still posted to the topic. Switching is an owner update
(no fee). It is not retroactive.

### 8.2 Rekey message (one tap to remove a member)

Removing a member, or switching to private, starts a new epoch:

1. The owner's app makes a new member key `K`.
2. For each remaining member public key `P_i`: `k_i = HKDF-SHA256(ECDH(e,
   P_i), info = "omega-rekey-v1" ‖ room_txid ‖ epoch)`, then
   `C_i = AES-256-GCM(k_i, nonce = 12 zero bytes, K)`. Each `k_i` is used
   once, so the fixed nonce is safe.
3. Binary message, sent hex-encoded (`decodehex`):

   ```
   "OMRK" | ver u8 = 1 | room_txid 32 | epoch u32 | E (33, ephemeral pubkey)
   | count u16 | count × (C_i 32 + tag 16) | sig 65
   ```

   `sig` is a compact ECDSA signature by the owner key (or a delegated
   moderator key) over SHA-256 of all preceding bytes. Apps verify it against
   the owner in the name index, and check that the epoch increases.
4. Entries carry no member identifiers, so the message does not reveal who
   is a member. Each member derives `k_i` once and tries it on at most
   `count` entries.

Size: 48 bytes per member. One free message (24 000 bytes) carries about
490 members; one paid message (512 KiB) about 10 900.

### 8.3 Transport

* Topic messages cannot be paid on current builds (TASK_mobileapp.md §5.1).
  Send the rekey as a **paid direct message to the address of the previous
  member key**, with `days_retention = 31`. Every current member can open
  the envelope. Only the remaining members can unwrap `K`.
* First private epoch (no previous key): send it on the room topic (free, 48
  hours) and as direct invites.
* A member who is away longer sends a signed `key_request` direct message.
  The owner's or a moderator's app answers automatically with a one-entry
  rekey, unless that member has been removed.
* Members keep old member keys to read history. A removed member keeps what
  they already received.
* Rooms above about 10 000 members need tree-based group keys (MLS, RFC
  9420). That is out of scope for v1.


9. Clients: availability and policy
-----------------------------------

### 9.1 Before paying

Every client checks name state at the tip and the mempool before building a
registration. It also screens the name (§10). A taken or blocked name is
refused before any fee is paid.

A node that is behind can show an owned name as free. omegad's name RPCs
therefore refuse to build R, U and A transactions while the node is in
initial block download, knows a header with more work than its tip, has no
peers, or has its name index below the tip. Clients that build their own
transactions apply the same checks.

A transaction waiting in the mempool stops a new one only if, mined first, it
would change the outcome. Anybody can send a room transaction with any name
for a small network fee, so all others are ignored:

| About to be sent | Stopped by |
|------------------|------------|
| Registration of a free name | A registration that meets every rule of §3, including the fee; an admin override |
| Owner update or renewal | An admin override; an update by the owner that is still waiting (only the owner can send one, and a second renewal would pay for nothing) |
| Admin override | Another admin override |

### 9.2 Old software

Nodes and apps without this index see each update as a separate room. All
gateways must run the new omegad before `nRoomNamesHeight`.


10. Banned names (policy)
-------------------------

Data: `omega_banned_terms.csv`, with columns `term, ascii_form, language,
category, match, action, source, note`.

### 10.1 Matching (normative)

1. Unicode NFKC, then casefold.
2. ASCII form for Latin scripts: strip combining marks (NFKD), map
   `ł→l ß→ss æ→ae ø→o đ→d ı→i œ→oe þ→th ð→d`, replace `- _ . + &` with spaces,
   collapse spaces.
3. Remove every `allow` phrase (whole phrase) from the name first.
4. Test two variants: as is, and with `0→o 1→i 3→e 4→a 5→s 7→t`.
5. `match = word`: the term must appear as whole words or a whole phrase.
   `match = substring`: anywhere, also in the variant with spaces removed.
   Only a short list of safe stems is marked substring.
6. Terms with no ASCII form (Cyrillic, Arabic, CJK …) match the NFKC
   casefolded original name: whole words for scripts with spaces, substring
   for scripts without (Chinese, Japanese, Thai).

Never use substring matching for ordinary terms. It would ban Essex and
Sussex.

### 10.2 Actions

| Action | Effect |
|--------|--------|
| block | Registration refused by app, RS and gateways; hidden from directory and search everywhere |
| reserve | Registration refused for everyone except RS; hidden if anyone else holds it |
| review | Hidden from directory and search until an admin approves it; still joinable by direct link |
| allow | Exception phrase, removed before matching (for example `maine coon`) |

### 10.3 Distribution

The list is a signed, versioned file, signed with the takedown-list admin key
(TASK_mobileapp MQ-07). Gateways and apps apply the newest valid version.

Two external sources are merged on gateways only, never shipped in the app:

* **IWF Keywords List** (child sexual abuse terms). It is licensed to IWF
  Members and must stay private.
* **Proscribed organisations**: Terrorism Act 2000 Schedule 2 (gov.uk and
  legislation.gov.uk, Open Government Licence) and the EU terrorist list.
  Re-import them when they change.

The LDNOOBW part is CC BY 4.0: keep the attribution in a NOTICE file.


11. Reserved names
------------------

| Source | Rule |
|--------|------|
| `omega_reserved_brands.csv`, `reserve = yes` | RS registers these at launch, holds them and never sells them. A verified rights holder gets the name by transfer to their own key, free of charge; they pay renewals from then on. Verification: a request from the brand's official domain plus a company registry check. |
| `omega_reserved_brands.csv`, `reserve = no` | Ordinary words (mars, shell, orange …). Not pre-registered; handled by disputes. |
| banned list `action = reserve` | Official and impersonation names (omega, support, admin …). RS registers and holds them. |

### 11.1 Disputes (terms shown before payment)

* A name identical or confusingly similar to a trademark, registered without
  a legitimate interest and in bad faith, can be moved to the rights holder
  by admin override (§5), without refund. This roughly follows the domain
  dispute policy (UDRP).
* Decisions are case by case: `apple` for fruit growers is legitimate;
  `adidas` for a trainer reseller is not.
* Have a lawyer check the wording.


12. Gateway requirements
------------------------

| ID | Requirement |
|----|-------------|
| GW-01 | Run the new omegad, unpruned (so that an index rebuild always works); answer name queries from `smsgnameinfo` / `smsglistnames`. Never compute name state independently. |
| GW-02 | Directory and search apply §2.4 display and §10 screening. |
| GW-03 | API: name lookup, availability check (tip plus mempool, by the rule of §9.1), directory with paging. |
| GW-04 | IWF and proscribed lists are applied on the gateway only (§10.3). |
| GW-05 | Upgrade before `nRoomNamesHeight`. |
| GW-06 | For a room that owns its name, serve owner key, flags and retention from the name index (RN-24), and filter the directory by those flags. |
| GW-07 | Offer what §15.4 needs: the `smsgnameinfo` answer for a name, and for an outpoint whether it is unspent, with its amount and `scriptPubKey` (`gettxout`, mempool included). Both with the block height and hash they refer to. |


13. App requirements
--------------------

| ID | Requirement |
|----|-------------|
| AP-01 | Registration screen: live availability and screening, fee shown (10 OMEGA plus network fee), dispute terms accepted before paying. |
| AP-02 | Owner screen: expiry date, renew button active only inside the window or grace, transfer to a public key, open/private switch. |
| AP-03 | Private mode per §8: member keys, one-tap remove (rekey), key requests answered automatically. |
| AP-04 | Invites carry the member key only, never the owner key (RN-23). |
| AP-05 | Moderation commands are signed by the owner key and verified against the index owner. |
| AP-06 | Buying a name: §15. The buyer's app makes the new owner key and sends only the public key. With omegad, the receiving wallet creates the key as `getnewaddress "roomowner:<name>"` and sends the `pubkey` from `getaddressinfo`, so the label exists before the owner coin arrives and the coin stays out of coin selection (RN-21); no `setlabel` afterwards. |
| AP-07 | Owner key, flags and retention come from the name index (RN-24), also for verifying moderation commands (AP-05). |


14. Open decisions
------------------

| ID | Decision | Owner |
|----|----------|-------|
| OD-01 | `nRoomNamesHeight` for mainnet and testnet | Rob |
| OD-02 | Budget and admin multisig scripts | Rob |
| OD-03 | ~~Sales channel~~ **Decided:** the app marketplace (`omega.marketplace`), 100 listings at a time, cheapest first (TASK_room_service.md §2) | Rob |
| OD-04 | Dispute terms wording (legal check) | Rob |


15. Selling a name
------------------

A name is sold in **one transaction that pays the seller and transfers the name**.
Both happen or neither does, so there is no escrow, arbiter, refund or timeout. The
buyer signs first. The seller signs last and broadcasts at once, so nobody ever
holds a signed offer.

### 15.1 What the buyer gets

The confirmed transaction alone makes the buyer the owner. **No key or other secret
is sent afterwards.**

| The buyer can | Because |
|---------------|---------|
| Renew, change settings, transfer | The index names the buyer's own key as owner, and the transaction leaves an owner coin for it |
| Moderate | Moderation commands are signed with the owner key and checked against the name index (AP-05, RN-24) |
| Read and post | The topic key of an open room is derived from the public topic |
| Make the room private | The owner makes the member keys (§8) |

The seller's old key has no power left, provided that clients follow RN-24. The room
keeps its txid, topic and history, and the lease keeps its expiry.

### 15.2 Transaction

Type 8, version 3, `nLockTime` 0, every input sequence 0xffffffff, all signatures
`SIGHASH_ALL`.

| | Content |
|---|---------|
| Input 0 | The owner coin: an unspent output to P2PKH(current owner key) |
| Inputs 1… | The buyer's coins, as listed in `name_buy`, in that order |
| Output 0 | `OP_RETURN` with the name as currently displayed, 0 OMEGA |
| Output 1 | The price, to an address of the seller |
| Output 2 | 0.001 OMEGA to P2PKH(buyer's new owner key): the new owner coin |
| Output 3 | Change to the buyer's change address. Left out if it would be dust |
| Payload | version 1, the buyer's flags, the buyer's new owner key (33 bytes), the buyer's retention, max members 0 |

### 15.3 Messages

JSON, UTF-8. Amounts are strings with up to 8 decimals, except `price_omega` in the
listing, a number with up to 2 decimals as in TASK_mobileapp §5.1. `txid` and public
keys are hex. Unknown fields are ignored; a message with another `v` is not.

**Listing**, on topic `omega.marketplace`, sent from `seller_address`:

```json
{"v": 1, "type": "listing", "kind": "room_name", "id": "<32 hex, chosen by the seller>",
 "title": "Room name: london", "category": "digital", "price_omega": 125.5,
 "name": "London", "normalised": "london", "expiry_height": 3912345,
 "expiry": 1712000000, "seller_address": "<address>"}
```

`expiry_height` is the end of the lease the buyer takes over; `expiry` is the end of
the listing (Unix time). A repeated listing keeps its `id` and sets `parent_msgid` to
the first one. `parent_msgid` is the last 20 bytes (40 hex characters) of the 28-byte
ID that `smsgsend` returns. The end of a listing is announced the same way:

```json
{"v": 1, "type": "listing_update", "id": "<listing id>", "status": "sold|withdrawn"}
```

Clients drop a listing or an update whose sender is not its `seller_address`, and an
update from another address than the listing's.

The rest are direct messages (`smsgsend`, free, at most 24 000 bytes), from a fresh
address of the buyer to `seller_address` and back:

| Step | Message |
|------|---------|
| 1. Buyer | `{"v": 1, "type": "name_buy", "listing_id": "...", "name": "london", "owner_pubkey": "02...", "coins": [{"txid": "...", "vout": 0}], "change_address": "...", "flags": 3, "retention_days": 31}` |
| 2. Seller | `{"v": 1, "type": "name_offer", "offer_id": "<32 hex>", "listing_id": "...", "psbt": "<base64, unsigned>", "price": "125.5", "network_fee": "0.00000600", "expires": 1712000000}` |
| 3. Buyer | `{"v": 1, "type": "name_signed", "offer_id": "...", "psbt": "<base64, buyer's inputs signed>"}` |
| 4. Seller | `{"v": 1, "type": "name_result", "offer_id": "...", "txid": "..."}` |
| Refusal | `{"v": 1, "type": "name_refused", "listing_id": "...", "offer_id": "...", "reason": "sold\|expired\|coins\|price\|size\|invalid\|unavailable"}` (`offer_id` from step 3 on) |

* `flags` defaults to 3 (open and moderated), `retention_days` to 31.
* 1 to 10 coins. They are P2PKH, confirmed, and cover the price, the owner coin and the network fee.
* A PSBT holds the previous transaction of each signed input. If step 3 would not fit
  in one message, the buyer first joins the coins into one.
* An offer lapses after 30 minutes and reserves nothing: the first valid
  `name_signed` wins. If a name is sold in the meantime, nothing is spent.
* Both sides delete handled messages with `smsg <id> {"delete": true}`, never with
  `smsgpurge`: a node that has purged messages may hold back its own new ones, because
  peers with more messages of the same hour do not ask it for any.

### 15.4 What the buyer's app must check before signing

**These checks are what protects the buyer's money.** Anyone can publish a listing, and
a stolen message key can send an offer. A transaction whose input 0 is not the real
owner coin is still a valid transaction: it pays the seller and transfers nothing. The
app refuses to sign unless all of these hold:

1. `smsgnameinfo` says the name is `owned`, with the listed `expiry_height` or a later one.
2. Input 0 is unspent and its `scriptPubKey` is P2PKH of the `owner_pubkey` in that answer.
   **The app asks at least two gateways for checks 1 and 2** (GW-07), so that one dishonest
   gateway cannot sell a fake. Each must answer, be at most 2 blocks behind the other, and
   give the same owner key, expiry and owner coin. One missing or different answer: no
   signature. For now the gateways are different servers at different hosting providers, so
   that one broken-into server or provider is not enough; once independent gateways exist,
   they have different operators. The app picks them; it never takes a gateway address from
   a listing or an offer.
3. The other inputs are exactly the coins from `name_buy`.
4. The outputs are exactly those of §15.2: output 0 is this name, output 1 is at most the
   listed price, output 2 pays the new owner key, output 3 pays the change address.
5. The payload holds the new owner key and the flags and retention asked for.
6. Inputs minus outputs equal `network_fee`, which is at most 0.001 OMEGA.

The app signs only its own inputs, never pays for a name in any other way (whatever a
message says), and shows the name as bought only when `smsgnameinfo` names the new key
as owner.

**After signing, the app locks the coins of that offer until the sale confirms or is dropped.**
Until then nothing else may spend them: no payment, no other purchase, no joining of coins. A
wallet that picks one of them for something else makes either the sale or the other payment fail.

* The lock is written before `name_signed` is sent, and it survives a restart of the app.
  `lockunspent` of omegad does not: it is set again at every start.
* Confirmed: the transaction that spends the coins is in a block.
* Dropped: the seller answered `name_refused` for this offer, or the offer has lapsed and at
  least two gateways know no transaction that spends the coins, neither in the mempool nor in a block.
* A lapsed offer is still signed: the seller could send it until one of its coins is spent. A buyer
  who wants to be sure sends one of the coins to themselves.

### 15.5 What the seller must check before signing

1. The offer is its own, has not lapsed, and the listing is still live.
2. The unsigned transaction is byte for byte the one it offered.
3. Every input of the buyer is signed with `SIGHASH_ALL`, unspent in the chain and the
   mempool, and has the amount the offer was built with. Price, owner coin, change and
   network fee are checked against the listing and these amounts again. The signatures are
   verified **before** the seller's wallet sees the transaction: the wallet would also sign
   a coin of the seller's that the buyer has named as their own.
4. The name is still `owned` by its key, input 0 is still unspent (mempool included), and
   no admin override for the name is in the mempool. Other transactions with the name
   change nothing and do not stop a sale (§9.1).

Then it signs, runs `testmempoolaccept` and broadcasts in one step. **It never sends
anyone something it has signed.** The name counts as sold once the sale is final (§16). If the
buyer spends the coins elsewhere first, the transfer fails with the payment.

**A dropped sale is made impossible.** Once broadcast, anybody may have a copy of the sale. When
the seller gives up a sale that it has signed, it spends the owner coin back to its own owner key:

* The name is still the seller's: an owner update that changes nothing (§4).
* The name has another owner, for example after an override: an ordinary transaction. An update
  by somebody who does not own the name would be a plain room (§4) and change nothing else.

Once that is mined, no copy of the sale can be. If a copy is mined first, the sale is
done after all, or the price has to be refunded (§15.6).

### 15.6 What remains

An admin override (§5), or the lease and its grace ending, between the checks and the
block would make the transaction a payment without a transfer. The seller does not sell
a name with fewer than 1,440 blocks left on its lease (fewer on test networks, whose
leases are short), and refunds the price by hand if an override ever hits that gap. A sale
that was still unconfirmed when the override was mined is dropped and made impossible (§15.5).


16. RoomService: finality, lost names, reorganisations
-------------------------------------------------------

Omega is mined with X11, which ASICs can out-mine: anyone with enough of them can undo
any number of blocks. Only a ChainLock stops that.

**Final.** While ChainLocks are on (`SPORK_19_CHAINLOCKS_ENABLED` active), a transaction of RS
(registration, renewal, split, sale, void) is final only once its block is ChainLocked; no
depth is enough, and an InstantSend lock does not count. RS's `final_depth` (default 6)
counts only while spork 19 is off. Until a transaction is final, RS does not count its effect:
a name is not RS's, a sale is not done. A conflict (the coins spent by another transaction)
is final in the same way, once the block that holds that transaction is final.

**The best ChainLock falls behind.** If it is more than 5 blocks behind the tip, or there is
none, RS raises the alert `chainlock_lag` and nothing new becomes final until it has caught
up. RS's node may be cut off from the masternodes, on a chain that will lose. Sending does
not wait: registrations, renewals, splits and voids go out as usual. `rs check` shows
spork 19 and how far the best ChainLock is behind the tip.

`final_depth` keeps its other two uses: renewals start that many blocks into the renewal
window, and a name is not listed for sale with less than that margin left on its lease.

**Lost names.** When a name that RS is registering turns out to belong to someone else, after
a reorganisation or otherwise, RS raises the alert `race_lost` at once and marks the name lost;
it does not wait until its own registration is mined. That transaction is left alone: if it is
mined, its name fee goes to the budget and it makes a room `<name>#…` (§2.4), as with any lost
race. If a reorganisation later gives the name to RS after all, RS takes it back.

**Reorganisations.** After a reorganisation RS sends its own transactions that are in no block
again at once with `sendrawtransaction`, parents first, leaving out registrations and renewals
of names that someone else now has. omegad puts them back in its mempool but passes them on only
when its wallet resends them, much later; for a transaction in the mempool `sendrawtransaction`
relays it again. Otherwise no other node would have them, and a rival could take the names meanwhile.
