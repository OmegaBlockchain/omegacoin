Task: Room names in omegacoin (phase 1 of RoomService)
======================================================

Target: omegacoin (Dash 19.x base with Particl SMSG). Run Claude Code from
the repository root. Put this file and `ROOM_NAMES_SPEC.md` in `doc/`.

The spec is the source of truth. If this task and the spec disagree, stop
and ask.


1. Working rules (from Rob)
---------------------------

* State your assumptions before implementing anything non-trivial. Never
  guess a missing requirement: name the issue, ask one precise question and
  wait.
* Push back on flawed approaches. Explain the concrete risk and propose an
  alternative.
* Prefer the simplest correct solution. No speculative abstractions.
* Touch only the scope below. No opportunistic refactors, clean-ups or
  deletions without approval.
* Non-trivial logic: write the tests first. Algorithms: naive correct
  version first, then optimise if measurements say so.
* Comments and messages in British English.
* After each step, report: what changed and why, what you left untouched on
  purpose, risks and uncertainties. Quantify where you can.


2. Goal
-------

Implement name ownership (spec §2–§6, §9.1) as an **index rule** on top of
the existing `TRANSACTION_SMSG_ROOM`, plus the RPCs RoomService and the app
need. No consensus change, no hard fork.


3. Code facts (checked at `dcbd2dd`; re-check before you rely on them)
----------------------------------------------------------------------

| Fact | Where |
|------|-------|
| Payload `CSmsgRoomTx {nVersion, nFlags, vchRoomPubKey (33), nRetentionDays (1–31), nMaxMembers}`; flags `SMSG_ROOM_OPEN = 1`, `SMSG_ROOM_MODERATED = 2` | `src/evo/smsgroomtx.h` |
| Validity: version, pubkey, retention, flags only. **No name check**, no fee rule | `src/evo/smsgroomtx.cpp` `CheckSmsgRoomTx` |
| Activation `nSmsgRoomHeight` (mainnet 3 200 000) | `src/evo/specialtxman.cpp`, `src/chainparams.cpp` |
| Name stored only in the OP_RETURN (≤ 64 bytes; RPC rejects control chars and `< > & " ' %`) | `src/smsg/rpcsmessage.cpp` `smsgcreateroom` (~line 2850) |
| `smsgcreateroom` generates the room key, imports it into the **wallet** (label `room:<name>`), and auto-subscribes the topic `omega.room.<txid[0:12]>` | same; `CSMSG::ImportPrivkey` in `src/smsg/smessage.cpp` |
| Room index: `SmsgRoomIndex : BaseIndex`, key `('R', txid)`, entry has no name; `Rewind` erases on disconnect | `src/index/smsgroomindex.{h,cpp}`; started in `src/init.cpp` (~line 279) |
| Block undo data: `UndoReadFromDisk(CBlockUndo&, const CBlockIndex*)` | `src/validation.h` |
| Relay policy: one OP_RETURN per transaction, data ≤ 83 bytes; value on an OP_RETURN output is allowed | `src/policy/policy.cpp`, `src/script/standard.h` |
| Mempool chains: 25 ancestors / 25 descendants; wallet spends unconfirmed change by default | `src/validation.h`, `src/wallet/wallet.h` |
| `lockunspent` has no persistent option: locks are lost on restart | `src/wallet/rpcwallet.cpp` |
| Kill-switch bit `MEMPOOL_SMSG_ROOM` can block room transactions | `src/validation.cpp` (~line 509), `doc/killswitch.md` |
| Functional tests exist for SMSG | `test/functional/feature_killswitch_smsg*.py`, `rpc_smsg_bucketread.py` |


4. Scope
--------

### In scope

| ID | Item |
|----|------|
| RD-01 | Parameters of spec §1 in chainparams (mainnet and testnet values as placeholders, clearly marked `TODO(Rob)`; regtest values usable for tests). |
| RD-02 | A pure rules module, for example `src/smsg/roomnames.{h,cpp}`: normalisation, eligibility, classification of a type 8 transaction as R, U, A or plain, and the state machine of spec §3–§6. No I/O, no globals, so it can be unit-tested with synthetic events. |
| RD-03 | Index integration: name records keyed by normalised name, plus per-block undo records so `Rewind` restores the previous state exactly. Extend `SmsgRoomIndex` or add a sibling index; say which and why before coding. A DB version bump that forces this index to rebuild is acceptable. |
| RD-04 | Owner-input and admin-input checks read the **spent outputs from block undo data**. Never trust a `scriptSig` push (spec §4). |
| RD-05 | Decode the OP_RETURN name in the index, so `smsglistrooms` / `smsggetroominfo` can add `name`, `kind` (`room`, `update`, `admin`) and `owns_name`. Additive fields only. By default, `smsglistrooms` hides `kind = update`; a new optional argument includes them. |
| RD-06 | New RPCs (§5). |
| RD-07 | Unit tests and a functional test `test/functional/feature_room_names.py` (§6). |
| RD-08 | Documentation: `doc/rpc_commands.md`, release notes, and help text. |

