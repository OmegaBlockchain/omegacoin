// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Kill switch hardening: RPC dispatch with named parameters, destructive
// SMSG modes, the SMSG handshake across a kill, sporkupdate errors, and spork
// message edge cases.

#include <killswitch.h>

#include <banman.h>
#include <chainparams.h>
#include <chainparamsbase.h>
#include <context.h>
#include <key.h>
#include <key_io.h>
#include <net.h>
#include <net_processing.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <rpc/server.h>
#include <smsg/smessage.h>
#include <spork.h>
#include <streams.h>
#include <univalue.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/system.h>
#include <util/time.h>

#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <string>

using namespace killswitch;

namespace {

bool ApplyArgs(const std::vector<std::string>& args, std::string& error)
{
    ArgsManager am;
    AddOptions(am);
    std::vector<const char*> argv{"test"};
    for (const auto& a : args) argv.push_back(a.c_str());
    if (!am.ParseParameters(argv.size(), argv.data(), error)) return false;
    return InitFromArgs(am, error);
}

//! Locale-independent decimal parse for the digit-shift cases.
int64_t ToInt64(const std::string& str)
{
    int64_t value{0};
    BOOST_REQUIRE_MESSAGE(ParseInt64(str, &value), str);
    return value;
}

struct KillSwitchReset {
    KillSwitchReset() { ResetForTesting(); }
    ~KillSwitchReset() { SetMockTime(0); ResetForTesting(); }
};

//! True when CheckRpc refuses method with params.
bool Refused(const std::string& method, const UniValue& params)
{
    try {
        CheckRpc(method, params);
    } catch (const UniValue& e) {
        return find_value(e, "code").get_int() == RPC_MISC_ERROR;
    }
    return false;
}

//! Three-key regtest spork set-up (message-signed network, two keys needed), as SporkFixture in killswitch_tests.cpp.
struct HardeningSporkFixture : public TestingSetup {
    CKey keyA, keyB, keyC;
    std::unique_ptr<CConnman> connman;
    std::unique_ptr<BanMan> banman;
    std::unique_ptr<PeerLogicValidation> peer_logic;
    std::unique_ptr<CNode> node;

    HardeningSporkFixture() : TestingSetup(CBaseChainParams::REGTEST)
    {
        ResetForTesting();
        keyA.MakeNewKey(true);
        keyB.MakeNewKey(true);
        keyC.MakeNewKey(true);
        BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyA.GetPubKey()))));
        BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyB.GetPubKey()))));
        BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyC.GetPubKey()))));
        BOOST_REQUIRE(sporkManager->SetMinSporkKeys(2));
        connman = std::make_unique<CConnman>(0x1337, 0x1337);
        banman = std::make_unique<BanMan>(GetDataDir() / "banlist.dat", nullptr, DEFAULT_MISBEHAVING_BANTIME);
        peer_logic = std::make_unique<PeerLogicValidation>(*connman, banman.get(), *m_node.scheduler, *m_node.chainman, *m_node.mempool, m_node.llmq_ctx);
        CAddress addr(CService(CNetAddr(), 0), NODE_NONE);
        node = std::make_unique<CNode>(0, NODE_NETWORK, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), "", true);
        node->SetSendVersion(PROTOCOL_VERSION);
        peer_logic->InitializeNode(node.get());
        node->nVersion = PROTOCOL_VERSION;
        node->fSuccessfullyConnected = true;
    }

    ~HardeningSporkFixture()
    {
        bool dummy;
        peer_logic->FinalizeNode(node->GetId(), dummy);
        SetMockTime(0);
        sporkManager->Clear();
        ResetForTesting();
    }

    //! Delivers a P2P message with an empty payload through net_processing.
    void Deliver(const std::string& msg_type)
    {
        CDataStream ds(SER_NETWORK, PROTOCOL_VERSION);
        peer_logic->ProcessMessage(*node, msg_type, ds, GetTimeMillis(), Params(), std::atomic<bool>{false});
    }

    void Process(const CSporkMessage& spork)
    {
        CDataStream ds(SER_NETWORK, PROTOCOL_VERSION);
        ds << spork;
        sporkManager->ProcessSpork(*node, *connman, ds);
    }

    int Misbehavior()
    {
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(node->GetId(), stats));
        return stats.nMisbehavior;
    }

    //! The same signature bytes on another (id, value, time) tuple.
    static CSporkMessage WithSignature(int32_t id, int64_t value, int64_t time_signed, const CSporkMessage& signed_msg)
    {
        CDataStream ds(SER_NETWORK, PROTOCOL_VERSION);
        ds << id << value << time_signed << signed_msg.GetSignature();
        CSporkMessage m;
        ds >> m;
        return m;
    }
};

