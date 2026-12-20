// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Unit tests for the room name rules (doc/ROOM_NAMES_SPEC.md §2-§6,
// doc/TASK_room_names_daemon.md RD-02 and §6).

#include <smsg/roomnames.h>

#include <evo/smsgroomtx.h>
#include <evo/specialtx.h>
#include <key.h>
#include <script/standard.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <version.h>

#include <boost/test/unit_test.hpp>

#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace roomnames;

namespace {

constexpr CAmount FEE = 10 * COIN;
constexpr CAmount OWNER_COIN = COIN / 1000;
constexpr int ACTIVATION = 100;
constexpr int LEASE = 200;
constexpr int WINDOW = 20;
constexpr int GRACE = 20;

std::vector<uint8_t> Bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

CScript P2PKH(const CKey& key) { return GetScriptForDestination(PKHash(key.GetPubKey())); }

std::vector<uint8_t> Pub(const CKey& key)
{
    const CPubKey pk = key.GetPubKey();
    return std::vector<uint8_t>(pk.begin(), pk.end());
}

std::vector<uint8_t> Serialise(const NameMap& names)
{
    CDataStream ss(SER_DISK, PROTOCOL_VERSION);
    ss << names;
    return std::vector<uint8_t>(ss.begin(), ss.end());
}

/** A room transaction and the outputs it spends (as block undo data would give them). */
struct RoomTx {
    CTransactionRef tx;
    std::vector<CTxOut> spent;
};

struct RoomNamesSetup : public BasicTestingSetup {
    CKey funder, budget, alice, bob, carol;
    CKey admin[3];
    Params p;

    RoomNamesSetup()
    {
        for (CKey* k : {&funder, &budget, &alice, &bob, &carol, &admin[0], &admin[1], &admin[2]}) {
            k->MakeNewKey(true);
        }
        p.nRoomNamesHeight = ACTIVATION;
        p.nRoomNameFee = FEE;
        p.budgetScript = P2PKH(budget);
        p.adminScript = GetScriptForDestination(ScriptHash(GetScriptForMultisig(
            2, {admin[0].GetPubKey(), admin[1].GetPubKey(), admin[2].GetPubKey()})));
        p.nLease = LEASE;
        p.nRenewWindow = WINDOW;
        p.nGrace = GRACE;
    }

    /**
     * Build a type 8 transaction.
     * @param op_return    full OP_RETURN script, or empty for none
     * @param payload_key  payload.vchRoomPubKey
     * @param fee_outputs  values paid to fee_script (one output each)
     * @param spent        scriptPubKeys of the outputs spent, one input each
     */
    RoomTx MakeRaw(const CScript& op_return, const CKey& payload_key,
                   const std::vector<CAmount>& fee_outputs, const std::vector<CScript>& spent,
                   uint32_t flags = SMSG_ROOM_MODERATED, uint32_t retention = 31,
                   const CScript* fee_script = nullptr)
    {
        CMutableTransaction mtx;
        mtx.nVersion = 3;
        mtx.nType = TRANSACTION_SMSG_ROOM;
        RoomTx out;
        for (const CScript& s : spent) {
            mtx.vin.emplace_back(COutPoint(InsecureRand256(), 0));
            out.spent.emplace_back(COIN, s);
        }
        if (!op_return.empty()) mtx.vout.emplace_back(0, op_return);
        for (CAmount v : fee_outputs) {
            mtx.vout.emplace_back(v, fee_script ? *fee_script : p.budgetScript);
        }
        mtx.vout.emplace_back(OWNER_COIN, P2PKH(payload_key));

        CSmsgRoomTx payload;
        payload.nFlags = flags;
        payload.vchRoomPubKey = Pub(payload_key);
        payload.nRetentionDays = retention;
        SetTxPayload(mtx, payload);
        out.tx = MakeTransactionRef(std::move(mtx));
        return out;
    }

    CScript NameScript(const std::string& name) { return CScript() << OP_RETURN << Bytes(name); }

    /** Registration attempt: funded from an unrelated key. */
    RoomTx Reg(const std::string& name, const CKey& key, CAmount fee = FEE)
    {
        return MakeRaw(NameScript(name), key, fee ? std::vector<CAmount>{fee} : std::vector<CAmount>{}, {P2PKH(funder)});
    }

    /** Update attempt: spends a P2PKH output of `spender` and names `new_owner` in the payload. */
    RoomTx Upd(const std::string& name, const CKey& spender, const CKey& new_owner, CAmount fee = 0,
               uint32_t flags = SMSG_ROOM_MODERATED, uint32_t retention = 31)
    {
        return MakeRaw(NameScript(name), new_owner, fee ? std::vector<CAmount>{fee} : std::vector<CAmount>{},
                       {P2PKH(funder), P2PKH(spender)}, flags, retention);
    }

    /** Admin override: spends an adminScript output, no fee. */
    RoomTx Adm(const std::string& name, const CKey& key, uint32_t flags = SMSG_ROOM_MODERATED)
    {
        return MakeRaw(NameScript(name), key, {}, {p.adminScript, P2PKH(funder)}, flags);
    }

    ApplyResult Apply(const RoomTx& t, int h, std::optional<NameRecord>& rec)
    {
        return ApplyTx(*t.tx, t.spent, h, p, rec);
    }

    /** Register `name` for `key` at height h and return the record. */
    NameRecord Owned(const std::string& name, const CKey& key, int h)
    {
        std::optional<NameRecord> rec;
        BOOST_REQUIRE(Apply(Reg(name, key), h, rec).kind == TxKind::REGISTER);
        BOOST_REQUIRE(rec);
        return *rec;
    }

    CTransactionRef Coinbase()
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back();
        mtx.vin[0].scriptSig = CScript() << OP_0 << OP_0;
        mtx.vout.emplace_back(50 * COIN, P2PKH(funder));
        return MakeTransactionRef(std::move(mtx));
    }
};

/** Assemble a block: coinbase first, then the given transactions, with their spent outputs. */
struct TestBlock {
    std::vector<CTransactionRef> vtx;
    std::vector<std::vector<CTxOut>> spent;

