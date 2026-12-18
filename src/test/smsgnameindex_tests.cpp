// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Name index integration (doc/TASK_room_names_daemon.md RD-03, RD-04, step 4):
// sync, reorg rewind, restart consistency, failure isolation, chain params.

#include <index/base.h>
#include <index/smsgnameindex.h>
#include <index/smsgroomindex.h>

#include <chainparams.h>
#include <consensus/validation.h>
#include <crypto/sha256.h>
#include <evo/smsgroomtx.h>
#include <evo/specialtx.h>
#include <key.h>
#include <llmq/context.h>
#include <script/sign.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <shutdown.h>
#include <streams.h>
#include <test/util/logging.h>
#include <test/util/setup_common.h>
#include <txmempool.h>
#include <util/time.h>
#include <util/validation.h>
#include <validation.h>
#include <version.h>

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using roomnames::NameRecord;

namespace {

constexpr CAmount FEE = 10 * COIN;
constexpr CAmount OWNER_COIN = COIN / 1000;
constexpr CAmount NETWORK_FEE = COIN / 10000;

CKey KeyFromLabel(const std::string& label)
{
    uint8_t hash[CSHA256::OUTPUT_SIZE];
    CSHA256().Write(reinterpret_cast<const uint8_t*>(label.data()), label.size()).Finalize(hash);
    CKey key;
    key.Set(hash, hash + sizeof(hash), true);
    return key;
}

CScript P2PKH(const CKey& key) { return GetScriptForDestination(PKHash(key.GetPubKey())); }

std::vector<uint8_t> Pub(const CKey& key)
{
    const CPubKey pk = key.GetPubKey();
    return std::vector<uint8_t>(pk.begin(), pk.end());
}

struct Coin_ {
    COutPoint outpoint;
    CTxOut txout;
};

struct NameIndexSetup : public TestChain100Setup {
    CKey alice, bob, carol;
    CKey admin[3];
    CScript admin_redeem;
    CScript coinbase_script;
    FillableSigningProvider keystore;
    size_t next_coinbase{0};

    NameIndexSetup()
    {
        alice.MakeNewKey(true);
        bob.MakeNewKey(true);
        carol.MakeNewKey(true);
        for (int i = 0; i < 3; ++i) admin[i] = KeyFromLabel("omega regtest room names admin " + std::to_string(i + 1));
        admin_redeem = GetScriptForMultisig(2, {admin[0].GetPubKey(), admin[1].GetPubKey(), admin[2].GetPubKey()});
        coinbase_script = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
        for (const CKey* k : {&coinbaseKey, &alice, &bob, &carol, &admin[0], &admin[1], &admin[2]}) keystore.AddKey(*k);
        keystore.AddCScript(admin_redeem);
        // Room transactions are special transactions, valid from DIP0003Height
        // (432 on regtest). Regtest coinbases pay 10 OMEGA and need 100
        // confirmations; this also matures every coinbase the tests spend.
        MineEmptyUntil(Params().GetConsensus().DIP0003Height + 10);
    }

    Coin_ NextCoinbase()
    {
        const CTransactionRef& tx = m_coinbase_txns.at(next_coinbase++);
        return {COutPoint(tx->GetHash(), 0), tx->vout[0]};
    }

    void Sign(CMutableTransaction& mtx, const std::vector<Coin_>& inputs)
    {
        for (size_t i = 0; i < inputs.size(); ++i) {
            BOOST_REQUIRE(SignSignature(keystore, inputs[i].txout.scriptPubKey, mtx, i, inputs[i].txout.nValue, SIGHASH_ALL));
        }
    }

    /** Type 8 transaction funded from a mature coinbase, plus extra inputs (owner coin, admin output). */
    CMutableTransaction RoomTx(const std::string& name, const CKey& payload_key, CAmount fee,
                               const std::vector<Coin_>& extra = {}, uint32_t flags = SMSG_ROOM_MODERATED)
    {
        std::vector<Coin_> inputs(extra.begin(), extra.end());
        CAmount in_value = 0;
        for (const Coin_& c : inputs) in_value += c.txout.nValue;
        do {
            inputs.push_back(NextCoinbase());
            in_value += inputs.back().txout.nValue;
        } while (in_value <= fee + OWNER_COIN + NETWORK_FEE);
        in_value = 0;
        CMutableTransaction mtx;
        mtx.nVersion = 3;
        mtx.nType = TRANSACTION_SMSG_ROOM;
        for (const Coin_& c : inputs) {
            mtx.vin.emplace_back(c.outpoint);
            in_value += c.txout.nValue;
        }
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<uint8_t>(name.begin(), name.end()));
        if (fee) mtx.vout.emplace_back(fee, Params().RoomNames().budgetScript);
        mtx.vout.emplace_back(OWNER_COIN, P2PKH(payload_key));
        const CAmount change = in_value - fee - OWNER_COIN - NETWORK_FEE;
        BOOST_REQUIRE(change > 0);
        mtx.vout.emplace_back(change, coinbase_script);

        CSmsgRoomTx payload;
        payload.nFlags = flags;
        payload.vchRoomPubKey = Pub(payload_key);
        payload.nRetentionDays = 31;
        SetTxPayload(mtx, payload);
        Sign(mtx, inputs);
        return mtx;
    }

    /** The owner coin a room transaction left for `key`. */
    Coin_ OwnerCoin(const CMutableTransaction& mtx, const CKey& key)
    {
        const CScript script = P2PKH(key);
        for (size_t i = 0; i < mtx.vout.size(); ++i) {
            if (mtx.vout[i].scriptPubKey == script && mtx.vout[i].nValue == OWNER_COIN) {
                return {COutPoint(mtx.GetHash(), i), mtx.vout[i]};
            }
        }
        BOOST_FAIL("no owner coin");
        return {};
    }

    /** A plain transaction paying 1 OMEGA to the admin script. */
    CMutableTransaction FundAdmin()
    {
        const Coin_ in = NextCoinbase();
        CMutableTransaction mtx;
        mtx.vin.emplace_back(in.outpoint);
        mtx.vout.emplace_back(COIN, Params().RoomNames().adminScript);
        mtx.vout.emplace_back(in.txout.nValue - COIN - NETWORK_FEE, coinbase_script);
        Sign(mtx, {in});
        return mtx;
    }