//! Set by the stand-in handlers: the kill check did not refuse.
bool g_handler_ran{false};

//! A table holding stand-ins with the real argument names of the SMSG RPCs.
struct StandInTable {
    CoreContext context{std::nullopt};
    CRPCTable table;
    std::vector<std::unique_ptr<CRPCCommand>> cmds;
    StandInTable()
    {
        if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
        Add("smsg", {"msgid", "options"});
        Add("smsginbox", {"mode", "filter"});
        Add("smsgoutbox", {"mode", "filter"});
    }
    void Add(const std::string& name, std::vector<std::string> args)
    {
        auto ran = [](const JSONRPCRequest&, UniValue& result, bool) {
            g_handler_ran = true;
            result = NullUniValue;
            return true;
        };
        cmds.push_back(std::make_unique<CRPCCommand>("test", name, ran, std::move(args), /*unique_id=*/0));
        table.appendCommand(name, cmds.back().get());
    }
    //! True when the handler ran (nothing refused the call).
    bool Ran(const std::string& method, const UniValue& params)
    {
        Refused(method, params);
        return g_handler_ran;
    }
    //! True when the dispatcher refuses the call before the handler runs.
    bool Refused(const std::string& method, const UniValue& params)
    {
        JSONRPCRequest req(context);
        req.strMethod = method;
        req.params = params;
        g_handler_ran = false;
        try {
            table.execute(req);
        } catch (const UniValue& e) {
            return find_value(e, "code").get_int() == RPC_MISC_ERROR && !g_handler_ran;
        }
        return false;
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(killswitch_hardening_tests, BasicTestingSetup)

// SMSG_LOCAL.destructive covers smsg's "delete" option whatever the parameter
// form. Named parameters reach the dispatcher as an object; the check must see
// them as the handler does, after they become positional.
BOOST_AUTO_TEST_CASE(smsg_delete_refused_positional_and_named)
{
    KillSwitchReset reset;
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=SMSG_LOCAL.destructive"}, error));
    BOOST_REQUIRE(!IsKilled(bit::SMSG_LOCAL_READ));
    StandInTable t;

    UniValue del(UniValue::VOBJ);
    del.pushKV("delete", true);
    UniValue keep(UniValue::VOBJ);
    keep.pushKV("delete", false);

    UniValue positional(UniValue::VARR);
    positional.push_back(std::string(56, 'a'));
    positional.push_back(del);
    BOOST_CHECK(Refused("smsg", positional));
    BOOST_CHECK(t.Refused("smsg", positional));

    // Named parameters with an options object, as a JSON-RPC client can send.
    UniValue named(UniValue::VOBJ);
    named.pushKV("msgid", std::string(56, 'a'));
    named.pushKV("options", del);
    BOOST_CHECK(t.Refused("smsg", named));

    // A repeated name: the named-to-positional conversion keeps the last value.
    UniValue repeated(UniValue::VOBJ);
    repeated.pushKV("msgid", std::string(56, 'a'));
    repeated.__pushKV("options", keep);
    repeated.__pushKV("options", del);
    BOOST_CHECK(t.Refused("smsg", repeated));

    // Reading one message stays available, in both forms.
    UniValue read_named(UniValue::VOBJ);
    read_named.pushKV("msgid", std::string(56, 'a'));
    read_named.pushKV("options", keep);
    BOOST_CHECK(t.Ran("smsg", read_named));
    UniValue read_positional(UniValue::VARR);
    read_positional.push_back(std::string(56, 'a'));
    BOOST_CHECK(t.Ran("smsg", read_positional));
}

// smsginbox and smsgoutbox delete every stored message in "clear" mode: that
// mode needs SMSG_LOCAL.destructive, the listing modes only SMSG_LOCAL.read.
BOOST_AUTO_TEST_CASE(smsg_box_clear_refused_by_destructive)
{
    KillSwitchReset reset;
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=SMSG_LOCAL.destructive"}, error));
    StandInTable t;

    UniValue none(UniValue::VARR);
    BOOST_CHECK(Refused("smsgpurge", none));
    BOOST_CHECK(Refused("smsgclearbuckets", none));

    for (const char* method : {"smsginbox", "smsgoutbox"}) {
        UniValue clear(UniValue::VARR);
        clear.push_back("clear");
        BOOST_CHECK_MESSAGE(Refused(method, clear), method);
        BOOST_CHECK_MESSAGE(t.Refused(method, clear), method);
        UniValue clear_named(UniValue::VOBJ);
        clear_named.pushKV("mode", "clear");
        BOOST_CHECK_MESSAGE(t.Refused(method, clear_named), method);

        for (const char* mode : {"all", "unread"}) {
            UniValue list(UniValue::VARR);
            list.push_back(std::string(mode));
            BOOST_CHECK_MESSAGE(t.Ran(method, list), method);
            UniValue list_named(UniValue::VOBJ);
            list_named.pushKV("mode", std::string(mode));
            BOOST_CHECK_MESSAGE(t.Ran(method, list_named), method);
        }
        BOOST_CHECK_MESSAGE(t.Ran(method, none), method);
        // Only the exact mode deletes (the handlers compare with "clear").
        UniValue upper(UniValue::VARR);
        upper.push_back("CLEAR");
        BOOST_CHECK_MESSAGE(!Refused(method, upper), method);
    }
}

// Nothing killed: the destructive modes run.
BOOST_AUTO_TEST_CASE(smsg_destructive_allowed_when_not_killed)
{
    KillSwitchReset reset;
    StandInTable t;
    UniValue clear(UniValue::VARR);
    clear.push_back("clear");
    BOOST_CHECK(t.Ran("smsginbox", clear));
    UniValue del(UniValue::VOBJ);
    del.pushKV("delete", true);
    UniValue named(UniValue::VOBJ);
    named.pushKV("msgid", std::string(56, 'a'));
    named.pushKV("options", del);
    BOOST_CHECK(t.Ran("smsg", named));
}

// protx is the other argument-dependent RPC kill. Its table entry has no
// argument names, so a named call is refused by the named-argument conversion
// before the handler runs; positional write sub-commands are refused here.
BOOST_AUTO_TEST_CASE(protx_write_subcommands_refused)
{
    KillSwitchReset reset;
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=WALLET_RPC.protx"}, error));
    for (const char* sub : {"register", "register_fund", "register_prepare", "register_submit", "register_hpmn",
                            "register_fund_hpmn", "register_prepare_hpmn", "update_service", "update_registrar",
                            "update_service_hpmn", "revoke"}) {
        UniValue p(UniValue::VARR);
        p.push_back(std::string(sub));
        BOOST_CHECK_MESSAGE(Refused("protx", p), sub);
    }
    for (const char* sub : {"list", "info", "diff"}) {
        UniValue p(UniValue::VARR);
        p.push_back(std::string(sub));
        BOOST_CHECK_MESSAGE(!Refused("protx", p), sub);
    }
}

// Cases below run on HardeningSporkFixture (regtest chain, three spork keys).

// Message-signed networks (regtest, devnet):
// The undelimited string "id value time" lets one signature cover several
// tuples. Shows the ambiguity is real for kill values and that every variant a
// third party can build is inert: moving time digits into the value leaves a
// pre-2002 signing time (already expired, and older than any stored message),
// moving value digits into the time makes it far-future (dropped), and the
// veto variant names keys that do not exist (invalid, fail-open).
BOOST_FIXTURE_TEST_CASE(message_scheme_ambiguity_is_inert, HardeningSporkFixture)
{
    BOOST_REQUIRE(!CSporkMessage::IsHashSigned()); // regtest
    const int64_t now = 1800000000;
    SetMockTime(now);
    const CKeyID idA = keyA.GetPubKey().GetID();

    // A real kill: MEMPOOL_SCRIPT.big_tx for 24 h.
    const int64_t value = *EncodeValue(uint64_t{1} << bit::MEMPOOL_BIG_TX.index, 24);
    CSporkMessage real(SPORK_OMEGA_KILL_MEMPOOL_SCRIPT, value, now);
    BOOST_REQUIRE(real.Sign(keyA));
    const std::string text = real.GetSignedMessage();

    // (id, value * 10 + d, time without its first digit): same string, same signature.
    const std::string time_str = ToString(now);
    const int64_t value_alt = value * 10 + (time_str[0] - '0');
    const int64_t time_alt = ToInt64(time_str.substr(1));
    CSporkMessage alt = WithSignature(SPORK_OMEGA_KILL_MEMPOOL_SCRIPT, value_alt, time_alt, real);
    BOOST_CHECK_EQUAL(alt.GetSignedMessage(), text);
    BOOST_REQUIRE(alt.GetSignerKeyID());
    BOOST_CHECK(*alt.GetSignerKeyID() == idA); // the ambiguity is real

    // Inert on a fresh node: stored (signed by an active key) but never live.
    Process(alt);
    BOOST_CHECK(!IsKilled(bit::MEMPOOL_BIG_TX));
    for (uint8_t i = 0; i < MASK_BITS; ++i) BOOST_CHECK(!IsKilled(Bit{Group::MEMPOOL_SCRIPT, i}));
    // The real message still replaces it (newer).
    Process(real);
    BOOST_CHECK(IsKilled(bit::MEMPOOL_BIG_TX));
    // After the real message, the variant is older than the stored one: dropped.
    Process(alt);
    BOOST_CHECK(IsKilled(bit::MEMPOOL_BIG_TX));

    // (id, value without its last digit, last digit + time): far future, dropped, no ban.
    const std::string value_str = ToString(value);
    const int64_t value_short = ToInt64(value_str.substr(0, value_str.size() - 1));
    const std::string time_long_str = value_str.substr(value_str.size() - 1) + time_str;
    BOOST_REQUIRE(time_long_str.size() <= 18);
    const int64_t time_long = ToInt64(time_long_str);
    CSporkMessage far_future = WithSignature(SPORK_OMEGA_KILL_MEMPOOL_SCRIPT, value_short, time_long, real);
    BOOST_CHECK_EQUAL(far_future.GetSignedMessage(), text);
    BOOST_CHECK(*far_future.GetSignerKeyID() == idA);
    Process(far_future);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(IsKilled(bit::MEMPOOL_BIG_TX)); // unchanged: the real message stays

    // Veto: (10199, 4 = key 2, now) and (10199, 41, time without first digit).
    CSporkMessage veto(SPORK_OMEGA_KILL_VETO, 4, now + 1);
    BOOST_REQUIRE(veto.Sign(keyA));
    CSporkMessage veto_alt = WithSignature(SPORK_OMEGA_KILL_VETO, 4 * 10 + (time_str[0] - '0'),
                                           ToInt64(ToString(now + 1).substr(1)), veto);
    BOOST_CHECK(*veto_alt.GetSignerKeyID() == idA);
    BOOST_CHECK(!DecodeVeto(veto_alt.nValue, 3, 0)); // names keys 3 and 5: invalid
    Process(veto_alt);
    const UniValue ks = ToJson();
    for (const auto& k : ks["keys"].getValues()) BOOST_CHECK(!k["vetoed"].get_bool());

    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

// A release signed on a machine whose clock is one hour slow would be signed
// at stored + 1 s, 3601 s ahead of that clock: it is refused with a reason (the
// engagement stays) and succeeds once the clock is right. A kill signed by a
// key whose clock is three hours fast is dropped by peers without a ban.
BOOST_FIXTURE_TEST_CASE(release_with_skewed_signer_clock, HardeningSporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    std::string err;
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::TROLLBOX_SEND.index, 24);
    BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, err));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));

    // Signer clock one hour slow, stored engagement present: lift signed at stored + 1 s,
    // but that is 3601 s ahead of this clock, so it is refused (operator sees it).
    SetMockTime(now - 3600);
    const auto lift_slow = sporkManager->SignSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, err);
    BOOST_CHECK(!lift_slow);
    BOOST_CHECK(err.find("ahead") != std::string::npos);
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND)); // engagement unchanged

    // Clock right again: lift accepted, strictly newer.
    SetMockTime(now);
    const auto lift = sporkManager->SignSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, err);
    BOOST_REQUIRE(lift);
    BOOST_CHECK_GT(lift->nTimeSigned, now - 1);
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));

    // Signer clock three hours fast: its kill is signed 3 h ahead of peers;
    // a peer (fresh process state here) drops it without a ban.
    CSporkMessage fast(SPORK_OMEGA_KILL_TROLLBOX, kill, now + 3 * 3600);
    BOOST_REQUIRE(fast.Sign(keyB));
    Process(fast);
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