    TestBlock(const CTransactionRef& coinbase, const std::vector<RoomTx>& txs)
    {
        vtx.push_back(coinbase);
        spent.emplace_back();
        for (const RoomTx& t : txs) {
            vtx.push_back(t.tx);
            spent.push_back(t.spent);
        }
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(room_names_tests, RoomNamesSetup)

// ---------------------------------------------------------------------------
// §2.2 / §2.3 normalisation and eligibility
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(normalise_valid)
{
    BOOST_CHECK(Normalise("london") == std::string("london"));
    BOOST_CHECK(Normalise("London") == std::string("london"));
    BOOST_CHECK(Normalise("LONDON") == std::string("london"));
    BOOST_CHECK(Normalise("Room42") == std::string("room42"));
    BOOST_CHECK(Normalise("0") == std::string("0"));
    BOOST_CHECK(Normalise("new york") == std::string("new york"));
    // '-' and '_' become spaces
    BOOST_CHECK(Normalise("new-york") == std::string("new york"));
    BOOST_CHECK(Normalise("new_york") == std::string("new york"));
    BOOST_CHECK(Normalise("New_York-City") == std::string("new york city"));
    BOOST_CHECK(Normalise("a b c") == std::string("a b c"));
    BOOST_CHECK(Normalise("1 2-3_4") == std::string("1 2 3 4"));
}

BOOST_AUTO_TEST_CASE(normalise_ineligible)
{
    BOOST_CHECK(!Normalise(""));
    BOOST_CHECK(!Normalise(" "));
    BOOST_CHECK(!Normalise("-"));
    BOOST_CHECK(!Normalise("_ -"));
    // non-ASCII: any byte >= 0x80, even where it would lowercase to ASCII
    BOOST_CHECK(!Normalise("caf\xc3\xa9"));        // café
    BOOST_CHECK(!Normalise("\xd0\x9c\xd0\xbe"));   // Cyrillic
    BOOST_CHECK(!Normalise("london\x80"));
    BOOST_CHECK(!Normalise("\xff"));
    BOOST_CHECK(!Normalise("\xef\xbc\xa1"));       // fullwidth A
    // '#' can never appear (spec §2.4 suffixed display)
    BOOST_CHECK(!Normalise("london#abcdef012345"));
    BOOST_CHECK(!Normalise("#"));
    // other punctuation and control bytes
    BOOST_CHECK(!Normalise("a.b"));
    BOOST_CHECK(!Normalise("a+b"));
    BOOST_CHECK(!Normalise("a/b"));
    BOOST_CHECK(!Normalise("a@b"));
    BOOST_CHECK(!Normalise("a\x01" "b"));
    BOOST_CHECK(!Normalise("a\x7f" "b"));
    BOOST_CHECK(!Normalise(std::string("lon\0don", 7)));
    // Only the ASCII space counts as a separator: no collapsing, no trimming
    BOOST_CHECK(!Normalise("new  york"));
    BOOST_CHECK(!Normalise(" london"));
    BOOST_CHECK(!Normalise("london "));
    BOOST_CHECK(!Normalise("  new    york  "));
    // '-' and '_' map to a space before the check, so these are double,
    // leading or trailing spaces too
    BOOST_CHECK(!Normalise("new--york"));
    BOOST_CHECK(!Normalise("New-_-York"));
    BOOST_CHECK(!Normalise("new- york"));
    BOOST_CHECK(!Normalise("-london"));
    BOOST_CHECK(!Normalise("london_"));
    // Other whitespace and control bytes are never separators
    BOOST_CHECK(!Normalise("new\tyork"));
    BOOST_CHECK(!Normalise("new\nyork"));
    BOOST_CHECK(!Normalise("new\ryork"));
    BOOST_CHECK(!Normalise("new\vyork"));
    BOOST_CHECK(!Normalise("new\fyork"));
    BOOST_CHECK(!Normalise("london\n"));
}

BOOST_AUTO_TEST_CASE(normalise_length_boundary)
{
    const std::string a64(64, 'a');
    BOOST_CHECK(Normalise(a64) == a64);
    BOOST_CHECK(!Normalise(std::string(65, 'a')));
    BOOST_CHECK(Normalise(std::string(64, 'A')) == a64);
    // Spaces count towards the 64
    BOOST_CHECK(Normalise(std::string(62, 'a') + " b") == std::string(62, 'a') + " b");
    BOOST_CHECK(Normalise(std::string(62, 'a') + "-B") == std::string(62, 'a') + " b");
    BOOST_CHECK(!Normalise(std::string(63, 'a') + " b"));
    BOOST_CHECK(!Normalise("a" + std::string(70, ' ') + "b"));
}

/** Naive reference for §2.2/§2.3, written independently of the implementation. */
static std::optional<std::string> ReferenceNormalise(const std::string& raw)
{
    for (unsigned char c : raw) {
        if (c >= 0x80) return std::nullopt;
    }
    std::string s;
    for (unsigned char c : raw) {
        char d = (c >= 'A' && c <= 'Z') ? char(c + 32) : char(c);
        if (d == '-' || d == '_') d = ' ';
        s.push_back(d);
    }
    if (s.size() < 1 || s.size() > 64) return std::nullopt;
    if (!std::regex_match(s, std::regex("[a-z0-9]+( [a-z0-9]+)*"))) return std::nullopt;
    return s;
}

BOOST_AUTO_TEST_CASE(normalise_matches_reference_random)
{
    // Half the inputs use only bytes that can appear in an eligible name, so
    // that eligible results are common; the rest add the interesting bytes.
    const std::string near = "aZ09azAZ -_";
    const std::string wide = "aZ09  -_\t\n\r\v\f#.\x01\x7f\x80\xff";
    int eligible = 0;
    for (int i = 0; i < 20000; ++i) {
        const std::string& alphabet = (i % 2) ? near : wide;
        const size_t len = InsecureRandRange(80);
        std::string s;
        for (size_t j = 0; j < len; ++j) {
            s.push_back(alphabet[InsecureRandRange(alphabet.size())]);
        }
        const std::optional<std::string> got = Normalise(s);
        BOOST_REQUIRE_MESSAGE(got == ReferenceNormalise(s), "mismatch for input of length " << len);
        if (got) {
            ++eligible;
            BOOST_REQUIRE(Normalise(*got) == got); // idempotent
        }
    }
    BOOST_CHECK(eligible > 500); // the generator does reach eligible names
}

// ---------------------------------------------------------------------------
// §2.1 name source
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(extract_raw_name)
{
    BOOST_CHECK(ExtractRawName(*Reg("London", alice).tx) == std::string("London"));

    // No OP_RETURN output
    BOOST_CHECK(!ExtractRawName(*MakeRaw(CScript(), alice, {FEE}, {P2PKH(funder)}).tx));

    // Two OP_RETURN outputs: not "the single OP_RETURN output"
    {
        CMutableTransaction mtx(*Reg("London", alice).tx);
        mtx.vout.emplace_back(0, NameScript("Paris"));
        BOOST_CHECK(!ExtractRawName(CTransaction(mtx)));
    }

    // Bare OP_RETURN, and OP_RETURN followed by a non-push opcode
    BOOST_CHECK(!ExtractRawName(*MakeRaw(CScript() << OP_RETURN, alice, {FEE}, {P2PKH(funder)}).tx));
    BOOST_CHECK(!ExtractRawName(*MakeRaw(CScript() << OP_RETURN << OP_1, alice, {FEE}, {P2PKH(funder)}).tx));
    BOOST_CHECK(!ExtractRawName(*MakeRaw(CScript() << OP_RETURN << OP_DUP << Bytes("London"), alice, {FEE}, {P2PKH(funder)}).tx));

    // Only the first push counts
    BOOST_CHECK(ExtractRawName(*MakeRaw(CScript() << OP_RETURN << Bytes("London") << Bytes("Paris"), alice, {FEE}, {P2PKH(funder)}).tx) == std::string("London"));

    // Any push encoding is accepted (here PUSHDATA1 for a short push)
    {
        CScript s = CScript() << OP_RETURN;
        const std::vector<uint8_t> name = Bytes("London");
        s.push_back(OP_PUSHDATA1);
        s.push_back(static_cast<uint8_t>(name.size()));
        s.insert(s.end(), name.begin(), name.end());
        BOOST_CHECK(ExtractRawName(*MakeRaw(s, alice, {FEE}, {P2PKH(funder)}).tx) == std::string("London"));
    }

    // Empty push gives an empty raw name, which is ineligible
    {
        const RoomTx t = MakeRaw(CScript() << OP_RETURN << std::vector<uint8_t>(), alice, {FEE}, {P2PKH(funder)});
        BOOST_CHECK(ExtractRawName(*t.tx) == std::string(""));
        BOOST_CHECK(!NameOfTx(*t.tx));
    }

    // 64-byte boundary on the raw push (spec §2.1)
    BOOST_CHECK(ExtractRawName(*Reg(std::string(64, 'a'), alice).tx) == std::string(64, 'a'));
    BOOST_CHECK(!ExtractRawName(*Reg(std::string(65, 'a'), alice).tx));
    BOOST_CHECK(!ExtractRawName(*Reg("a" + std::string(70, ' ') + "b", alice).tx));
}

BOOST_AUTO_TEST_CASE(name_of_tx_and_names_in_block)
{
    BOOST_CHECK(NameOfTx(*Reg("New-York", alice).tx) == std::string("new york"));
    BOOST_CHECK(!NameOfTx(*Reg("caf\xc3\xa9", alice).tx));

    CMutableTransaction normal;
    normal.vin.emplace_back(COutPoint(InsecureRand256(), 0));
    normal.vout.emplace_back(0, NameScript("Berlin"));
    normal.vout.emplace_back(FEE, p.budgetScript);

    const TestBlock b(Coinbase(), {Reg("London", alice), Reg("LONDON", bob), Reg("Paris", alice), Reg("a.b", alice)});
    std::vector<CTransactionRef> vtx = b.vtx;
    vtx.push_back(MakeTransactionRef(std::move(normal)));
    BOOST_CHECK(NamesInBlock(vtx) == (std::set<std::string>{"london", "paris"}));
}

// ---------------------------------------------------------------------------
// §6 lease states
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(state_ranges)
{
    BOOST_CHECK(GetState(nullptr, 150, p) == State::FREE);
    NameRecord rec;
    rec.expiry = 1000;
    BOOST_CHECK(GetState(&rec, 999, p) == State::OWNED);
    BOOST_CHECK(GetState(&rec, 1000, p) == State::GRACE);
    BOOST_CHECK(GetState(&rec, 1000 + GRACE - 1, p) == State::GRACE);
    BOOST_CHECK(GetState(&rec, 1000 + GRACE, p) == State::FREE);
}

// ---------------------------------------------------------------------------
// §3 registration
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(register_basic)
{
    const RoomTx t = Reg("London", alice);
    std::optional<NameRecord> rec;
    const ApplyResult r = Apply(t, 150, rec);
    BOOST_CHECK(r.kind == TxKind::REGISTER);
    BOOST_CHECK(!r.renewed);
    BOOST_REQUIRE(rec);
    BOOST_CHECK_EQUAL(rec->display, "London");
    BOOST_CHECK(rec->room_txid == t.tx->GetHash());
    BOOST_CHECK(rec->owner_pubkey == Pub(alice));
    BOOST_CHECK_EQUAL(rec->flags, (uint32_t)SMSG_ROOM_MODERATED);
    BOOST_CHECK_EQUAL(rec->retention_days, 31U);
    BOOST_CHECK_EQUAL(rec->reg_height, 150);
    BOOST_CHECK_EQUAL(rec->expiry, 150 + LEASE);
    BOOST_CHECK(GetState(&*rec, 150, p) == State::OWNED);
}

BOOST_AUTO_TEST_CASE(register_activation_height)
{
    std::optional<NameRecord> rec;
    BOOST_CHECK(Apply(Reg("London", alice), ACTIVATION - 1, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(!rec);
    BOOST_CHECK(Apply(Reg("London", alice), ACTIVATION, rec).kind == TxKind::REGISTER);
    BOOST_CHECK(rec);
}

BOOST_AUTO_TEST_CASE(register_fee_rules)
{
    std::optional<NameRecord> rec;
    // No fee, or one satoshi short
    BOOST_CHECK(Apply(Reg("London", alice, 0), 150, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(Apply(Reg("London", alice, FEE - 1), 150, rec).kind == TxKind::PLAIN);
    // Fee split over two outputs: no single output pays the fee
    BOOST_CHECK(Apply(MakeRaw(NameScript("London"), alice, {FEE / 2, FEE / 2}, {P2PKH(funder)}), 150, rec).kind == TxKind::PLAIN);
    // Fee paid to the wrong script
    const CScript other = P2PKH(carol);
    BOOST_CHECK(Apply(MakeRaw(NameScript("London"), alice, {FEE}, {P2PKH(funder)}, SMSG_ROOM_MODERATED, 31, &other), 150, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(!rec);
    // Overpaying is fine
    BOOST_CHECK(Apply(Reg("London", alice, 2 * FEE), 150, rec).kind == TxKind::REGISTER);
}

BOOST_AUTO_TEST_CASE(register_ineligible_or_missing_name)
{
    std::optional<NameRecord> rec;
    BOOST_CHECK(Apply(Reg("caf\xc3\xa9", alice), 150, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(Apply(Reg("london#abcdef012345", alice), 150, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(Apply(MakeRaw(CScript(), alice, {FEE}, {P2PKH(funder)}), 150, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(!rec);
}

BOOST_AUTO_TEST_CASE(register_when_owned_fails)
{
    std::optional<NameRecord> rec = Owned("London", alice, 150);
    const NameRecord before = *rec;
    BOOST_CHECK(Apply(Reg("london", bob), 151, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == before);
}

BOOST_AUTO_TEST_CASE(second_registration_same_block)
{
    const RoomTx first = Reg("London", alice);
    const RoomTx second = Reg("LONDON", bob);
    const TestBlock b(Coinbase(), {first, second});
    NameMap names;
    BlockUndo undo;
    const std::vector<ApplyResult> kinds = ConnectBlock(b.vtx, b.spent, 150, p, names, undo);
    BOOST_REQUIRE_EQUAL(kinds.size(), 3U);
    BOOST_CHECK(kinds[0].kind == TxKind::PLAIN);
    BOOST_CHECK(kinds[1].kind == TxKind::REGISTER);
    BOOST_CHECK(kinds[2].kind == TxKind::PLAIN);
    BOOST_REQUIRE(names.count("london"));
    BOOST_CHECK(names["london"].owner_pubkey == Pub(alice));
    BOOST_CHECK(names["london"].room_txid == first.tx->GetHash());
}

// ---------------------------------------------------------------------------
// §4 owner updates: renewal
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(renew_window_boundary)
{
    const int reg = 150, E = reg + LEASE;
    const NameRecord base = Owned("London", alice, reg);

    // E - W - 1: settings apply, no renewal
    {
        std::optional<NameRecord> rec = base;
        const ApplyResult r = Apply(Upd("London", alice, alice, FEE), E - WINDOW - 1, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(!r.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E);
    }
    // E - W: renewed from the old expiry
    {
        std::optional<NameRecord> rec = base;
        const ApplyResult r = Apply(Upd("London", alice, alice, FEE), E - WINDOW, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(r.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E + LEASE);
        // No stacking: a second renewal right away is outside the new window
        const ApplyResult r2 = Apply(Upd("London", alice, alice, FEE), E - WINDOW + 1, rec);
        BOOST_CHECK(r2.kind == TxKind::UPDATE);
        BOOST_CHECK(!r2.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E + LEASE);
    }
    // E - 1: last block of the lease
    {
        std::optional<NameRecord> rec = base;
        BOOST_CHECK(Apply(Upd("London", alice, alice, FEE), E - 1, rec).renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E + LEASE);
    }
    // Inside the window but fee one satoshi short: no renewal
    {
        std::optional<NameRecord> rec = base;
        const ApplyResult r = Apply(Upd("London", alice, alice, FEE - 1), E - 1, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(!r.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E);
    }
}

BOOST_AUTO_TEST_CASE(renew_in_grace)
{
    const int reg = 150, E = reg + LEASE;
    const NameRecord base = Owned("London", alice, reg);

    // First block of grace, and last block of grace: expiry counts from the old E
    for (const int h : {E, E + 10, E + GRACE - 1}) {
        std::optional<NameRecord> rec = base;
        BOOST_CHECK(GetState(&*rec, h, p) == State::GRACE);
        const ApplyResult r = Apply(Upd("London", alice, alice, FEE), h, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(r.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, E + LEASE);
        BOOST_CHECK(rec->room_txid == base.room_txid);
        BOOST_CHECK(GetState(&*rec, h, p) == State::OWNED);
    }
    // Owner update in grace without a fee: settings only, still in grace
    {
        std::optional<NameRecord> rec = base;
        const ApplyResult r = Apply(Upd("London", alice, alice, 0, SMSG_ROOM_OPEN | SMSG_ROOM_MODERATED), E + 1, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(!r.renewed);
        BOOST_CHECK_EQUAL(rec->flags, (uint32_t)(SMSG_ROOM_OPEN | SMSG_ROOM_MODERATED));
        BOOST_CHECK(GetState(&*rec, E + 1, p) == State::GRACE);
    }
}

BOOST_AUTO_TEST_CASE(registration_by_other_key_in_grace_fails)
{
    const int E = 150 + LEASE;
    std::optional<NameRecord> rec = Owned("London", alice, 150);
    const NameRecord before = *rec;
    BOOST_CHECK(Apply(Reg("London", bob), E, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(Apply(Reg("London", bob), E + GRACE - 1, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == before);
}

BOOST_AUTO_TEST_CASE(free_after_grace_then_reregister)
{
    const int E = 150 + LEASE;
    const NameRecord base = Owned("London", alice, 150);

    // Another key takes the name at E + G
    {
        std::optional<NameRecord> rec = base;
        BOOST_CHECK(GetState(&*rec, E + GRACE, p) == State::FREE);
        const RoomTx t = Reg("london", bob);
        BOOST_CHECK(Apply(t, E + GRACE, rec).kind == TxKind::REGISTER);
        BOOST_CHECK(rec->owner_pubkey == Pub(bob));
        BOOST_CHECK(rec->room_txid == t.tx->GetHash());
        BOOST_CHECK_EQUAL(rec->display, "london");
        BOOST_CHECK_EQUAL(rec->reg_height, E + GRACE);
        BOOST_CHECK_EQUAL(rec->expiry, E + GRACE + LEASE);
    }
    // The old owner's "renewal" at E + G is no update: it is a registration attempt
    {
        std::optional<NameRecord> rec = base;
        const RoomTx t = Upd("London", alice, alice, FEE);
        const ApplyResult r = Apply(t, E + GRACE, rec);
        BOOST_CHECK(r.kind == TxKind::REGISTER);
        BOOST_CHECK(rec->room_txid == t.tx->GetHash());
        BOOST_CHECK_EQUAL(rec->expiry, E + GRACE + LEASE);
    }
    // ... and without a fee it is a plain room
    {
        std::optional<NameRecord> rec = base;
        BOOST_CHECK(Apply(Upd("London", alice, alice, 0), E + GRACE, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(*rec == base);
    }
}

// ---------------------------------------------------------------------------
// §4 owner updates: settings and transfer
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(transfer)
{
    const NameRecord base = Owned("London", alice, 150);
    std::optional<NameRecord> rec = base;

    const ApplyResult r = Apply(Upd("London", alice, bob), 160, rec);
    BOOST_CHECK(r.kind == TxKind::UPDATE);
    BOOST_CHECK(!r.renewed);
    BOOST_CHECK(rec->owner_pubkey == Pub(bob));
    BOOST_CHECK(rec->room_txid == base.room_txid);
    BOOST_CHECK_EQUAL(rec->display, base.display);
    BOOST_CHECK_EQUAL(rec->reg_height, base.reg_height);
    BOOST_CHECK_EQUAL(rec->expiry, base.expiry);

    // The old owner can no longer update
    const NameRecord after = *rec;
    BOOST_CHECK(Apply(Upd("London", alice, alice), 161, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == after);

    // The new owner can
    BOOST_CHECK(Apply(Upd("London", bob, carol), 162, rec).kind == TxKind::UPDATE);
    BOOST_CHECK(rec->owner_pubkey == Pub(carol));
}

BOOST_AUTO_TEST_CASE(flags_and_retention_change)
{
    const NameRecord base = Owned("London", alice, 150);
    std::optional<NameRecord> rec = base;
    BOOST_CHECK(Apply(Upd("LONDON", alice, alice, 0, SMSG_ROOM_OPEN | SMSG_ROOM_MODERATED, 7), 160, rec).kind == TxKind::UPDATE);
    BOOST_CHECK_EQUAL(rec->flags, (uint32_t)(SMSG_ROOM_OPEN | SMSG_ROOM_MODERATED));
    BOOST_CHECK_EQUAL(rec->retention_days, 7U);
    // The display name comes from the owning room, not from the update
    BOOST_CHECK_EQUAL(rec->display, "London");
    BOOST_CHECK(rec->room_txid == base.room_txid);
    BOOST_CHECK(rec->owner_pubkey == Pub(alice));
    BOOST_CHECK_EQUAL(rec->expiry, base.expiry);

    BOOST_CHECK(Apply(Upd("london", alice, alice, 0, 0, 1), 161, rec).kind == TxKind::UPDATE);
    BOOST_CHECK_EQUAL(rec->flags, 0U);
    BOOST_CHECK_EQUAL(rec->retention_days, 1U);
}

// ---------------------------------------------------------------------------
// §4 owner proof: from the spent output only
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(owner_proof_p2sh_push_does_not_count)
{
    const NameRecord base = Owned("London", alice, 150);

    // A P2SH output with a trivial redeem script, spent with a scriptSig that
    // pushes the owner's public key. Must not count as owner proof.
    const CScript redeem = CScript() << OP_TRUE;
    RoomTx t = MakeRaw(NameScript("London"), bob, {}, {P2PKH(funder), GetScriptForDestination(ScriptHash(redeem))});
    {
        CMutableTransaction mtx(*t.tx);
        const CPubKey pk = alice.GetPubKey();
        mtx.vin[1].scriptSig = CScript() << std::vector<uint8_t>(pk.begin(), pk.end())
                                         << std::vector<uint8_t>(redeem.begin(), redeem.end());
        t.tx = MakeTransactionRef(std::move(mtx));
    }
    std::optional<NameRecord> rec = base;
    BOOST_CHECK(Apply(t, 160, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == base);
}

BOOST_AUTO_TEST_CASE(owner_proof_scriptsig_push_on_other_output_does_not_count)
{
    const NameRecord base = Owned("London", alice, 150);
    RoomTx t = MakeRaw(NameScript("London"), bob, {}, {P2PKH(funder)});
    {
        CMutableTransaction mtx(*t.tx);
        const CPubKey pk = alice.GetPubKey();
        mtx.vin[0].scriptSig = CScript() << std::vector<uint8_t>(72, 0x30) << std::vector<uint8_t>(pk.begin(), pk.end());
        t.tx = MakeTransactionRef(std::move(mtx));
    }
    std::optional<NameRecord> rec = base;
    BOOST_CHECK(Apply(t, 160, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == base);
}

BOOST_AUTO_TEST_CASE(owner_proof_requires_exact_p2pkh)
{
    const NameRecord base = Owned("London", alice, 150);
    // P2PK of the owner key is not P2PKH
    {
        std::optional<NameRecord> rec = base;
        const RoomTx t = MakeRaw(NameScript("London"), bob, {}, {P2PKH(funder), GetScriptForRawPubKey(alice.GetPubKey())});
        BOOST_CHECK(Apply(t, 160, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(*rec == base);
    }
    // P2PKH of the owner key in any input position counts
    {
        std::optional<NameRecord> rec = base;
        const RoomTx t = MakeRaw(NameScript("London"), bob, {}, {P2PKH(funder), P2PKH(carol), P2PKH(alice)});
        BOOST_CHECK(Apply(t, 160, rec).kind == TxKind::UPDATE);
        BOOST_CHECK(rec->owner_pubkey == Pub(bob));
    }
}

BOOST_AUTO_TEST_CASE(spent_size_mismatch_is_rejected)
{
    std::optional<NameRecord> rec;
    const RoomTx t = Reg("London", alice);
    BOOST_CHECK_THROW(ApplyTx(*t.tx, {}, 150, p, rec), std::invalid_argument);
    BOOST_CHECK(!rec);
}

// ---------------------------------------------------------------------------
// §5 admin override
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(admin_override_each_state)
{
    const int reg = 150, E = reg + LEASE;
    const NameRecord base = Owned("London", alice, reg);

    struct Case { const char* label; std::optional<NameRecord> rec; int h; };
    std::vector<Case> cases{
        {"never registered", std::nullopt, 160},
        {"owned", base, 160},
        {"owned, renewal window", base, E - 1},
        {"grace", base, E + 1},
        {"free after lapse", base, E + GRACE},
    };
    for (Case& c : cases) {
        BOOST_TEST_MESSAGE(c.label);
        const RoomTx t = Adm("london", carol);
        const ApplyResult r = Apply(t, c.h, c.rec);
        BOOST_CHECK(r.kind == TxKind::ADMIN);
        BOOST_REQUIRE(c.rec);
        BOOST_CHECK(c.rec->room_txid == t.tx->GetHash());
        BOOST_CHECK(c.rec->owner_pubkey == Pub(carol));
        BOOST_CHECK_EQUAL(c.rec->display, "london");
        BOOST_CHECK_EQUAL(c.rec->reg_height, c.h);
        BOOST_CHECK_EQUAL(c.rec->expiry, c.h + LEASE);
        BOOST_CHECK(GetState(&*c.rec, c.h, p) == State::OWNED);
    }

    // Override resets a renewed expiry to h + lease
    {
        std::optional<NameRecord> rec = base;
        BOOST_REQUIRE(Apply(Upd("London", alice, alice, FEE), E - 1, rec).renewed);
        BOOST_CHECK(Apply(Adm("London", carol), E, rec).kind == TxKind::ADMIN);
        BOOST_CHECK_EQUAL(rec->expiry, E + LEASE);
    }
}

BOOST_AUTO_TEST_CASE(admin_override_precedence_and_limits)
{
    const NameRecord base = Owned("London", alice, 150);

    // Admin wins over an owner update in the same transaction
    {
        std::optional<NameRecord> rec = base;
        const RoomTx t = MakeRaw(NameScript("London"), carol, {FEE}, {p.adminScript, P2PKH(alice)});
        BOOST_CHECK(Apply(t, 160, rec).kind == TxKind::ADMIN);
        BOOST_CHECK(rec->room_txid == t.tx->GetHash());
    }
    // Ineligible name: plain room, nothing changes
    {
        std::optional<NameRecord> rec;
        BOOST_CHECK(Apply(Adm("caf\xc3\xa9", carol), 160, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(!rec);
    }
    // Before activation: plain room
    {
        std::optional<NameRecord> rec;
        BOOST_CHECK(Apply(Adm("London", carol), ACTIVATION - 1, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(!rec);
    }
    // A different multisig is not the admin script
    {
        std::optional<NameRecord> rec = base;
        const CScript other = GetScriptForDestination(ScriptHash(GetScriptForMultisig(
            2, {admin[0].GetPubKey(), admin[1].GetPubKey(), carol.GetPubKey()})));
        BOOST_CHECK(Apply(MakeRaw(NameScript("London"), carol, {}, {other}), 160, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(*rec == base);
    }
}

// ---------------------------------------------------------------------------
// Placeholder (empty) budget or admin script disables that path. An empty
// scriptPubKey is anyone-can-spend, so matching it would hand out names.
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(empty_budget_script_disables_fees)
{
    const NameRecord base = Owned("London", alice, 150);
    p.budgetScript = CScript();
    const CScript empty;
    // Registration paying the "fee" to an empty script
    {
        std::optional<NameRecord> rec;
        BOOST_CHECK(Apply(MakeRaw(NameScript("Paris"), alice, {FEE}, {P2PKH(funder)}, SMSG_ROOM_MODERATED, 31, &empty), 150, rec).kind == TxKind::PLAIN);
        BOOST_CHECK(!rec);
    }
    // Renewal paying to an empty script: owner update without renewal
    {
        std::optional<NameRecord> rec = base;
        const RoomTx t = MakeRaw(NameScript("London"), alice, {FEE}, {P2PKH(funder), P2PKH(alice)}, SMSG_ROOM_MODERATED, 31, &empty);
        const ApplyResult r = Apply(t, base.expiry - 1, rec);
        BOOST_CHECK(r.kind == TxKind::UPDATE);
        BOOST_CHECK(!r.renewed);
        BOOST_CHECK_EQUAL(rec->expiry, base.expiry);
    }
}

BOOST_AUTO_TEST_CASE(empty_admin_script_disables_override)
{
    const NameRecord base = Owned("London", alice, 150);
    p.adminScript = CScript();
    std::optional<NameRecord> rec = base;
    BOOST_CHECK(Apply(MakeRaw(NameScript("London"), carol, {}, {CScript(), P2PKH(funder)}), 160, rec).kind == TxKind::PLAIN);
    BOOST_CHECK(*rec == base);
}

// ---------------------------------------------------------------------------
// Blocks: ordering within a block
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(register_then_update_same_block)
{
    const RoomTx r = Reg("London", alice);
    const RoomTx u = Upd("London", alice, bob);
    const TestBlock b(Coinbase(), {r, u});
    NameMap names;
    BlockUndo undo;
    const std::vector<ApplyResult> kinds = ConnectBlock(b.vtx, b.spent, 150, p, names, undo);
    BOOST_REQUIRE_EQUAL(kinds.size(), 3U);
    BOOST_CHECK(kinds[1].kind == TxKind::REGISTER);
    BOOST_CHECK(kinds[2].kind == TxKind::UPDATE);
    BOOST_CHECK(names["london"].owner_pubkey == Pub(bob));
    BOOST_CHECK(names["london"].room_txid == r.tx->GetHash());
    // Undo restores "no record", not the intermediate state
    DisconnectBlock(undo, names);
    BOOST_CHECK(names.empty());
}

BOOST_AUTO_TEST_CASE(update_before_registration_same_block)
{
    // The update comes first in block order: the name is free, so it is a
    // registration attempt without a fee (plain), then the registration wins.
    const RoomTx u = Upd("London", alice, bob);
    const RoomTx r = Reg("London", alice);
    const TestBlock b(Coinbase(), {u, r});
    NameMap names;
    BlockUndo undo;
    const std::vector<ApplyResult> kinds = ConnectBlock(b.vtx, b.spent, 150, p, names, undo);
    BOOST_CHECK(kinds[1].kind == TxKind::PLAIN);
    BOOST_CHECK(kinds[2].kind == TxKind::REGISTER);
    BOOST_CHECK(names["london"].owner_pubkey == Pub(alice));
}

BOOST_AUTO_TEST_CASE(non_room_transactions_are_ignored)
{
    CMutableTransaction normal;
    normal.vin.emplace_back(COutPoint(InsecureRand256(), 0));
    normal.vout.emplace_back(0, NameScript("London"));
    normal.vout.emplace_back(FEE, p.budgetScript);

    // Type 8 with a payload that does not parse (cannot be in a valid block,
    // but the rules must not depend on that)
    CMutableTransaction bad(*Reg("London", alice).tx);
    bad.vExtraPayload = {0x01, 0x02};

    TestBlock b(Coinbase(), {});
    b.vtx.push_back(MakeTransactionRef(std::move(normal)));
    b.spent.push_back({CTxOut(COIN, P2PKH(funder))});
    b.vtx.push_back(MakeTransactionRef(std::move(bad)));
    b.spent.push_back({CTxOut(COIN, P2PKH(funder))});

    NameMap names;
    BlockUndo undo;
    const std::vector<ApplyResult> kinds = ConnectBlock(b.vtx, b.spent, 150, p, names, undo);
    BOOST_REQUIRE_EQUAL(kinds.size(), 3U);
    BOOST_CHECK(kinds[1].kind == TxKind::PLAIN);
    BOOST_CHECK(kinds[2].kind == TxKind::PLAIN);
    BOOST_CHECK(names.empty());
    BOOST_CHECK(undo.prev.empty());
}

// ---------------------------------------------------------------------------
// Transactions waiting in the mempool
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(waiting_transaction_update)
{
    const int h = 500;
    const NameRecord rec = Owned("london", alice, h);
    const int renew = h + LEASE - WINDOW; // first height a renewal counts
    const auto blocks = [&](const RoomTx& t, int next) {
        return ChangesOutcome(TxKind::UPDATE, *t.tx, t.spent, next, p, rec);
    };
    for (int next : {h + 1, renew, h + LEASE, h + LEASE + GRACE - 1}) {
        // Anybody can send these, and they change nothing.
        BOOST_CHECK(!blocks(Reg("london", bob, 0), next));
        BOOST_CHECK(!blocks(Reg("London", bob, FEE), next));
        BOOST_CHECK(!blocks(Upd("london", bob, bob), next));
        BOOST_CHECK(!blocks(Upd("london", bob, bob, FEE), next));
        // A P2SH output that pushes the owner's key proves nothing.
        BOOST_CHECK(!blocks(MakeRaw(NameScript("london"), bob, {}, {GetScriptForDestination(ScriptHash(P2PKH(alice)))}), next));

        BOOST_CHECK(blocks(Adm("london", bob), next));
        BOOST_CHECK(blocks(Adm("LONDON", alice), next));
        // Only the owner can send these: a second renewal would pay its fee for nothing,
        // and after a transfer the sender is no longer the owner.
        BOOST_CHECK(blocks(Upd("london", alice, alice, FEE), next));
        BOOST_CHECK(blocks(Upd("london", alice, bob), next));
        BOOST_CHECK(blocks(Upd("london", alice, alice), next));
    }
}

BOOST_AUTO_TEST_CASE(waiting_transaction_registration)
{
    const int h = 500;
    const NameRecord lapsed = Owned("london", alice, h);
    const int free = h + LEASE + GRACE;
    const auto blocks = [&](const RoomTx& t, int next, const std::optional<NameRecord>& rec) {
        return ChangesOutcome(TxKind::REGISTER, *t.tx, t.spent, next, p, rec);
    };
    for (const std::optional<NameRecord>& rec : {std::optional<NameRecord>{}, std::optional<NameRecord>{lapsed}}) {
        BOOST_CHECK(blocks(Reg("London", bob), free, rec));
        BOOST_CHECK(blocks(Reg("london", bob, FEE + 1), free, rec));
        BOOST_CHECK(blocks(Upd("london", alice, alice, FEE), free, rec)); // pays the fee: a registration like any other
        BOOST_CHECK(blocks(Adm("london", bob), free, rec));

        BOOST_CHECK(!blocks(Reg("london", bob, 0), free, rec));
        BOOST_CHECK(!blocks(Reg("london", bob, FEE - 1), free, rec));
        BOOST_CHECK(!blocks(MakeRaw(NameScript("london"), bob, {FEE / 2, FEE / 2}, {P2PKH(funder)}), free, rec));
        const CScript elsewhere = P2PKH(carol);
        BOOST_CHECK(!blocks(MakeRaw(NameScript("london"), bob, {FEE}, {P2PKH(funder)}, 2, 31, &elsewhere), free, rec));
        BOOST_CHECK(!blocks(Upd("london", alice, alice), free, rec));
        BOOST_CHECK(!blocks(MakeRaw(CScript(), bob, {FEE}, {P2PKH(funder)}), free, rec));
    }
    // Before activation nothing takes effect.
    BOOST_CHECK(!blocks(Reg("london", bob), ACTIVATION - 1, std::nullopt));
    BOOST_CHECK(blocks(Reg("london", bob), ACTIVATION, std::nullopt));
}

BOOST_AUTO_TEST_CASE(waiting_transaction_admin_override)
{
    const int h = 500;
    const NameRecord rec = Owned("london", alice, h);
    const auto blocks = [&](const RoomTx& t) {
        return ChangesOutcome(TxKind::ADMIN, *t.tx, t.spent, h + 1, p, rec);
    };
    // An override applies in every state, so only another override can undo it.
    BOOST_CHECK(blocks(Adm("london", bob)));
    BOOST_CHECK(!blocks(Reg("london", bob)));
    BOOST_CHECK(!blocks(Reg("london", bob, 0)));
    BOOST_CHECK(!blocks(Upd("london", alice, bob)));
    BOOST_CHECK(!blocks(Upd("london", alice, alice, FEE)));
}

// ---------------------------------------------------------------------------
// Rewind: connect then disconnect; records equal the snapshot byte for byte
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(rewind_every_state)
{
    const int h0 = 150;
    const int E = h0 + LEASE; // London's first expiry

    // Blocks cover: register, duplicate, renewal in window, transfer, flags,
    // grace, free, re-registration, admin override in owned and free states.
    std::vector<std::pair<int, TestBlock>> chain;
    chain.emplace_back(h0, TestBlock(Coinbase(), {Reg("London", alice), Reg("Paris", bob), Reg("LONDON", carol)}));
    chain.emplace_back(h0 + 1, TestBlock(Coinbase(), {Upd("London", alice, alice, 0, SMSG_ROOM_OPEN, 7)}));
    chain.emplace_back(E - 1, TestBlock(Coinbase(), {Upd("London", alice, alice, FEE), Adm("Paris", carol)}));
    chain.emplace_back(E, TestBlock(Coinbase(), {Upd("London", alice, bob), Reg("Berlin", alice)}));
    chain.emplace_back(h0 + 2 * LEASE + GRACE, TestBlock(Coinbase(), {Reg("london", carol), Reg("Berlin", bob)}));
    chain.emplace_back(h0 + 2 * LEASE + GRACE + 1, TestBlock(Coinbase(), {Adm("London", alice), Upd("Berlin", bob, alice, FEE)}));

    NameMap names;
    std::vector<std::vector<uint8_t>> snapshots;
    std::vector<std::vector<uint8_t>> undo_bytes;
    for (const auto& [h, b] : chain) {
        snapshots.push_back(Serialise(names));
        BlockUndo undo;
        ConnectBlock(b.vtx, b.spent, h, p, names, undo);
        CDataStream ss(SER_DISK, PROTOCOL_VERSION);
        ss << undo;
        undo_bytes.emplace_back(ss.begin(), ss.end());
    }

    // The chain must actually have changed state at every step
    for (size_t i = 1; i < snapshots.size(); ++i) {
        BOOST_CHECK(snapshots[i] != snapshots[i - 1]);
    }
    BOOST_CHECK(Serialise(names) != snapshots.back());
    BOOST_CHECK(names.count("london") && names["london"].owner_pubkey == Pub(alice));

    // Disconnect in reverse using undo data read back from its serialised form
    for (size_t i = chain.size(); i-- > 0;) {
        CDataStream ss(undo_bytes[i], SER_DISK, PROTOCOL_VERSION);
        BlockUndo undo;
        ss >> undo;
        BOOST_CHECK(ss.empty());
        DisconnectBlock(undo, names);
        BOOST_CHECK(Serialise(names) == snapshots[i]);
    }
    BOOST_CHECK(names.empty());
}

BOOST_AUTO_TEST_CASE(rewind_then_reconnect_is_deterministic)
{
    const TestBlock b1(Coinbase(), {Reg("London", alice), Reg("Paris", bob)});
    const TestBlock b2(Coinbase(), {Upd("London", alice, carol, FEE), Reg("Paris", carol)});
    const int h1 = 150, h2 = 150 + LEASE - 1;

    NameMap a;
    BlockUndo u1, u2;
    ConnectBlock(b1.vtx, b1.spent, h1, p, a, u1);
    ConnectBlock(b2.vtx, b2.spent, h2, p, a, u2);
    const std::vector<uint8_t> after = Serialise(a);

    DisconnectBlock(u2, a);
    BlockUndo u2b;
    ConnectBlock(b2.vtx, b2.spent, h2, p, a, u2b);
    BOOST_CHECK(Serialise(a) == after);

    // A second, independent map that sees the same blocks agrees byte for byte
    NameMap b;
    BlockUndo v1, v2;
    ConnectBlock(b1.vtx, b1.spent, h1, p, b, v1);
    ConnectBlock(b2.vtx, b2.spent, h2, p, b, v2);
    BOOST_CHECK(Serialise(b) == after);
}

// Sync guard for name transactions (spec §9.1): each condition alone, the
// boundaries, the order, and the name index height injected.
BOOST_AUTO_TEST_CASE(sync_guard)
{
    using roomnames::CheckSync;
    using roomnames::SyncRefusal;
    using roomnames::SyncState;

    SyncState in_sync;
    in_sync.tip_height = 1000;
    in_sync.best_header_height = 1000;
    in_sync.peers = 1;
    in_sync.index_height = 1000;
    in_sync.index_block_is_tip = true;
    std::string msg = "stale";
    BOOST_CHECK(CheckSync(in_sync, msg) == SyncRefusal::NONE);
    BOOST_CHECK(msg.empty());

    // Initial block download.
    SyncState s = in_sync;
    s.initial_block_download = true;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INITIAL_BLOCK_DOWNLOAD);
    BOOST_CHECK(msg.find("still downloading blocks") != std::string::npos);

    // No chain tip.
    s = in_sync;
    s.tip_height = -1;
    s.index_height = -1;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NO_TIP);

    // A header with more work than the tip; a higher header without more work is not.
    s = in_sync;
    s.best_header_height = 1001;
    s.best_header_more_work = true;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::HEADERS_AHEAD);
    BOOST_CHECK_EQUAL(msg, "Omega Core knows block headers up to height 1001 but its chain tip is at 1000; "
                           "names it shows as free may be taken. Try again once it is in sync.");
    s.best_header_more_work = false;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NONE);

    // Name index below the tip (injected heights), by one block and with nothing applied.
    s = in_sync;
    s.index_height = 999;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    BOOST_CHECK_EQUAL(msg, "The room name index is at height 999, below the chain tip at 1000; try again shortly.");
    s.index_height = -1;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    BOOST_CHECK(msg.find("at height -1, below the chain tip at 1000") != std::string::npos);
    // Above the tip: a reorganisation the index has not processed yet.
    s.index_height = 1001;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    BOOST_CHECK(msg.find("above the chain tip") != std::string::npos);
    // Same height, another block: a same-height swap the index has not processed.
    s = in_sync;
    s.index_block_is_tip = false;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    BOOST_CHECK(msg.find("at height 1000 on a different block from the chain tip") != std::string::npos);
    // Genesis only: tip 0 with the index at 0 is in sync.
    s = in_sync;
    s.tip_height = s.best_header_height = s.index_height = 0;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NONE);

    // No peers; one peer is enough.
    s = in_sync;
    s.peers = 0;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NO_PEERS);
    BOOST_CHECK(msg.find("has no peers") != std::string::npos);
    s.peers = 1;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NONE);

    // Order: each refusal hides the ones after it.
    s = in_sync;
    s.initial_block_download = true;
    s.best_header_more_work = true;
    s.best_header_height = 2000;
    s.index_height = 10;
    s.peers = 0;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INITIAL_BLOCK_DOWNLOAD);
    s.initial_block_download = false;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::HEADERS_AHEAD);
    s.best_header_more_work = false;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    s.index_height = s.tip_height;
    s.index_block_is_tip = false;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::INDEX_NOT_AT_TIP);
    s.index_block_is_tip = true;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NO_PEERS);
    s.peers = 8;
    BOOST_CHECK(CheckSync(s, msg) == SyncRefusal::NONE);
    BOOST_CHECK(msg.empty());
}

BOOST_AUTO_TEST_SUITE_END()