    CBlock Mine(const std::vector<CMutableTransaction>& txs = {})
    {
        const int height_before = ::ChainActive().Height();
        {
            // Diagnose an invalid block before processing it.
            const CBlock candidate = CreateBlock(txs, coinbase_script);
            LOCK(cs_main);
            CValidationState state;
            BOOST_REQUIRE_MESSAGE(TestBlockValidity(state, *m_node.llmq_ctx->clhandler, *m_node.evodb, Params(), candidate,
                                                    ::ChainActive().Tip(), false, true),
                                  "invalid block: " << FormatStateMessage(state));
        }
        CBlock block = CreateAndProcessBlock(txs, coinbase_script);
        BOOST_REQUIRE_EQUAL(::ChainActive().Height(), height_before + 1);
        BOOST_REQUIRE(::ChainActive().Tip()->GetBlockHash() == block.GetHash());
        return block;
    }

    void MineEmptyUntil(int height)
    {
        while (::ChainActive().Height() < height) Mine();
    }

    void InvalidateTip()
    {
        CValidationState state;
        CBlockIndex* tip = WITH_LOCK(cs_main, return ::ChainActive().Tip());
        BOOST_REQUIRE(InvalidateBlock(state, Params(), tip));
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
        // The disconnected transactions went back to the mempool; the block
        // template would count their fees in the coinbase, but CreateBlock
        // drops them. Start the next block from an empty mempool.
        m_node.mempool->clear();
    }

    static void Sync(SmsgNameIndex& index)
    {
        const int64_t start = GetTimeMillis();
        while (!index.BlockUntilSyncedToCurrentChain()) {
            BOOST_REQUIRE(start + 10000 > GetTimeMillis());
            UninterruptibleSleep(std::chrono::milliseconds{50});
        }
        BOOST_REQUIRE(index.BlockUntilSyncedToCurrentChain());
    }

    static std::vector<uint8_t> Snapshot(const SmsgNameIndex& index)
    {
        roomnames::NameMap names;
        std::map<uint256, RoomTxInfo> txs;
        index.DumpState(names, txs);
        CDataStream ss(SER_DISK, PROTOCOL_VERSION);
        ss << names << txs;
        return std::vector<uint8_t>(ss.begin(), ss.end());
    }

    static NameRecord Name(const SmsgNameIndex& index, const std::string& name)
    {
        int h = -1;
        const std::optional<NameRecord> rec = index.FindName(name, h);
        BOOST_REQUIRE_MESSAGE(rec, "no record for " << name);
        return *rec;
    }