// SMSG_NET.all drops every smsg* message, but the SMSG handshake is sent once
// per connection. A peer's smsgPing dropped during the kill is answered after
// the lift (lastSeen -1: SendData then sends smsgPing and smsgPong, as after
// IBD); our smsgPing whose smsgPong was dropped is sent again (lastSeen 0).
BOOST_FIXTURE_TEST_CASE(smsg_handshake_remembered_across_kill, HardeningSporkFixture)
{
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=SMSG_NET.all"}, error));
    BOOST_REQUIRE(IsKilled(bit::SMSG_NET_ALL));
    auto& d = node->smsgData;
    auto state = [&](int64_t last_seen, bool enabled) {
        LOCK(d.cs_smsg_net);
        d.lastSeen = last_seen;
        d.fEnabled = enabled;
    };
    auto last_seen = [&] { LOCK(d.cs_smsg_net); return d.lastSeen; };

    // Peer's first contact while killed: we sent nothing yet, or our ping already went out.
    for (const int64_t before : {int64_t{0}, int64_t{1800000000}}) {
        state(before, false);
        Deliver("smsgPing");
        BOOST_CHECK_EQUAL(last_seen(), -1);
    }
    // Ping after a completed handshake on our side: the peer still needs our pong.
    state(1800000000, true);
    Deliver("smsgPing");
    BOOST_CHECK_EQUAL(last_seen(), -1);

    // Our ping went out, its pong is dropped: send the ping again after the lift.
    state(1800000000, false);
    Deliver("smsgPong");
    BOOST_CHECK_EQUAL(last_seen(), 0);
    // A pong never undoes a pending answer, and is ignored once enabled.
    state(-1, false);
    Deliver("smsgPong");
    BOOST_CHECK_EQUAL(last_seen(), -1);
    state(1800000000, true);
    Deliver("smsgPong");
    BOOST_CHECK_EQUAL(last_seen(), 1800000000);

    // Other smsg messages leave the handshake alone.
    state(1800000000, false);
    for (const char* other : {"smsgInv", "smsgShow", "smsgMsg", "smsgDisabled"}) {
        Deliver(other);
        BOOST_CHECK_EQUAL(last_seen(), 1800000000);
    }

    // Peers below the SMSG protocol version are not answered (as without a kill).
    node->nVersion = smsg::MIN_SMSG_PROTO_VERSION - 1;
    state(0, false);
    Deliver("smsgPing");
    BOOST_CHECK_EQUAL(last_seen(), 0);
    node->nVersion = PROTOCOL_VERSION;

    // Not killed: the message goes to the SMSG module as before (nothing marked here).
    ResetForTesting();
    BOOST_REQUIRE(!IsKilled(bit::SMSG_NET_ALL));
    state(1800000000, false);
    Deliver("smsgPong");
    BOOST_CHECK_EQUAL(last_seen(), 1800000000);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

// sporkupdate reports why UpdateSpork refused, rather than returning null.
BOOST_FIXTURE_TEST_CASE(update_spork_reports_refusal, HardeningSporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::TROLLBOX_SEND.index, 1);

    // No signing key.
    std::string error;
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, *connman, &error));
    BOOST_CHECK(error.find("-sporkkey") != std::string::npos);
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, *connman)); // no error wanted

    // Own stored message 10 min ahead: signing after it is refused, with the reason.
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    CSporkMessage ahead(SPORK_OMEGA_KILL_ANCHOR, *EncodeValue(1, 1), now + MAX_FUTURE_SIGNED_SECONDS);
    BOOST_REQUIRE(ahead.Sign(keyA));
    Process(ahead);
    BOOST_REQUIRE(IsKilled(bit::ANCHOR_QUEUE));
    error.clear();
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_ANCHOR, 0, *connman, &error));
    BOOST_CHECK(error.find("ahead") != std::string::npos);
    BOOST_CHECK(IsKilled(bit::ANCHOR_QUEUE));

    // Success leaves the error untouched.
    error = "unchanged";
    BOOST_CHECK(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, *connman, &error));
    BOOST_CHECK_EQUAL(error, "unchanged");
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
}