### Out of scope (do not touch)

* `CheckSmsgRoomTx`, the payload format, and any consensus or validation
  code.
* `smsgcreateroom` behaviour. It keeps working exactly as it does now.
* Gateway, app, banned list, reserved lists, rekey messages: other tasks.


5. RPCs
-------

| RPC | Behaviour |
|-----|-----------|
| `smsgregistername "name" ( flags retention_days "owner_pubkey" subscribe )` | Refuses ineligible names, and names not free at the tip or with a conflicting transaction in the mempool (spec §9.1). Builds a type 8 transaction with the OP_RETURN name, an output of `nRoomNameFee` to `budgetScript`, and an owner coin (0.001 OMEGA, overridable) to P2PKH(owner), then funds and broadcasts it. Without `owner_pubkey`, it generates the key, imports it into the wallet (label `roomowner:<name>`) and locks the owner coin. `subscribe` defaults to **false**, unlike `smsgcreateroom`. Returns `txid, name, normalised, topic, owner_pubkey, owner_address, fee, projected expiry`. |
| `smsgupdatename "name" {"renew":bool, "flags":n, "retention_days":n, "new_owner_pubkey":"hex"}` | Requires the owner key in the wallet. Spends the owner coin with coin control, adds the fee output only if `renew` and inside the window or grace (otherwise it errors), and leaves a new owner coin for the resulting owner. |
| `smsgnameinfo "name"` | State (`free`, `owned`, `grace`), display name, normalised, `room_txid`, topic, owner pubkey and address, flags, retention, registration height, expiry, renew-window start, grace end, blocks remaining. |
| `smsglistnames ( {"owner_pubkey":..., "state":..., "expiring_within":n, "start":n, "count":n} )` | Paged list for RS and gateways. |
| `smsgadminname "name" "owner_pubkey" ( flags retention_days )` | Builds an **unsigned** admin override spending an `adminScript` output, for offline 2-of-3 signing. Use PSBT if Dash PSBT carries `vExtraPayload` for special transactions. Verify that first; if it does not, return raw hex for `signrawtransactionwithkey` on each signer, and report which path you chose. |

Owner coins must not be spent by ordinary sends. Because `lockunspent` is not
persistent here, propose one of these and wait for approval: (a) RS re-locks
owner coins at start-up, or (b) the wallet skips outputs to addresses
labelled `roomowner:` during automatic coin selection.


6. Tests first
--------------

Unit (`src/test/room_names_tests.cpp`):

* Normalisation and eligibility, including non-ASCII, `#`, case, `-` and `_`,
  64-character boundary, collapsed spaces.
* State machine with synthetic events: register; second registration in the
  same block (block order wins); renew at `E − W − 1` (rejected) and `E − W`
  (accepted); renew in grace (expiry counts from the old `E`); registration by
  another key in grace (fails); free at `E + G`, then re-registration;
  transfer; flags change; admin override in each state.
* Owner proof: a P2SH spend that pushes the owner pubkey must **not** count.
* Rewind: connect then disconnect blocks in every state; the stored records
  must equal the earlier snapshot byte for byte.

Functional (`feature_room_names.py`, regtest with 200 / 20 / 20 block
parameters):

* Register, check `smsgnameinfo`, duplicate registration shows a suffixed
  room, renew in window, lapse, re-register by a second node, transfer to a
  second node's key, admin override signed by 2 of 3 test keys.
* Reorg across a registration and a renewal; both nodes agree afterwards.
* 100 registrations in one batch from one wallet: report how it behaves
  against the 25-transaction mempool chain limit, with and without coins
  pre-split.


7. Step plan (stop for review after each step)
----------------------------------------------

1. Read the spec and the files in §3. Post your assumptions and questions.
   Wait.
2. Write the unit tests for RD-02 (they fail). Wait.
3. Implement RD-02 until the tests pass.
4. Index integration (RD-03, RD-04, RD-05) with rewind tests.
5. RPCs (RD-06) and the functional test.
6. Performance report: name lookup cost, per-block indexing cost with 100
   room transactions in a block, index size per 10 000 names, and rebuild
   time from `nSmsgRoomHeight`.
7. Documentation (RD-08) and a final summary.


8. Acceptance criteria
----------------------

* No new test failures; the five known failures below stay documented;
  consensus code unchanged (show the diff).
* Unit and functional tests in §6 pass.
* Two nodes that see the same chain return identical `smsgnameinfo` for
  every name, including after a reorg.
* `smsgcreateroom` output and behaviour unchanged.
* Lookup by name does not scan; it is a key lookup.


9. Known unit test failures (before this task, 17 December 2026)
-----------------------------------------------------------------

Present at `dcbd2dd`, unrelated to room names. Not fixed here; they become a
separate task after step 7, in this order.