    /** Build a fresh index from scratch at the same path and return its snapshot. */
    static std::vector<uint8_t> FreshSnapshot()
    {
        SmsgNameIndex fresh(1 << 20, false, true);
        fresh.Start();
        Sync(fresh);
        const std::vector<uint8_t> snap = Snapshot(fresh);
        BOOST_CHECK(!fresh.IsFailed());
        fresh.Stop();
        SyncWithValidationInterfaceQueue();
        return snap;
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(smsgnameindex_tests, NameIndexSetup)

/** CheckReady fails with this reason, without waiting. */
static void CheckNotReadyAtOnce(SmsgNameIndex& index, const std::string& expected)
{
    std::string error;
    const int64_t start = GetTimeMillis();
    BOOST_CHECK(!index.CheckReady(error));
    BOOST_CHECK_MESSAGE(GetTimeMillis() - start < 1000, "CheckReady waited");
    BOOST_CHECK_MESSAGE(error.find(expected) != std::string::npos, error);
}

BOOST_AUTO_TEST_CASE(regtest_params_match_documented_keys)
{
    const roomnames::Params& p = Params().RoomNames();
    BOOST_CHECK_EQUAL(p.nRoomNamesHeight, 1);
    BOOST_CHECK(p.budgetScript == P2PKH(KeyFromLabel("omega regtest room names budget")));
    BOOST_CHECK(p.adminScript == GetScriptForDestination(ScriptHash(admin_redeem)));
    BOOST_CHECK_EQUAL(p.nLease, 200);
    BOOST_CHECK_EQUAL(p.nRenewWindow, 20);
    BOOST_CHECK_EQUAL(p.nGrace, 20);
    BOOST_CHECK_EQUAL(SmsgNameIndex::StartHeight(), 1);
}

// Testnet is restarted from genesis: names active from the room height with
// public test keys, as on regtest, and short leases (a day).
BOOST_AUTO_TEST_CASE(testnet_params_match_documented_keys)
{
    const auto params = CreateChainParams(CBaseChainParams::TESTNET);
    const roomnames::Params& p = params->RoomNames();
    BOOST_CHECK_EQUAL(p.nRoomNamesHeight, 100);
    BOOST_CHECK_EQUAL(p.nRoomNamesHeight, params->GetConsensus().nSmsgRoomHeight);
    BOOST_CHECK(p.budgetScript == P2PKH(KeyFromLabel("omega testnet room names budget")));
    std::vector<CPubKey> admin_keys;
    for (int i = 1; i <= 3; ++i) admin_keys.push_back(KeyFromLabel("omega testnet room names admin " + std::to_string(i)).GetPubKey());
    BOOST_CHECK(p.adminScript == GetScriptForDestination(ScriptHash(GetScriptForMultisig(2, admin_keys))));
    // Not the regtest keys.
    BOOST_CHECK(p.budgetScript != Params().RoomNames().budgetScript);
    BOOST_CHECK(p.adminScript != Params().RoomNames().adminScript);
    std::string error;
    BOOST_CHECK(roomnames::CheckNetworkParams(p, false, error));
    BOOST_CHECK_EQUAL(p.nRoomNameFee, FEE);
    BOOST_CHECK_EQUAL(p.nLease, 1440);
    BOOST_CHECK_EQUAL(p.nRenewWindow, 120);
    BOOST_CHECK_EQUAL(p.nGrace, 120);
    BOOST_CHECK_EQUAL(params->SmsgRoomIndexFloor(), 100);
}

BOOST_AUTO_TEST_CASE(mainnet_names_stay_inactive_with_placeholders)
{
    {
        const auto params = CreateChainParams(CBaseChainParams::MAIN);
        const roomnames::Params& p = params->RoomNames();
        // Review decision: never set nRoomNamesHeight while a script is a placeholder.
        if (p.budgetScript.empty() || p.adminScript.empty()) {
            BOOST_CHECK_EQUAL(p.nRoomNamesHeight, roomnames::NOT_ACTIVE);
        }
        std::string error;
        BOOST_CHECK(roomnames::CheckNetworkParams(p, false, error));
        BOOST_CHECK_EQUAL(p.nRoomNameFee, FEE);
        BOOST_CHECK_EQUAL(p.nLease, 525600);
        BOOST_CHECK_EQUAL(p.nRenewWindow, 43200);
        BOOST_CHECK_EQUAL(p.nGrace, 43200);
    }
    BOOST_CHECK_EQUAL(CreateChainParams(CBaseChainParams::MAIN)->SmsgRoomIndexFloor(), 3508843);

    // The start-up check refuses an activation height with placeholder scripts.
    roomnames::Params p = CreateChainParams(CBaseChainParams::MAIN)->RoomNames();
    p.nRoomNamesHeight = 3600000;
    std::string error;
    BOOST_CHECK(!roomnames::CheckNetworkParams(p, false, error));
    BOOST_CHECK(!error.empty());
    BOOST_CHECK(roomnames::CheckNetworkParams(p, true, error)); // regtest is exempt
    p.budgetScript = Params().RoomNames().budgetScript;
    BOOST_CHECK(!roomnames::CheckNetworkParams(p, false, error)); // admin still a placeholder
    p.adminScript = Params().RoomNames().adminScript;
    BOOST_CHECK(roomnames::CheckNetworkParams(p, false, error));
}

BOOST_AUTO_TEST_CASE(initial_sync_and_live_blocks)
{
    const CMutableTransaction london = RoomTx("London", alice, FEE);
    const CMutableTransaction paris = RoomTx("Paris", bob, FEE);
    const CMutableTransaction plain = RoomTx("caf\xc3\xa9", carol, FEE); // ineligible: plain room
    Mine({london, paris, plain});
    const int h1 = ::ChainActive().Height();

    SmsgNameIndex index(1 << 20, false, true);
    index.Start();
    Sync(index); // initial sync path (ThreadSync)

    NameRecord rec = Name(index, "london");
    BOOST_CHECK(rec.owner_pubkey == Pub(alice));
    BOOST_CHECK(rec.room_txid == london.GetHash());
    BOOST_CHECK_EQUAL(rec.display, "London");
    BOOST_CHECK_EQUAL(rec.reg_height, h1);
    BOOST_CHECK_EQUAL(rec.expiry, h1 + 200);
    BOOST_CHECK(Name(index, "paris").owner_pubkey == Pub(bob));

    std::optional<RoomTxInfo> info = index.FindRoomTx(plain.GetHash());
    BOOST_REQUIRE(info);
    BOOST_CHECK(info->has_raw_name);
    BOOST_CHECK_EQUAL(info->raw_name, "caf\xc3\xa9");
    BOOST_CHECK(info->normalised.empty());
    BOOST_CHECK_EQUAL(info->kind, uint8_t(RoomTxKind::ROOM));

    // Live blocks (BlockConnected path): a duplicate, then a transfer.
    const CMutableTransaction dup = RoomTx("LONDON", carol, FEE);
    const CMutableTransaction transfer = RoomTx("London", bob, 0, {OwnerCoin(london, alice)});
    Mine({dup, transfer});
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());

    rec = Name(index, "london");
    BOOST_CHECK(rec.owner_pubkey == Pub(bob));
    BOOST_CHECK(rec.room_txid == london.GetHash());
    info = index.FindRoomTx(dup.GetHash());
    BOOST_REQUIRE(info);
    BOOST_CHECK_EQUAL(info->kind, uint8_t(RoomTxKind::ROOM));
    BOOST_CHECK_EQUAL(info->normalised, "london");
    info = index.FindRoomTx(transfer.GetHash());
    BOOST_REQUIRE(info);
    BOOST_CHECK_EQUAL(info->kind, uint8_t(RoomTxKind::UPDATE));
    BOOST_CHECK_EQUAL(index.AppliedHeight(), ::ChainActive().Height());
    BOOST_CHECK(!index.IsFailed());

    index.Stop();
    SyncWithValidationInterfaceQueue();
}

BOOST_AUTO_TEST_CASE(admin_override_spent_from_undo_data)
{
    const CMutableTransaction fund = FundAdmin();
    const CMutableTransaction london = RoomTx("London", alice, FEE);
    Mine({fund, london});

    SmsgNameIndex index(1 << 20, false, true);
    index.Start();
    Sync(index);

    const Coin_ admin_coin{COutPoint(fund.GetHash(), 0), fund.vout[0]};
    const CMutableTransaction override_tx = RoomTx("london", carol, 0, {admin_coin});
    Mine({override_tx});
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());

    const NameRecord rec = Name(index, "london");
    BOOST_CHECK(rec.owner_pubkey == Pub(carol));
    BOOST_CHECK(rec.room_txid == override_tx.GetHash());
    BOOST_CHECK_EQUAL(rec.reg_height, ::ChainActive().Height());
    const std::optional<RoomTxInfo> info = index.FindRoomTx(override_tx.GetHash());
    BOOST_REQUIRE(info);
    BOOST_CHECK_EQUAL(info->kind, uint8_t(RoomTxKind::ADMIN));

    index.Stop();
    SyncWithValidationInterfaceQueue();
}