// LastLift: set when a bit of the group stops being killed (lift or
// expiry), never on engagement, and only for that group. SMSG re-announces its
// buckets after it, so messages dropped by a receive kill still arrive.
BOOST_FIXTURE_TEST_CASE(lift_time_recorded_per_group, HardeningSporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    std::string err;
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, 0);

    const int64_t kill = *EncodeValue(uint64_t{1} << bit::SMSG_NET_INV.index, 1);
    BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_SMSG_NET, kill, err));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_INV));
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, 0); // engagement is not a lift

    SetMockTime(now + 5);
    BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_SMSG_NET, 0, err));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_INV));
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, now + 5);
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).time, 0);
    BOOST_CHECK_EQUAL(LastLift(Group::TROLLBOX).time, 0);
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).seq, 1U);
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).seq, 0U);

    // Expiry is a lift too, recorded when the expired kill is first noticed.
    SetMockTime(now + 70);
    const int64_t topic = *EncodeValue(uint64_t{1} << bit::ROOMS_RECV_TOPIC.index, 1);
    BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_ROOMS, topic, err));
    BOOST_CHECK(IsKilled(bit::ROOMS_RECV_TOPIC));
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).time, 0);
    SetMockTime(now + 70 + 3600 + 10);
    BOOST_CHECK(!IsKilled(bit::ROOMS_RECV_TOPIC));
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).time, now + 70 + 3600 + 10);
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, now + 5); // other groups untouched

    // A refresh that changes nothing records nothing.
    SetMockTime(now + 9000);
    Refresh();
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).seq, 1U);
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).seq, 1U);
    BOOST_CHECK_EQUAL(LastLift(Group::ROOMS).time, now + 70 + 3600 + 10);
    BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, now + 5);
}