| Test | Cause |
|------|-------|
| `bloom_tests` | Test keys use Dash's private key format (prefix 204); Omega uses 125. The invalid key aborts the test, its fixture never cleans up, and about 500 later fixtures abort on a duplicate `AddArg`. |
| `descriptor_tests/descriptor_test` | Same cause: Dash private key format in the test vectors. |
| `block_reward_reallocation_tests` | Expects Dash block rewards; needs Omega's real rewards. |
| `denialofservice_tests/DoS_mapOrphans` | Assumes transactions of about 200 bytes when testing orphan eviction by size. |
| `rpc_tests/rpc_rawsign` | Dash mainnet P2SH address (`7…`, prefix 16) in the test; Omega mainnet uses 15. Seemed to pass in the full run: it never ran there (see "Baseline reconciliation" below). |
| `checkdatasig_tests/checkdatasig_test` | `da61ce0` skipped `CheckPubKeyEncoding` for an empty signature (mempool only: STRICTENC is not a block flag). **Fixed** in a separate commit, with a Schnorr regression test. |

Functional: `feature_dip0020_activation.py` expects DIP0020 opcodes to be
disabled before activation, but `3c32e99` (bury old fork activations) enables
them from `nSchnorrHeight`. The functional tests need the `dash_hash` module
(`~/ftvenv`) and `BITCOIND`/`BITCOINCLI` pointing at `omegad`/`omega-cli`.

Also: the `depends` libevent no longer links against the current glibc
(`sysctl`); builds currently use the system libraries.

Fixed in the test-fix task (test code only; all failed the same way on the
guix build):
* Framework `MY_VERSION` 70228 was below `MIN_PEER_PROTO_VERSION` (70232,
  raised in 671ef20b6), so the node disconnected every mininode peer. Now
  70232, still below `MIN_SMSG_PROTO_VERSION`. Fixes `rpc_blockchain.py`
  (waitforblockheight), `p2p_node_network_limited.py`, `p2p_blockfilters.py`
  and other p2p tests.
* `feature_pruning.py` (extended): the large blocks paid Bitcoin's subsidy
  (bad-cb-amount), so the chain stayed at 17 MiB. They now pay 0 (the output
  is unspendable) and `submitblock` results are checked.
* `rpc_blockchain.py`: `gettxoutsetinfo` total is Omega's (581838.484848).
* `p2p_node_network_limited.py`: Omega also advertises `NODE_SMSG` (1 << 24).
* `feature_txindex.py`: expects the coinbase value less the fee, not 50.

Test changes adapting to Omega behaviour, with the commit that introduced it:
* Subsidy and premine (f3b1b68f5, 4 March 2026, "omega blockchain
  customisation"; confirmed by Rob with the `rpc_blockchain.py` total):
  `create_coinbase` pays `get_regtest_block_subsidy` (a port of
  `GetBlockSubsidy`, matches the node at heights 1-1200); amounts in
  `rpc_blockchain.py`, `feature_txindex.py`, `p2p_invalid_tx.py` (orphan
  amounts scaled to the 10-coin coinbase) and `p2p_blocksonly.py` (block 1
  pays the premine).
* `MIN_PEER_PROTO_VERSION` 70232 (671ef20b6, 10 May 2026): framework
  `MY_VERSION` (confirmed).
* `NODE_SMSG` advertised (acb6f067e, 21 March 2026):
  `p2p_node_network_limited.py` (confirmed).

* `masternodelist status` reports `WAITING_CONFIRMATION` while a
  masternode's confirmedHash is null (65a3e6419, 27 March 2026; confirmed
  by Rob: only the status string). DashTestFramework setup now mines until
  every masternode is confirmed (at most 5 blocks): 15 of the 23 masternode
  tests pass, none regresses. Still failing: feature_dip3_v19,
  feature_llmq_data_recovery, feature_llmq_hpmn, feature_llmq_is_cl_conflicts,
  feature_llmq_is_migration, feature_llmq_simplepose, rpc_net.
* Orphan pool limited by bytes, not count (b7c11b02e, 11 May 2026;
  confirmed): `DoS_mapOrphans` now checks the byte-limit bounds using the
  sizes of the orphans it stores, with limits that force eviction.

Masternode tests still failing with the setup change (investigated 18 Dec):
* Liveness ban (0056435bd, consensus): its lookback was nSuperblockCycle / 2,
  5 blocks on regtest, which banned most test masternodes, including quorum
  members (`feature_llmq_is_migration`, `feature_llmq_data_recovery`). Fixed
  (Rob, 18 Dec): own consensus parameter `nMNLivenessLookback` from
  `nMNLivenessLookbackHeight`, the old rule below it. Mainnet 17,500 from 0
  (unchanged, asserted equal to 35000 / 2); testnet 2,880 from 0 (Rob:
  testnet is restarted from genesis, no history to protect); devnet
  unchanged; regtest off, `-mnlivenesslookback=<n>` switches it on. From the
  same height the check interval is lookback / 2 and the registration grace
  2 × lookback (lookback / 4 after the purge), Rob, 18 Dec: mainnet stays
  8,750 / 35,000 / 4,375 (asserted); testnet daily check, four days' grace.
  New tests: `mn_liveness_params` (unit) and `feature_llmq_liveness.py`.
  Both tests above now pass.