BOOST_AUTO_TEST_CASE(reorg_rewinds_byte_for_byte)
{
    const CMutableTransaction fund = FundAdmin();
    const CMutableTransaction london = RoomTx("London", alice, FEE);
    const CMutableTransaction paris = RoomTx("Paris", bob, FEE);
    Mine({fund, london, paris});

    auto index_ptr = std::make_unique<SmsgNameIndex>(1 << 20, false, true);
    SmsgNameIndex& index = *index_ptr;
    index.Start();
    Sync(index);
    const std::vector<uint8_t> before = Snapshot(index);

    // One block touching every kind: transfer, flags, admin override, new
    // registration, duplicate.
    const Coin_ admin_coin{COutPoint(fund.GetHash(), 0), fund.vout[0]};
    Mine({RoomTx("London", carol, 0, {OwnerCoin(london, alice)}, SMSG_ROOM_OPEN | SMSG_ROOM_MODERATED),
          RoomTx("Paris", carol, 0, {admin_coin}),
          RoomTx("Berlin", bob, FEE),
          RoomTx("berlin", alice, FEE)});
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
    const std::vector<uint8_t> after = Snapshot(index);
    BOOST_CHECK(after != before);

    // Disconnect it; the rewind runs when the next block connects.
    InvalidateTip();
    Mine();
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
    BOOST_CHECK(Snapshot(index) == before);
    BOOST_CHECK(!index.IsFailed());
    BOOST_CHECK_EQUAL(index.AppliedHeight(), ::ChainActive().Height());

    index.Stop();
    SyncWithValidationInterfaceQueue();
    index_ptr.reset(); // close the database before rebuilding at the same path
    // A fresh build of the same chain agrees byte for byte.
    BOOST_CHECK(FreshSnapshot() == before);
}

BOOST_AUTO_TEST_CASE(reorg_across_registration_and_renewal)
{
    const CMutableTransaction london = RoomTx("London", alice, FEE);
    Mine({london});
    const int reg = ::ChainActive().Height();
    const int expiry = reg + 200;
    MineEmptyUntil(expiry - 20 - 1); // next block is the first of the renewal window

    SmsgNameIndex index(1 << 20, false, true);
    index.Start();
    Sync(index);
    const std::vector<uint8_t> before = Snapshot(index);

    Mine({RoomTx("London", alice, FEE, {OwnerCoin(london, alice)}), RoomTx("Rome", bob, FEE)});
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
    BOOST_CHECK_EQUAL(Name(index, "london").expiry, expiry + 200);

    InvalidateTip();
    Mine();
    BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
    BOOST_CHECK(Snapshot(index) == before);
    BOOST_CHECK_EQUAL(Name(index, "london").expiry, expiry);
    int h = -1;
    BOOST_CHECK(!index.FindName("rome", h));

    index.Stop();
    SyncWithValidationInterfaceQueue();
}

BOOST_AUTO_TEST_CASE(restart_replays_uncommitted_blocks_once)
{
    const CMutableTransaction london = RoomTx("London", alice, FEE);
    Mine({london});
    const int expiry = ::ChainActive().Height() + 200;
    MineEmptyUntil(expiry - 20 - 1);

    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        Sync(index);
        ::ChainstateActive().ForceFlushStateToDisk(); // commits the index state
        SyncWithValidationInterfaceQueue();

        // The renewal is applied in memory only, then the index goes away
        // without committing, as in a crash.
        Mine({RoomTx("London", alice, FEE, {OwnerCoin(london, alice)})});
        BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK_EQUAL(Name(index, "london").expiry, expiry + 200);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }

    std::vector<uint8_t> resumed;
    {
        SmsgNameIndex index(1 << 20, false, false);
        index.Start();
        Sync(index);
        // Renewed once, not twice.
        BOOST_CHECK_EQUAL(Name(index, "london").expiry, expiry + 200);
        BOOST_CHECK(!index.IsFailed());
        resumed = Snapshot(index);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK(FreshSnapshot() == resumed);
}

BOOST_AUTO_TEST_CASE(restart_on_stale_branch_rebuilds)
{
    Mine({RoomTx("London", alice, FEE)});

    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        Sync(index);
        Mine({RoomTx("Berlin", alice, FEE)});
        BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
        ::ChainstateActive().ForceFlushStateToDisk(); // Berlin(alice) is committed
        SyncWithValidationInterfaceQueue();
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }

    // While the index is down, the Berlin block is replaced.
    InvalidateTip();
    Mine({RoomTx("Berlin", bob, FEE)});

    std::vector<uint8_t> resumed;
    {
        // Its applied tip is not on the active chain: it rebuilds from the start height.
        ASSERT_DEBUG_LOG("is not on the active chain; rebuilding from height 1");
        SmsgNameIndex index(1 << 20, false, false);
        index.Start();
        Sync(index);
        BOOST_CHECK(!index.IsFailed());
        BOOST_CHECK(Name(index, "berlin").owner_pubkey == Pub(bob));
        resumed = Snapshot(index);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK(FreshSnapshot() == resumed);
}

BOOST_AUTO_TEST_CASE(failure_disables_index_not_node)
{
    Mine({RoomTx("London", alice, FEE)});
    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        Sync(index);

        index.InjectFailureForTesting();
        Mine({RoomTx("Paris", bob, FEE)});
        BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
        std::string reason;
        BOOST_CHECK(index.IsFailed(&reason));
        BOOST_CHECK(reason.find("injected failure") != std::string::npos);
        int h = -1;
        BOOST_CHECK(!index.FindName("london", h));
        CheckNotReadyAtOnce(index, "disabled until the next restart");

        // The node carries on.
        const int height = ::ChainActive().Height();
        Mine();
        BOOST_CHECK_EQUAL(::ChainActive().Height(), height + 1);
        BOOST_CHECK(!ShutdownRequested());
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }

    // Next start: the failure marker makes it rebuild from scratch.
    std::vector<uint8_t> rebuilt;
    {
        SmsgNameIndex index(1 << 20, false, false);
        index.Start();
        Sync(index);
        BOOST_CHECK(!index.IsFailed());
        BOOST_CHECK(Name(index, "paris").owner_pubkey == Pub(bob));
        rebuilt = Snapshot(index);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK(FreshSnapshot() == rebuilt);
}