// A node that keeps the bit live (-killswitchignore, -killswitch=0) still
// records the network's lift: its peers dropped what it announced and sent.
BOOST_FIXTURE_TEST_CASE(lift_time_recorded_when_ignored_here, HardeningSporkFixture)
{
    for (const std::string& arg : {"-killswitchignore=SMSG_NET.inv", "-killswitch=0"}) {
        ResetForTesting();
        sporkManager->Clear();
        std::string err;
        BOOST_REQUIRE_MESSAGE(ApplyArgs({arg}, err), err);
        const int64_t now = 1800000000 + (arg == "-killswitch=0" ? 10000 : 0);
        SetMockTime(now);
        BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
        const int64_t kill = *EncodeValue(uint64_t{1} << bit::SMSG_NET_INV.index, 1);
        BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_SMSG_NET, kill, err));
        BOOST_CHECK(!IsKilled(bit::SMSG_NET_INV));
        BOOST_CHECK_EQUAL(LastLift(Group::SMSG_NET).time, 0);
        SetMockTime(now + 5);
        BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_SMSG_NET, 0, err));
        BOOST_CHECK_MESSAGE(LastLift(Group::SMSG_NET).time == now + 5, arg);

        // Expiry while live here: the 30 s scheduler task (RefreshIfExpired)
        // must still notice it, though no local mask holds the bit.
        SetMockTime(now + 10);
        BOOST_REQUIRE(sporkManager->SignSpork(SPORK_OMEGA_KILL_SMSG_NET, kill, err));
        BOOST_CHECK(!IsKilled(bit::SMSG_NET_INV));
        const uint64_t seq = LastLift(Group::SMSG_NET).seq;
        SetMockTime(now + 10 + 3600 + 30);
        RefreshIfExpired();
        BOOST_CHECK_MESSAGE(LastLift(Group::SMSG_NET).seq == seq + 1, arg);
        BOOST_CHECK_MESSAGE(LastLift(Group::SMSG_NET).time == now + 10 + 3600 + 30, arg);
        RefreshIfExpired(); // nothing left to expire: no second lift, no refresh loop
        BOOST_CHECK_MESSAGE(LastLift(Group::SMSG_NET).seq == seq + 1, arg);
    }
}