* `feature_llmq_is_cl_conflicts` (intermittent, passed 2 of 3): on regtest
  V19 and DIP0024 share a 300-block window (upstream params, cee3476e3 and
  644470631) and activate together at 902. Recovered signatures made under
  the legacy BLS scheme just before the switch fail batch verification on a
  node that switched, which bans the honest sender ("invalid recSig from
  other node"), and 4 of 4 signing fails. Historical on mainnet and testnet
  (V19 long active).
* `feature_llmq_data_recovery` (intermittent: failed once in the full run at
  1e0ba7d4f, then passed 8 of 8 alone there and 8 of 8 at 594e3ea8f): after
  reindexing the masternodes the test waits for one quorum
  (`quorum_hash_recover`) to recover its key shares, then expects a ChainLock
  on the tip. Either of the two active quorums can be picked to sign it; in
  the failed run it was the other one, for which three nodes still lacked
  their shares, so no ChainLock formed. Test not changed. Not related to the
  startup rewind, which never ran in this test.
* HPMN collateral 10000 (b1abfd9a9, 25 March 2026, "fork prep"; confirmed
  by Rob): framework `HIGHPERFORMANCE_MASTERNODE_COLLATERAL` and
  `feature_llmq_hpmn.py` updated; `feature_dip3_v19` passes.
  `feature_llmq_hpmn` then fails in `test_hpmn_payments`: an HPMN is paid 10
  blocks in a row, the test expected 4. HPMN `voting_weight` (consecutive
  payments) is 10, changed in the same commit; confirmed by Rob (payments
  proportional to collateral). Test updated.
* `feature_llmq_simplepose`: two causes.
  1. `force_old_mn_proto` restarts a masternode with `-pushversion=70216`.
     Below MIN_PEER_PROTO_VERSION (70232, 671ef20b6) node 0 disconnects it
     ("obsolete version"), so it has no peers and is never PoSe-punished.
     Test changed to 70232 (connectable, below MIN_MASTERNODE_PROTO_VERSION
     70233 for DKGs); confirmed by Rob, 18 December.
  2. Intermittent: b7c11b02e moved the block download timeout
     (nDownloadingSince and its check) from real time (GetTimeMicros) to
     mockable time (GetTime<>). The test's 601 s mocktime jumps, taken while
     a block is in flight, disconnect the only block peer ("Timeout
     downloading block"), leaving a node with no peers. Production is
     unaffected without mocktime (`setmocktime` is regtest-only; the
     debug-only `-mocktime` startup option works on any network and freezes
     the timeout). With the timeout back on real
     time (experiment only, not applied) the test passed 2 of 2. Rob, 18
     December: keep the node code (live nodes never run on mock time); fix
     the test. `sync_blocks_before_jump()` syncs the connected nodes before
     each 601 s jump; passes 3 of 3. Other tests that jump mocktime while
     blocks are in flight can fail the same way.
* `rpc_net`: passes alone; the failure was an RPC port clash in parallel
  runs.

p2p tests hidden from 671ef20b6 (10 May) until the `MY_VERSION` fix: the
block sync and relay ones (p2p_invalid_block, p2p_unrequested_blocks,
p2p_sendheaders, p2p_sendheaders_compressed, p2p_compactblocks,
p2p_fingerprint, p2p_blocksonly, p2p_invalid_tx) now pass; each failed
only because of the subsidy or premine. No node bug found. They are the
first functional coverage of the b7c11b02e sync rewrite (11 May), which
came a day after the tests stopped connecting. p2p_instantsend and
p2p_quorum_data pass with the `WAITING_CONFIRMATION` setup change.

No p2p functional coverage of SMSG relay: test peers connect at 70232,
below `MIN_SMSG_PROTO_VERSION` (70234), so the node never sends them SMSG
messages and the framework has no SMSG message types.
`feature_killswitch.py` connects one peer at 70236 but ignores every SMSG
message. Only node-to-node tests (for example `feature_room_names.py`)
exercise SMSG between peers.

Also failing before this task (found in step 5, identical on the guix
build of `dcbd2dd`), added to the same separate task: functional
`wallet_basic.py`, `rpc_psbt.py` and `wallet_labels.py` (Dash reward and
fee values), and `test/lint/check-rpc-mappings.py` (does not parse
`src/smsg/rpcsmessage.cpp`, so every `smsg*` conversion entry fails with
`KeyError`).


Baseline reconciliation (Rob's item 0, 18 December 2026, HEAD `bae161c5f`)
-----------------------------------------------------------------------------

My earlier "full unit suite" runs were one process
(`test_dash --run_test='!bloom_tests'`, later unfiltered) and I counted only
error lines. The first abort (bloom's `assert(fValid)`, or descriptor's
memory access violation once bloom was excluded) makes Boost abort every
later case: the detailed report at HEAD shows 77 of 645 cases passed and 567
aborted. Those runs covered only the 28 suites before `descriptor_tests`.
Results that counted are per file (`make -k check`) or per named suite.

Commands (out-of-tree build): `make -k check -j4` (each test file in its own
process); functional:
`BITCOIND=…/omegad BITCOINCLI=…/omega-cli test/functional/test_runner.py
--jobs=4 --extended` from the build directory's symlinked runner (it has no
`--configfile`; without `BITCOIND` it looks for `dashd`).

Unit, `make -k check`: 19 of 113 files fail.

| File | First cause |
|------|-------------|
| `bloom_tests` | Dash WIF (204): `assert(fValid)` |
| `descriptor_tests` | Dash WIF (204) |
| `key_tests`, `key_io_tests` | Dash key and address vectors |
| `util_tests` (`message_verify`), `governance_validators_tests`, `rpc_tests` (`rpc_rawsign`) | Dash addresses |
| `subsidy_tests`, `wallet_tests`, `block_reward_reallocation_tests` | Dash amounts (BRR: see item 7) |
| `evo_deterministicmns_tests` | `SelectUTXOs` assert: Omega coinbases too small for the amounts |
| `miner_tests`, `validation_block_tests` | coinbase pays the 580,000 premine at height 2 (`bad-cb-amount`); not yet traced |
| `pow_tests` | Dash difficulty vectors, then `GetAncestor` assert (`pindexWalk->pprev`) |
| `evo_utils_tests` | mainnet quorum types differ |
| `coinjoin_tests` | CoinJoin reported disabled |
| `init_tests` | wallet dir returned with a trailing `/` |
| `validation_chainstate_tests` | segfault: `FlushBlockFile` reads `m_blockfile_info[m_last_blockfile]` on a chainstate with no block index loaded (vector most likely empty); test-only path, a live node loads the index first. Code from b7c11b02e |
| `killswitch_tests.cpp` | harness: six suites in one file, the make rule builds no valid filter, so none run |

`make check` writes `*.cpp.log` next to the sources in an out-of-tree
build (113 files, gitignored; moved out).

Per file with each file's suites joined into one filter (so
`killswitch_tests.cpp` runs), after items 3, 4 and 6: 16 of 113 fail; bloom,
descriptor and rpc now pass. Newly visible: `killswitch_tests/
rpc_every_method_classified` fails because seven RPCs are in none of the kill
table, `NeverDisableRPC` or `ReviewedNotKillableRPC`: `smsgadminname`,
`smsglistnames`, `smsgnameinfo`, `smsgregistername`, `smsgupdatename`
(room names, 00e73e89c, this task) and `smsgbucketindex`,
`smsgbucketmessages` (9501efd07). Classification awaits Rob. `miner_tests`
takes about 30 minutes before failing (118 checks), as at HEAD.

`rpc_rawsign` (corrects the entry above): it never passed in a full run; it
never ran there (aborted with everything after `descriptor_tests`). It fails
whenever it runs (Dash prefixes 16 and 204; no Omega network accepts them).

Functional, `--extended`: 153 passed, 36 failed, 3 skipped (`interface_zmq`,
`interface_zmq_dash`, `wallet_upgradewallet`).

| Test | First cause |
|------|-------------|
| `feature_addressindex`, `feature_csv_activation`, `interface_rest`, `mempool_accept`, `mempool_reorg`, `mempool_resurrect`, `mempool_spend_coinbase`, `rpc_txoutproof`, `rpc_rawtransaction`, `rpc_fundrawtransaction`, `rpc_fundrawtransaction_hd`, `wallet_backup`, `wallet_balance`, `wallet_basic`, `wallet_labels`, `wallet_txn_clone` (2 variants), `wallet_txn_doublespend` (2 variants), `rpc_psbt` | Dash rewards (500 per block; Omega 580,000 premine, then 10) |
| `feature_block` | line 818: BIP30 duplicate copies block 1's coinbase (the premine); see item 1 |
| `feature_bip68_sequence`, `feature_nulldummy`, `feature_dip0020_activation` | rules enforced from height 1 (3c32e99); see item 2 |
| `feature_dip3_deterministicmns` | `bad-cb-payee`: framework `get_masternode_payment` is Dash's formula; Omega pays 80% to height 33,000; see item 1 |
| `feature_dbcrash` | **after a simulated crash the node cannot restart: "Unable to replay blocks. You will need to rebuild the database using -reindex-chainstate"**. Not yet investigated |
| `feature_config_args` | fails alone too: restart with `-conf` cannot bind its P2P port ("probably already running"); not yet investigated |
| `feature_utxo_set_hash`, `rpc_dumptxoutset`, `rpc_getblockstats` | Dash hashes or saved Dash chain data |
| `feature_fee_estimation` | `too-long-mempool-chain` (25 ancestors); not yet investigated |
| `rpc_help` | RPC categories differ |
| `wallet_multiwallet` (2 variants) | expected error text `boost::filesystem::create_directory:`, got `create_directories: File exists` |
| `tool_wallet` | hard-codes `src/dash-wallet` (Omega: `omega-wallet`) |
| `p2p_addrv2_relay` | passes alone: intermittent under `--jobs=4` |

Baseline at `dcbd2dd` (version bump before this task, 18 December 2026)
------------------------------------------------------------------------

Detached worktree and its own out-of-tree build, same commands as above
(functional `--extended`, `--jobs=3`; unit per file, suites joined with `:`).

* Functional: 90 fail at `dcbd2dd`, 36 at `bae161c5f`. Every test failing
  at `bae161c5f` also fails at `dcbd2dd`; none fails at HEAD and passes at
  `dcbd2dd`.
* Unit: 22 files fail at `dcbd2dd`, 16 at HEAD; compared case by case, no
  case fails at HEAD and passes at `dcbd2dd`. `killswitch_tests` at
  `dcbd2dd` fails on `smsgbucketindex` and `smsgbucketmessages` only;
  `miner_tests` takes about 30 minutes and fails 118 checks at both.

`feature_dbcrash` (fails 3 of 3 at HEAD and 3 of 3 at `dcbd2dd`, each run
a different seed). Cause, two older pieces together:

1. `e60dc000c` (22 April 2026, "improved crash and recovery handling"):
   after an unclean shutdown (marker `<datadir>/.startup-incomplete`,
   written at every start, cleared at the end of `Shutdown()`),
   `RewindBlockDatabase` disconnects up to 20 blocks at startup. Each
   `DisconnectTip` can flush the coins cache, non-atomically.
2. Dash `e91f9503c` (2020): `ReplayBlocks` refuses to recover an
   interrupted flush whose new head is not a descendant of the old head
   ("recovery from a db crash during a fork is not supported yet"). Dash
   kept its test passing by disabling the test's reorgs; it never rewinds.

A crash during the startup rewind leaves the coins DB between two heads
with the new one below the old; every later start refuses, and the node
needs `-reindex-chainstate`. In production: a power cut during the restart
after a power cut. The node also hung for 8 minutes in shutdown after the
failed start ("Waiting for HTTP event thread to exit") while the test's
RPC client held a connection. Check: a scratch copy of the test that
deletes the marker before each restart (so no rewind) passes 2 of 2.

Fix (Rob, option A): both rewind triggers removed (unclean-shutdown marker
with its file and start-up warning, and the load-error path), the rest of
`e60dc000c` kept; `ReplayBlocks` finishes interrupted flushes as in Bitcoin
and Dash. Checked first on regtest, default `-dbcache`: on-disk tip 150
(forced flush), 10 more blocks in memory, `kill -9`, restart: the rewind
ran (150 to 130) without writing coins, and the reload found tip 150 again.
So with the default cache it never reached disk; with a small `-dbcache`
(the test uses 4 MiB) each `DisconnectTip` flushed. Later, not now: Dash
#5477 (`ReplayBlocks` rollback with evodb and the extra indexes).
Acceptance: `feature_dbcrash` 3 of 3; `feature_reindex`, `feature_abortnode`,
`feature_room_names_crash` and `feature_room_index_prune` pass.

Full runs at 594e3ea8f (before this fix): functional `--extended` 27 fail
(36 at bae161c5f), per-file unit 13 of 114 fail (16 of 113 before). No
regression: `feature_llmq_is_cl_conflicts` failed once in the suite (the
intermittent failure above) and then passed 5 of 5 alone.
`feature_room_names_crash` failed in the suite only because the test was
edited for this fix during the run; as committed it passes.

Full runs at 1e0ba7d4f (after this fix; tree clean and unchanged throughout):
functional `--extended` 25 fail, 164 pass, 3 skipped; per-file unit the same
13 of 114 with the same failing checks. Against 594e3ea8f, `feature_dbcrash`,
`feature_room_names_crash` and `feature_llmq_is_cl_conflicts` now pass and
`feature_llmq_data_recovery` failed. No regression.

Later item: after a failed start, shutdown hung 8 minutes at "Waiting for
HTTP event thread to exit" while an RPC client (the test) held a connection
open; it ended when the test closed it. Likely the libevent loop waiting
on that connection; not yet investigated.

`validation_chainstate_tests` segfault: fixed (Rob's item 3).
`BlockManager::FlushBlockFile` returns when `m_blockfile_info` is empty
and asserts `m_last_blockfile` is in range, as Bitcoin Core does.

**`smsgpurge` silences a node** (daemon bug, found in RoomService phase 2D; its
own task, after phase 2E, and **before the gateway implements takedowns**). In the
bucket sync (`smessage.cpp`) a peer asks a node for the messages of an hour only if
that node reports more active messages than the peer has, or as many with another
hash. `smsgpurge` lowers that number. So a node that has purged a message may no
longer pass on its own new messages of that hour to peers that still have it, and
nothing tells anybody. A gateway that purges for a takedown would silence its own
users for the rest of that hour. Seen on two real nodes: the node that purged had 7
messages, 5 of them active, the other 6 of 6, and an answer never arrived. Likely
fix: purged messages still count for the sync. Until then RoomService deletes from
its inbox only, and nobody should use `smsgpurge` on a node that sends.

### Release checklist

Before the first name is sold (Rob, 19 December 2026):

- [ ] Every gateway reads owner key, flags and retention of named rooms from
      `smsgnameinfo` / `smsglistnames`, not from `smsglistrooms` / `smsggetroominfo`
      (spec RN-24, GW-06).
- [ ] The gateway's RPC allowlist (`internal/daemon/allowlist.go`) has `smsgnameinfo` and
      `smsglistnames`, and `gettxout` for the owner coin check (spec GW-07).
- [ ] The `smsgpurge` bug above is fixed before any gateway uses it for takedowns.


10. Decisions (Rob, review of steps 2 and 3, 17 December 2026)
-------------------------------------------------------------

* Normalisation: only the ASCII space is a separator; no collapsing or
  trimming (spec §2.2 updated).
* Other step 2 assumptions approved: a raw push over 64 bytes gives no
  name; exactly one OP_RETURN output, first item a data push in any
  encoding; one output must pay the whole fee; admin before update before
  registration; an update never changes the display name; nothing counts
  before `nRoomNamesHeight`.
* `roomnames::ConnectBlock` throws on a spent/input mismatch. The index must
  catch it, log it and stop itself cleanly. It must never take the node down.
* Fail closed: an empty `budgetScript` means no registration or renewal
  counts; an empty `adminScript` means no override counts. The node refuses
  to start if `nRoomNamesHeight` is set on mainnet or testnet while either
  script is still a placeholder.
* `smsgregistername` never returns a WIF.
* Prune floor: the first room, "TEST ROOM", mainnet height 3 508 843
  (txid `40e9e46fb1f16a1a804dd498cba5e5cbc9b9c58ecfa745f67f95fd19a6fefd1f`).
* OD-01: mainnet `nRoomNamesHeight` = 3 600 000, after the 3 580 000
  stall-recovery fork (`nPowEmergencyHeight`), about 60 days at target
  spacing. Testnet: superseded, see the 18 December decision below.
* Two values per network in chainparams, never hard-coded: the room index
  prune floor (mainnet 3 508 843) and `nRoomNamesHeight`. The name rules
  only need undo data from `nRoomNamesHeight` onwards.
* `smsgregistername`, and `smsgupdatename` with `renew`, refuse when
  tip + 1 < `nRoomNamesHeight`: a transaction mined before activation is a
  plain room and its fee is lost.

11. Decisions (Rob, review of step 4, 17 December 2026)
-----------------------------------------------------

* Mainnet stays "not yet active" (`INT_MAX`). 3 600 000 goes in, behind
  TODO(Rob), in the same commit as the real scripts (OD-02). A unit test
  fails if mainnet `nRoomNamesHeight` is set while a script is a
  placeholder.
* Testnet: activate with throwaway 2-of-3 test scripts to rehearse before
  mainnet. Rob sends the scripts and the testnet tip.
  Superseded (Rob, 18 December 2026): testnet is restarted from genesis each
  time, so there is no history to protect. `nRoomNamesHeight` = 100 (=
  `nSmsgRoomHeight`), short leases so the lifecycle can be rehearsed in a
  day (lease 1 440, renewal window 120, grace 120), and fixed public test
  keys as on
  regtest: private key = SHA256("omega testnet room names <label>"), labels
  `budget`, `admin 1` to `admin 3` (P2PKH budget, P2SH 2-of-3 admin). Unit
  test `testnet_params_match_documented_keys`. The liveness ban change
  height is 0 for the same reason.
* `smsgadminname` also refuses when tip + 1 < `nRoomNamesHeight`.
* Pruning, for now: if pruning removes block data the name index still
  needs, disable only the index, log it and keep the node running, as with
  every other error. After step 7, a separate commit adds one prune lock
  shared by both indexes, and makes `SmsgRoomIndex` skip blocks below its
  floor.

12. Decisions (Rob, review of step 5, 17 December 2026)
-----------------------------------------------------

* `OP_CHECKDATASIG` fix: its own commit upstream (`04c5c7a`), reviewed;
  block validation unchanged.
* Owner key from the wallet keypool, labelled `roomowner:<normalised>`;
  `smsgregistername` takes an optional `owner_coin` amount. Step 7 notes
  that with HD off a wallet backup only holds keys created before it, so
  owners back up after registering.
* Receiving a name: the receiver creates its key with
  `getnewaddress "roomowner:<name>"` and sends the public key from
  `getaddressinfo`, so the label exists before the owner coin arrives (no
  manual `setlabel`). Documented in step 7 and in spec AP-06.

13. Decisions (Rob, review of step 6, 17 December 2026)
-----------------------------------------------------

* Crash consistency: the name index may reach disk ahead of the node's
  block index and chainstate. At start-up it resumes only from a position
  confirmed on the active chain; otherwise it rebuilds from its start
  height (about 0.25 s on mainnet today). Tested with kill -9
  (`feature_room_names_crash.py`).
* The performance harness stays in `contrib/roomnames-perf/`; re-run it
  before activation.
* Next, after step 7, two separate tasks: (1) one prune lock shared by both
  indexes, with `SmsgRoomIndex` skipping blocks below its floor; (2) the
  existing test failures (§9).

14. Decisions (Rob, review of step 7, 17 December 2026)
-----------------------------------------------------

* Sync guard: `smsgregistername`, `smsgupdatename` and `smsgadminname`
  refuse while the node is in initial block download, has no peers, knows a
  header with more work than its tip, or while the name index is below the
  tip. Tested in `feature_room_names.py` (each condition) and
  `feature_room_names_crash.py` (refused right after the crash restart).
  The four checks are one pure function, `roomnames::CheckSync`, unit-tested
  in `room_names_tests/sync_guard` (with the index height injected: below,
  above and at the tip). An index above the tip, during a reorganisation,
  is refused too.
  Same-height swap (Rob, 18 December 2026): the guard also compares the
  index's block with the tip itself, and records the tip hash; `smsgregistername`
  and `smsgupdatename` check it again just before sending and refuse with
  "Chain changed …; try again" if it moved. The race after sending is
  inherent and accepted. `smsgadminname` sends nothing (unsigned PSBT).
  Tested with the regtest-only debug option `-smsgnamesenddelay`. Name RPCs
  never wait for a disabled or rebuilding index (`SmsgNameIndex::CheckReady`,
  unit test `check_ready_never_waits`); an index that fails during its
  initial sync now reports "disabled", not "still syncing".
* Release: room names go into the next release, inactive on mainnet. The
  activating change (3,600,000 and the real scripts) is its own small release
  later.
* OD-02 will come from Rob. (Testnet scripts and tip: no longer needed,
  see section 11.)

15. Prune lock (separate task after step 7, Rob, 18 December 2026)
-----------------------------------------------------------------

* One registry of index prune locks (`SetIndexPruneLock`, in
  `node/blockstorage.cpp`), used by the room and name indexes. A lock is the
  next block the index has to process, from its position on disk, less a
  margin of 10 blocks for rewinds. Automatic and manual pruning never delete
  a block file at or above the lowest lock. A disabled or destroyed index
  holds none. This replaces the step 1 answer "keep everything from the
  floor": pruned nodes stay within their target.
* The room index skips blocks below its floor (`BaseIndex::SkipBelowHeight`),
  and a block it cannot read disables it, not the node; the room RPCs report
  it.
* A rebuild on a pruned node (crash with the index ahead, failure marker,
  format change) cannot work: the index disables itself, logs "restart with
  -reindex". Gateways and RoomService run unpruned (release notes, GW-01).
* Future index format changes migrate in place where possible, so pruned
  nodes need no -reindex after an upgrade.
* Test options: `-fastprune` (64 KiB block files, backported from Bitcoin
  Core) and `-smsgroomindexfloor` (regtest only). `pruneblockchain` flushes
  first so that the locks are current.
* Index positions on disk move at full flushes. If a lock holds back a file
  due for automatic pruning, the node flushes in full (at most once per
  check), so the indexes commit and the next check prunes; otherwise
  pruning could stall until the next cache or daily flush.

16. Index sync commit position (Rob, 18 December 2026, own commit)
-----------------------------------------------------------------

* `BaseIndex::ThreadSync` saved its position periodically (the first time
  at once) as the block it was about to read, before reading and writing
  it. A crash in between skipped that block for good: its rooms were
  missing from `smsglistrooms` until the next rebuild, and nothing reported
  it. It now saves the last block written (`pindex->pprev`), and nothing
  before the first block.
* Same cause nearby: `CommitInternal` with nothing indexed wrote
  `GetLocator(nullptr)`, which is the chain tip's locator. An index stopped
  as its initial sync started then believed it held the whole chain. It now
  writes an empty locator. This affects every `BaseIndex` (txindex, block
  filter index, room index).
* Tests: `room_index_sync_saves_only_written_blocks` and
  `index_stopped_before_first_block_saves_nothing`.
* Repair (Rob): the room index has a format version (`'V'`, 1). An index
  without it is rebuilt once at start-up, in place: rooms and position
  erased and the version written in one synced batch. Any other version is
  rebuilt too, as the name index does. On a pruned node missing blocks from
  the floor, the old index is kept with a warning (a rebuild would disable
  it), unversioned, so the check repeats until `-reindex`. txindex and the
  block filter index are not rebuilt; the release notes say how to rebuild
  them by hand. Tests: `room_index_upgrade_rebuilds_once`,
  `room_index_unknown_version_rebuilds`,
  `room_index_upgrade_keeps_index_when_pruned`; also checked by upgrading a
  regtest data directory from the guix 0.21.1 binary (one rebuild, room
  kept, none at the next start).