BOOST_AUTO_TEST_CASE(pending_changes_are_bounded)
{
    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        Sync(index);
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        BOOST_CHECK_EQUAL(index.DirtyEntriesForTesting(), 0U);

        // Default threshold: a block's changes wait for the next commit.
        Mine({RoomTx("London", alice, FEE)});
        BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK_EQUAL(index.DirtyEntriesForTesting(), 3U); // name, room tx, undo record

        // Over the threshold: flushed right after the block, state and tip together.
        index.SetFlushThresholdForTesting(5);
        Mine({RoomTx("Paris", bob, FEE)});
        BOOST_CHECK(index.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK_EQUAL(index.DirtyEntriesForTesting(), 0U);
        // Stop without a commit, as in a crash.
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    std::vector<uint8_t> resumed;
    {
        SmsgNameIndex index(1 << 20, false, false);
        index.Start();
        // Nothing to replay: the flushed tip is the chain tip.
        BOOST_CHECK_EQUAL(index.AppliedHeight(), ::ChainActive().Height());
        Sync(index);
        BOOST_CHECK(Name(index, "paris").owner_pubkey == Pub(bob));
        BOOST_CHECK(Name(index, "london").owner_pubkey == Pub(alice));
        resumed = Snapshot(index);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK(FreshSnapshot() == resumed);
}

// Name RPCs never wait for an index that is still syncing or disabled
// (SmsgNameIndex::CheckReady): they get an error at once.
BOOST_AUTO_TEST_CASE(check_ready_never_waits)
{
    Mine({RoomTx("London", alice, FEE)});
    {
        // Not started: in the state of an index still building (not synced).
        SmsgNameIndex index(1 << 20, false, true);
        CheckNotReadyAtOnce(index, "still syncing");
    }
    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        Sync(index);
        std::string error;
        BOOST_CHECK(index.CheckReady(error));
        // A block notification still queued is waited for, then it is ready at that block.
        Mine({RoomTx("Paris", bob, FEE)});
        BOOST_CHECK(index.CheckReady(error));
        BOOST_CHECK_EQUAL(index.AppliedHeight(), WITH_LOCK(cs_main, return ::ChainActive().Height()));
        BOOST_CHECK(index.AppliedBlock() == WITH_LOCK(cs_main, return ::ChainActive().Tip()));
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
}

BOOST_AUTO_TEST_CASE(unreadable_block_during_sync_disables_index_only)
{
    Mine({RoomTx("London", alice, FEE)});
    Mine({RoomTx("Paris", bob, FEE)});
    Mine();

    // Make the Paris block unreadable, as if pruned while the index syncs:
    // point it at another block's data, so the hash check fails.
    CBlockIndex* victim;
    int saved_file;
    unsigned int saved_pos;
    {
        LOCK(cs_main);
        victim = ::ChainActive()[::ChainActive().Height() - 1];
        const CBlockIndex* other = ::ChainActive().Tip();
        saved_file = victim->nFile;
        saved_pos = victim->nDataPos;
        victim->nFile = other->nFile;
        victim->nDataPos = other->nDataPos;
    }

    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        const int64_t start = GetTimeMillis();
        while (!index.IsFailed()) {
            BOOST_REQUIRE(start + 10000 > GetTimeMillis());
            UninterruptibleSleep(std::chrono::milliseconds{50});
        }
        std::string reason;
        BOOST_CHECK(index.IsFailed(&reason));
        BOOST_CHECK(reason.find("cannot be read") != std::string::npos);
        BOOST_CHECK(!index.BlockUntilSyncedToCurrentChain());
        // Disabled during its initial sync: reported as disabled, not "still syncing", at once.
        CheckNotReadyAtOnce(index, "disabled until the next restart");
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    // The node is still up.
    BOOST_CHECK(!ShutdownRequested());
    {
        LOCK(cs_main);
        victim->nFile = saved_file;
        victim->nDataPos = saved_pos;
    }
    const int height = ::ChainActive().Height();
    Mine();
    BOOST_CHECK_EQUAL(::ChainActive().Height(), height + 1);

    // Next start: rebuilt from scratch.
    std::vector<uint8_t> rebuilt;
    {
        SmsgNameIndex index(1 << 20, false, false);
        index.Start();
        Sync(index);
        BOOST_CHECK(!index.IsFailed());
        BOOST_CHECK(Name(index, "paris").owner_pubkey == Pub(bob));
        rebuilt = Snapshot(index);
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK(FreshSnapshot() == rebuilt);
}

BOOST_AUTO_TEST_CASE(pruned_block_at_start_disables_index_only)
{
    Mine({RoomTx("London", alice, FEE)});
    Mine();

    CBlockIndex* victim = WITH_LOCK(cs_main, return ::ChainActive()[::ChainActive().Height() - 1]);
    {
        LOCK(cs_main);
        fPruneMode = true;
        victim->nStatus &= ~BLOCK_HAVE_UNDO;
    }
    {
        SmsgNameIndex index(1 << 20, false, true);
        index.Start();
        std::string reason;
        BOOST_CHECK(index.IsFailed(&reason));
        BOOST_CHECK(reason.find("pruned") != std::string::npos);
        CheckNotReadyAtOnce(index, "disabled until the next restart");
        int h = -1;
        BOOST_CHECK(!index.FindName("london", h));
        index.Stop();
        SyncWithValidationInterfaceQueue();
    }
    {
        LOCK(cs_main);
        fPruneMode = false;
        victim->nStatus |= BLOCK_HAVE_UNDO;
    }
    BOOST_CHECK(!ShutdownRequested());
}

static void SyncRoomIndex(SmsgRoomIndex& index)
{
    const int64_t start = GetTimeMillis();
    while (!index.BlockUntilSyncedToCurrentChain()) {
        BOOST_REQUIRE(start + 10000 > GetTimeMillis());
        BOOST_REQUIRE(!index.IsFailed());
        UninterruptibleSleep(std::chrono::milliseconds{50});
    }
}

static int TipHeight() { return WITH_LOCK(cs_main, return ::ChainActive().Height()); }

static bool HaveData(int height)
{
    LOCK(cs_main);
    return ::ChainActive()[height]->nStatus & BLOCK_HAVE_DATA;
}

/** -fastprune and prune mode for one test, restored afterwards. */
struct FastPruneMode {
    FastPruneMode()
    {
        gArgs.ForceSetArg("-fastprune", "1");
        LOCK(cs_main);
        fPruneMode = true;
    }
    ~FastPruneMode()
    {
        gArgs.ForceSetArg("-fastprune", "0");
        LOCK(cs_main);
        fPruneMode = false;
        fHavePruned = false;
    }
};

// The registry of index prune locks, and how a lock limits pruning.
BOOST_AUTO_TEST_CASE(prune_lock_registry)
{
    constexpr int NONE = std::numeric_limits<int>::max();
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), NONE); // earlier tests released theirs
    SetIndexPruneLock("a", 500);
    SetIndexPruneLock("b", 300);
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), 300); // the lowest lock wins
    SetIndexPruneLock("b", 700);                       // a lock moves
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), 500);
    ReleaseIndexPruneLock("a");
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), 700);
    ReleaseIndexPruneLock("b");
    ReleaseIndexPruneLock("never set");
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), NONE);

    unsigned int last = 1000;
    BOOST_CHECK(ApplyIndexPruneLock(last, NONE));
    BOOST_CHECK_EQUAL(last, 1000U);
    BOOST_CHECK(ApplyIndexPruneLock(last, 5000)); // above: no change
    BOOST_CHECK_EQUAL(last, 1000U);
    BOOST_CHECK(ApplyIndexPruneLock(last, 1001)); // block 1001 needed: 1000 may go
    BOOST_CHECK_EQUAL(last, 1000U);
    BOOST_CHECK(ApplyIndexPruneLock(last, 1000)); // block 1000 needed
    BOOST_CHECK_EQUAL(last, 999U);
    BOOST_CHECK(ApplyIndexPruneLock(last, 1));    // only genesis may go
    BOOST_CHECK_EQUAL(last, 0U);
    BOOST_CHECK(!ApplyIndexPruneLock(last, 0));   // nothing may go
    BOOST_CHECK(!ApplyIndexPruneLock(last, -3));
}