// The SMSG side: one full re-announcement 1 minute after a lift and one after
// 10 minutes, per lift, robust to clock steps.
BOOST_AUTO_TEST_CASE(smsg_lift_reannounce_rounds)
{
    using smsg::TakeLiftReannounce;
    using smsg::SMSG_LIFT_REANNOUNCE_EARLY;
    using smsg::SMSG_LIFT_REANNOUNCE_LATE;
    const int64_t lift = 1800000000;
    SecMsgNode n;
    BOOST_CHECK(!TakeLiftReannounce(n, 0, 0, lift + 100000)); // no lift yet
    BOOST_CHECK(!TakeLiftReannounce(n, 1, lift, lift));
    BOOST_CHECK(!TakeLiftReannounce(n, 1, lift, lift + SMSG_LIFT_REANNOUNCE_EARLY - 1));
    BOOST_CHECK(TakeLiftReannounce(n, 1, lift, lift + SMSG_LIFT_REANNOUNCE_EARLY));
    BOOST_CHECK(!TakeLiftReannounce(n, 1, lift, lift + SMSG_LIFT_REANNOUNCE_EARLY + 1)); // once per round
    BOOST_CHECK(!TakeLiftReannounce(n, 1, lift, lift + SMSG_LIFT_REANNOUNCE_LATE - 1));
    BOOST_CHECK(TakeLiftReannounce(n, 1, lift, lift + SMSG_LIFT_REANNOUNCE_LATE));
    BOOST_CHECK(!TakeLiftReannounce(n, 1, lift, lift + 100000)); // done for this lift

    // A new lift restarts the rounds; a first call after both delays sends once.
    BOOST_CHECK(TakeLiftReannounce(n, 2, lift + 200000, lift + 200000 + SMSG_LIFT_REANNOUNCE_LATE + 5));
    BOOST_CHECK(!TakeLiftReannounce(n, 2, lift + 200000, lift + 200000 + SMSG_LIFT_REANNOUNCE_LATE + 6));

    // Lift time ahead of the clock (clock stepped back): counted from now.
    SecMsgNode m;
    const int64_t now = lift - 7200;
    BOOST_CHECK(!TakeLiftReannounce(m, 1, lift, now));
    BOOST_CHECK(TakeLiftReannounce(m, 1, lift, now + SMSG_LIFT_REANNOUNCE_EARLY));
    BOOST_CHECK(TakeLiftReannounce(m, 1, lift, now + SMSG_LIFT_REANNOUNCE_LATE));

    // A later lift stamped earlier than the previous one (clock stepped back
    // between lifts) is still a new lift.
    SecMsgNode k;
    BOOST_CHECK(TakeLiftReannounce(k, 1, lift, lift + SMSG_LIFT_REANNOUNCE_LATE));
    BOOST_CHECK(TakeLiftReannounce(k, 2, lift - 5000, lift - 5000 + SMSG_LIFT_REANNOUNCE_EARLY));
}