// Each index's lock follows its position on disk (less the rewind margin);
// a disabled or destroyed index holds none.
BOOST_AUTO_TEST_CASE(prune_lock_follows_persisted_position)
{
    Mine({RoomTx("London", alice, FEE)});
    {
        SmsgNameIndex names(1 << 20, false, true);
        SmsgRoomIndex rooms(1 << 20, false, true);
        names.Start();
        rooms.Start();
        Sync(names);
        SyncRoomIndex(rooms);
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        const int persisted = TipHeight();
        BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), persisted + 1 - INDEX_PRUNE_LOCK_MARGIN);

        // A block processed but not yet on disk does not move the lock.
        Mine();
        BOOST_CHECK(names.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK(rooms.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), persisted + 1 - INDEX_PRUNE_LOCK_MARGIN);
        // Once both are on disk, it does.
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), persisted + 2 - INDEX_PRUNE_LOCK_MARGIN);

        // The name index disables itself: its lock goes; the room index's stays.
        names.InjectFailureForTesting();
        Mine({RoomTx("Paris", bob, FEE)});
        BOOST_CHECK(names.BlockUntilSyncedToCurrentChain());
        BOOST_CHECK(names.IsFailed());
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), TipHeight() + 1 - INDEX_PRUNE_LOCK_MARGIN); // the room index's
        names.Stop();
        rooms.Stop();
        SyncWithValidationInterfaceQueue();
    }
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), std::numeric_limits<int>::max());
}

// Pruning never deletes blocks an index has not processed: indexes stopped at
// height H resume after pruning. Without their locks, the same pruning makes
// them disable themselves, and the node keeps running.
BOOST_AUTO_TEST_CASE(pruning_keeps_blocks_indexes_have_not_processed)
{
    FastPruneMode prune_mode;
    const auto mine_empty = [&](int n) {
        for (int i = 0; i < n; ++i) CreateAndProcessBlock({}, coinbase_script);
    };

    // The fixture's blocks are in one large file; later ones go to small files.
    mine_empty(30);

    // Both indexes on disk at H, then stopped: their locks stay.
    auto names = std::make_unique<SmsgNameIndex>(1 << 20, false, true);
    auto rooms = std::make_unique<SmsgRoomIndex>(1 << 20, false, true);
    names->Start();
    rooms->Start();
    Sync(*names);
    SyncRoomIndex(*rooms);
    ::ChainstateActive().ForceFlushStateToDisk();
    SyncWithValidationInterfaceQueue();
    const int h = TipHeight();
    names->Stop();
    rooms->Stop();
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), h + 1 - INDEX_PRUNE_LOCK_MARGIN);

    // The node moves on: a registration, then enough blocks that a manual
    // prune to tip - 288 would reach well past H.
    const CMutableTransaction oslo = RoomTx("Oslo", alice, FEE);
    Mine({oslo});
    mine_empty(900);
    PruneBlockFilesManual(TipHeight() - MIN_BLOCKS_TO_KEEP);
    BOOST_CHECK(!HaveData(1));                                  // pruning happened
    for (int height = h + 1 - INDEX_PRUNE_LOCK_MARGIN; height <= TipHeight(); ++height) {
        BOOST_REQUIRE_MESSAGE(HaveData(height), "block " << height << " pruned under the lock");
    }

    // The indexes resume from H and catch up.
    names.reset();
    rooms.reset();
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), std::numeric_limits<int>::max());
    names = std::make_unique<SmsgNameIndex>(1 << 20, false, false);
    rooms = std::make_unique<SmsgRoomIndex>(1 << 20, false, false);
    names->Start();
    rooms->Start();
    Sync(*names);
    SyncRoomIndex(*rooms);
    BOOST_CHECK(!names->IsFailed());
    BOOST_CHECK(!rooms->IsFailed());
    BOOST_CHECK(Name(*names, "oslo").owner_pubkey == Pub(alice));
    SmsgRoomIndexEntry entry;
    BOOST_CHECK(rooms->FindRoom(oslo.GetHash(), entry));
    ::ChainstateActive().ForceFlushStateToDisk();
    SyncWithValidationInterfaceQueue();
    const int t = TipHeight();
    names.reset(); // destroyed: no locks
    rooms.reset();

    // Control: without locks, the same pruning goes past T, and indexes
    // resuming from T disable themselves; the node keeps running.
    mine_empty(900);
    PruneBlockFilesManual(TipHeight() - MIN_BLOCKS_TO_KEEP);
    BOOST_CHECK(!HaveData(t + 1));
    names = std::make_unique<SmsgNameIndex>(1 << 20, false, false);
    rooms = std::make_unique<SmsgRoomIndex>(1 << 20, false, false);
    names->Start();
    rooms->Start();
    std::string reason;
    BOOST_CHECK(names->IsFailed(&reason));
    BOOST_CHECK_MESSAGE(reason.find("-reindex") != std::string::npos, reason);
    const int64_t start = GetTimeMillis();
    while (!rooms->IsFailed()) {
        BOOST_REQUIRE(start + 10000 > GetTimeMillis());
        UninterruptibleSleep(std::chrono::milliseconds{50});
    }
    BOOST_CHECK(rooms->IsFailed(&reason));
    BOOST_CHECK_MESSAGE(reason.find("-reindex") != std::string::npos, reason);
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), std::numeric_limits<int>::max()); // disabled: no locks
    BOOST_CHECK(!ShutdownRequested());
    const int height = TipHeight();
    mine_empty(1);
    BOOST_CHECK_EQUAL(TipHeight(), height + 1);
    names.reset();
    rooms.reset();
    SyncWithValidationInterfaceQueue();
}