namespace {
std::string OverrideWarning(const std::vector<std::string>& args, const std::string& network)
{
    ArgsManager am;
    am.AddArg("-sporkaddr=<dashaddress>", "", ArgsManager::ALLOW_ANY, OptionsCategory::DEBUG_TEST);
    am.AddArg("-minsporkkeys=<n>", "", ArgsManager::ALLOW_ANY, OptionsCategory::DEBUG_TEST);
    std::vector<const char*> argv{"test"};
    for (const auto& a : args) argv.push_back(a.c_str());
    std::string error;
    BOOST_REQUIRE_MESSAGE(am.ParseParameters(argv.size(), argv.data(), error), error);
    return SporkOverrideWarning(am, network);
}
} // namespace

// -sporkaddr / -minsporkkeys replace the mainnet spork keys and threshold (and
// so the kill switch's two-key freeze and veto): startup warns, never refuses.
BOOST_AUTO_TEST_CASE(spork_override_warns_on_mainnet_only)
{
    const std::vector<std::string> others{CBaseChainParams::TESTNET, CBaseChainParams::REGTEST, CBaseChainParams::DEVNET};
    for (const auto& net : others) {
        BOOST_CHECK(OverrideWarning({"-sporkaddr=yAny", "-minsporkkeys=1"}, net).empty());
    }
    BOOST_CHECK(OverrideWarning({}, CBaseChainParams::MAIN).empty());

    const std::string addr = OverrideWarning({"-sporkaddr=XAny"}, CBaseChainParams::MAIN);
    BOOST_CHECK(addr.find("-sporkaddr set on mainnet") == 0);
    BOOST_CHECK(addr.find("-minsporkkeys") == std::string::npos);
    BOOST_CHECK(addr.find("Remove it ") != std::string::npos);

    const std::string keys = OverrideWarning({"-minsporkkeys=2"}, CBaseChainParams::MAIN); // even the default
    BOOST_CHECK(keys.find("-minsporkkeys set on mainnet") == 0);

    const std::string both = OverrideWarning({"-minsporkkeys=1", "-sporkaddr=XAny", "-sporkaddr=XOther"}, CBaseChainParams::MAIN);
    BOOST_CHECK(both.find("-sporkaddr and -minsporkkeys set on mainnet") == 0);
    BOOST_CHECK(both.find("Remove them ") != std::string::npos);

    // Negated is still set: it clears the built-in list, so warn too (startup
    // then also fails at -minsporkkeys, after the warning).
    BOOST_CHECK(!OverrideWarning({"-nosporkaddr"}, CBaseChainParams::MAIN).empty());
    // Empty network name (not main) and an unknown one: no warning.
    BOOST_CHECK(OverrideWarning({"-sporkaddr=XAny"}, "").empty());
}

BOOST_AUTO_TEST_SUITE_END()