// Automatic pruning (-prune=<target>) honours the locks the same way.
BOOST_AUTO_TEST_CASE(automatic_pruning_respects_index_locks)
{
    FastPruneMode prune_mode;
    const uint64_t saved_target = nPruneTarget;
    nPruneTarget = 1; // prune everything allowed
    const auto mine_empty = [&](int n) {
        for (int i = 0; i < n; ++i) CreateAndProcessBlock({}, coinbase_script);
    };
    mine_empty(30);

    auto names = std::make_unique<SmsgNameIndex>(1 << 20, false, true);
    names->Start();
    Sync(*names);
    ::ChainstateActive().ForceFlushStateToDisk();
    SyncWithValidationInterfaceQueue();
    const int h = TipHeight();
    names->Stop();
    SyncWithValidationInterfaceQueue();

    mine_empty(1200); // past nPruneAfterHeight and far past h; pruning runs as blocks are written
    ::ChainstateActive().ForceFlushStateToDisk();
    BOOST_CHECK(!HaveData(1));
    for (int height = h + 1 - INDEX_PRUNE_LOCK_MARGIN; height <= TipHeight(); ++height) {
        BOOST_REQUIRE_MESSAGE(HaveData(height), "block " << height << " pruned under the lock");
    }
    names.reset();
    names = std::make_unique<SmsgNameIndex>(1 << 20, false, false);
    names->Start();
    Sync(*names);
    BOOST_CHECK(!names->IsFailed());
    names.reset();
    SyncWithValidationInterfaceQueue();
    nPruneTarget = saved_target;
}

// A lock that holds back every file due for pruning must not stall automatic
// pruning: the node then flushes in full, the index commits (moving its lock),
// and the next check prunes. The index runs throughout; nothing flushes
// explicitly.
BOOST_AUTO_TEST_CASE(automatic_pruning_does_not_stall_behind_index_locks)
{
    FastPruneMode prune_mode;
    const uint64_t saved_target = nPruneTarget;
    nPruneTarget = 1;

    // On disk at the fixture's tip, which is the last block of the first
    // file: under the lock (tip + 1 - margin) no file can go yet.
    auto names = std::make_unique<SmsgNameIndex>(1 << 20, false, true);
    names->Start();
    Sync(*names);
    const int h = TipHeight();
    BOOST_CHECK_EQUAL(GetIndexPruneLockHeight(), h + 1 - INDEX_PRUNE_LOCK_MARGIN);

    for (int i = 0; i < 1200; ++i) CreateAndProcessBlock({}, coinbase_script);
    BOOST_CHECK(names->BlockUntilSyncedToCurrentChain());
    SyncWithValidationInterfaceQueue();

    BOOST_CHECK(!HaveData(1));      // pruning went ahead
    BOOST_CHECK(!HaveData(h + 100));
    const int lock = GetIndexPruneLockHeight();
    BOOST_CHECK(lock > h + 1 - INDEX_PRUNE_LOCK_MARGIN); // the index committed, its lock moved
    for (int height = lock; height <= TipHeight(); ++height) {
        BOOST_REQUIRE_MESSAGE(HaveData(height), "block " << height << " pruned under the lock");
    }
    BOOST_CHECK(!names->IsFailed());
    names.reset();
    SyncWithValidationInterfaceQueue();
    nPruneTarget = saved_target;
}

// The initial sync saves its position periodically (the first time at once).
// It must save the last block written, never the block it is about to read:
// otherwise a crash between the two skips that block's rooms for good. The
// unreadable block below leaves the index exactly as such a crash would.
BOOST_AUTO_TEST_CASE(room_index_sync_saves_only_written_blocks)
{
    {
        SmsgRoomIndex rooms(1 << 20, false, true);
        rooms.Start();
        SyncRoomIndex(rooms);
        ::ChainstateActive().ForceFlushStateToDisk();
        SyncWithValidationInterfaceQueue();
        rooms.Stop();
        SyncWithValidationInterfaceQueue();
    }
    // Saved at A. B holds a room; the index has not seen B or C.
    const CMutableTransaction rome = RoomTx("Rome", alice, FEE);
    Mine({rome});
    Mine();

    CBlockIndex* b;
    int saved_file;
    unsigned int saved_pos;
    {
        LOCK(cs_main);
        b = ::ChainActive()[::ChainActive().Height() - 1];
        const CBlockIndex* c = ::ChainActive().Tip();
        saved_file = b->nFile;
        saved_pos = b->nDataPos;
        b->nFile = c->nFile;
        b->nDataPos = c->nDataPos;
    }
    {
        // Resumes from A: saves its position, then cannot read B and stops.
        SmsgRoomIndex rooms(1 << 20, false, false);
        rooms.Start();
        const int64_t start = GetTimeMillis();
        while (!rooms.IsFailed()) {
            BOOST_REQUIRE(start + 10000 > GetTimeMillis());
            UninterruptibleSleep(std::chrono::milliseconds{50});
        }
        rooms.Stop();
        SyncWithValidationInterfaceQueue();
    }
    {
        LOCK(cs_main);
        b->nFile = saved_file;
        b->nDataPos = saved_pos;
    }
    // Next start: resumes from what is on disk, which must be before B.
    SmsgRoomIndex rooms(1 << 20, false, false);
    rooms.Start();
    SyncRoomIndex(rooms);
    SmsgRoomIndexEntry entry;
    BOOST_CHECK_MESSAGE(rooms.FindRoom(rome.GetHash(), entry), "the room in block B was skipped");
    BOOST_CHECK_EQUAL(entry.nHeight, b->nHeight);
    BOOST_CHECK(!ShutdownRequested());
    rooms.Stop();
    SyncWithValidationInterfaceQueue();
}

/** A minimal index that counts the blocks written to it (no floor, no lock). */
class CountingIndex final : public BaseIndex
{
    const std::unique_ptr<DB> m_db;

protected:
    bool WriteBlock(const CBlock&, const CBlockIndex*) override
    {
        ++written;
        return true;
    }
    BaseIndex::DB& GetDB() const override { return *m_db; }
    const char* GetName() const override { return "countingindex"; }

public:
    std::atomic<int> written{0};
    explicit CountingIndex(bool wipe)
        : m_db(new DB(GetDataDir() / "indexes" / "countingindex", 1 << 20, false, wipe)) {}
    ~CountingIndex() override
    {
        Interrupt();
        Stop();
    }
};

// Stopped before writing its first block, an index must save "nothing
// indexed", not the chain tip (GetLocator(nullptr) gives the tip's).
BOOST_AUTO_TEST_CASE(index_stopped_before_first_block_saves_nothing)
{
    {
        CountingIndex index(true);
        index.Interrupt(); // a shutdown as the initial sync starts
        index.Start();
        index.Stop();
        BOOST_CHECK_EQUAL(index.written.load(), 0);
    }
    CountingIndex index(false);
    index.Start();
    const int64_t start = GetTimeMillis();
    while (!index.BlockUntilSyncedToCurrentChain()) {
        BOOST_REQUIRE(start + 10000 > GetTimeMillis());
        UninterruptibleSleep(std::chrono::milliseconds{50});
    }
    BOOST_CHECK_EQUAL(index.written.load(), TipHeight() + 1); // every block, genesis included
    index.Stop();
    SyncWithValidationInterfaceQueue();
}

namespace {
/** Opens the room index database directly (the index must be stopped). */
std::unique_ptr<CDBWrapper> OpenRoomDB()
{
    return std::make_unique<CDBWrapper>(GetDataDir() / "indexes" / "smsgroomindex", 1 << 20, false, false);
}

/** Builds the room index from scratch, then stops it. */
void BuildRoomIndex()
{
    SmsgRoomIndex rooms(1 << 20, false, true);
    rooms.Start();
    SyncRoomIndex(rooms);
    rooms.Stop();
    SyncWithValidationInterfaceQueue();
}

bool StartAndFind(const uint256& txid, bool* failed = nullptr)
{
    SmsgRoomIndex rooms(1 << 20, false, false);
    rooms.Start();
    SyncRoomIndex(rooms);
    SmsgRoomIndexEntry entry;
    const bool found = rooms.FindRoom(txid, entry);
    if (failed) *failed = rooms.IsFailed();
    rooms.Stop();
    SyncWithValidationInterfaceQueue();
    return found;
}
} // namespace

// An index without the current format version (built before the sync commit
// fix) is rebuilt once on upgrade, which restores a room it skipped.
BOOST_AUTO_TEST_CASE(room_index_upgrade_rebuilds_once)
{
    const CMutableTransaction rome = RoomTx("Rome", alice, FEE);
    Mine({rome});
    BuildRoomIndex();
    uint32_t version = 0;
    {
        auto db = OpenRoomDB();
        BOOST_REQUIRE(db->Read('V', version)); // a new index carries the version
        BOOST_CHECK_EQUAL(version, SmsgRoomIndex::CURRENT_VERSION);
        // An old index that missed Rome: no version, no entry.
        db->Erase(std::make_pair('R', rome.GetHash()), true);
        db->Erase('V', true);
    }
    BOOST_CHECK(StartAndFind(rome.GetHash()));
    {
        auto db = OpenRoomDB();
        version = 0;
        BOOST_CHECK(db->Read('V', version));
        BOOST_CHECK_EQUAL(version, SmsgRoomIndex::CURRENT_VERSION);
        // Current version: the next start must not rebuild.
        db->Erase(std::make_pair('R', rome.GetHash()), true);
    }
    BOOST_CHECK(!StartAndFind(rome.GetHash()));
}

// A newer (unknown) version is rebuilt too, as the name index does.
BOOST_AUTO_TEST_CASE(room_index_unknown_version_rebuilds)
{
    const CMutableTransaction rome = RoomTx("Rome", alice, FEE);
    Mine({rome});
    BuildRoomIndex();
    {
        auto db = OpenRoomDB();
        db->Erase(std::make_pair('R', rome.GetHash()), true);
        db->Write('V', SmsgRoomIndex::CURRENT_VERSION + 1, true);
    }
    BOOST_CHECK(StartAndFind(rome.GetHash()));
}

// On a pruned node a rebuild would disable the index: the old one is kept,
// unversioned, so the check repeats at every start until -reindex.
BOOST_AUTO_TEST_CASE(room_index_upgrade_keeps_index_when_pruned)
{
    const CMutableTransaction rome = RoomTx("Rome", alice, FEE);
    Mine({rome});
    Mine();
    BuildRoomIndex();
    {
        auto db = OpenRoomDB();
        db->Erase('V', true);
    }
    CBlockIndex* pruned;
    {
        LOCK(cs_main);
        pruned = ::ChainActive()[::ChainActive().Height() - 1]; // Rome's block
        BOOST_REQUIRE(pruned->nStatus & BLOCK_HAVE_DATA);
        pruned->nStatus &= ~BLOCK_HAVE_DATA;
    }
    bool failed = true;
    const bool found = StartAndFind(rome.GetHash(), &failed);
    {
        LOCK(cs_main);
        pruned->nStatus |= BLOCK_HAVE_DATA;
    }
    BOOST_CHECK(found);
    BOOST_CHECK(!failed);
    BOOST_CHECK(!ShutdownRequested());
    uint32_t version = 0;
    BOOST_CHECK(!OpenRoomDB()->Read('V', version));
}

BOOST_AUTO_TEST_SUITE_END()
