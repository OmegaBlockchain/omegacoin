// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#if defined(HAVE_CONFIG_H)
#include <config/bitcoin-config.h>
#endif

#include <killswitch.h>

#include <banman.h>
#include <clientversion.h>
#include <chainparams.h>
#include <consensus/validation.h>
#include <governance/classes.h>
#include <governance/governance.h>
#include <hash.h>
#include <key.h>
#include <key_io.h>
#include <masternode/payments.h>
#include <masternode/sync.h>
#include <net.h>
#include <net_processing.h>
#include <policy/policy.h>
#include <pubkey.h>
#include <rpc/protocol.h>
#include <rpc/register.h>
#include <rpc/server.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <script/standard.h>
#include <smsg/rpcsmessage.h>
#include <spork.h>
#include <streams.h>
#include <timedata.h>
#include <txmempool.h>
#include <univalue.h>
#include <util/message.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/system.h>
#include <util/time.h>
#include <util/validation.h>
#include <validation.h>
#include <version.h>
#include <warnings.h>
#ifdef ENABLE_WALLET
#include <wallet/rpcwallet.h>
#endif
#if ENABLE_ZMQ
#include <zmq/zmqrpc.h>
#endif

#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <limits>
#include <set>
#include <thread>

using namespace killswitch;

namespace {

//! Parse kill switch options into a fresh ArgsManager and apply them.
bool ApplyArgs(const std::vector<std::string>& args, std::string& error)
{
    ArgsManager am;
    AddOptions(am);
    std::vector<const char*> argv{"test"};
    for (const auto& a : args) argv.push_back(a.c_str());
    if (!am.ParseParameters(argv.size(), argv.data(), error)) return false;
    return InitFromArgs(am, error);
}

struct KillSwitchReset {
    KillSwitchReset() { ResetForTesting(); }
    ~KillSwitchReset() { SetMockTime(0); ResetForTesting(); }
};

CSporkMessage SignedSpork(int32_t id, int64_t value, int64_t time_signed, const CKey& key)
{
    CSporkMessage spork(static_cast<SporkId>(id), value, time_signed);
    BOOST_REQUIRE(spork.Sign(key));
    return spork;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(killswitch_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(decode_boundaries)
{
    // 0 = nothing killed
    auto v = DecodeValue(0);
    BOOST_REQUIRE(v);
    BOOST_CHECK_EQUAL(v->mask, 0U);

    // ttl 1 and 168 are the bounds
    v = DecodeValue((int64_t{1} << 48) | 1);
    BOOST_REQUIRE(v);
    BOOST_CHECK_EQUAL(v->mask, 1U);
    BOOST_CHECK_EQUAL(v->ttl_hours, 1);
    v = DecodeValue((int64_t{168} << 48) | int64_t(MASK_ALL));
    BOOST_REQUIRE(v);
    BOOST_CHECK_EQUAL(v->mask, MASK_ALL);
    BOOST_CHECK_EQUAL(v->ttl_hours, 168);

    // invalid: ttl 0 with a mask, ttl 169, ttl 255, mask 0 with ttl, high bits, negative
    BOOST_CHECK(!DecodeValue(1));
    BOOST_CHECK(!DecodeValue((int64_t{169} << 48) | 1));
    BOOST_CHECK(!DecodeValue((int64_t{255} << 48) | 1));
    BOOST_CHECK(!DecodeValue(int64_t{168} << 48));
    BOOST_CHECK(!DecodeValue((int64_t{1} << 56) | (int64_t{1} << 48) | 1));
    BOOST_CHECK(!DecodeValue(-1));
    BOOST_CHECK(!DecodeValue(std::numeric_limits<int64_t>::min()));
    BOOST_CHECK(!DecodeValue(std::numeric_limits<int64_t>::max()));
    // the default "OFF" value of the consensus sporks is not a valid kill value
    BOOST_CHECK(!DecodeValue(4070908800LL));

    // encode round trip and refusals
    for (int ttl : {1, 7, 24, 168}) {
        for (uint64_t mask : {uint64_t{1}, uint64_t{0x10}, MASK_ALL}) {
            auto e = EncodeValue(mask, ttl);
            BOOST_REQUIRE(e);
            auto d = DecodeValue(*e);
            BOOST_REQUIRE(d);
            BOOST_CHECK_EQUAL(d->mask, mask);
            BOOST_CHECK_EQUAL(d->ttl_hours, ttl);
        }
    }
    BOOST_CHECK_EQUAL(*EncodeValue(0, 0), 0);
    BOOST_CHECK(!EncodeValue(1, 0));
    BOOST_CHECK(!EncodeValue(1, 169));
    BOOST_CHECK(!EncodeValue(MASK_ALL + 1, 1));

    // expiry overflow is refused
    BOOST_CHECK_EQUAL(*ExpiryTime(1000, 1), 1000 + 3600);
    BOOST_CHECK(!ExpiryTime(std::numeric_limits<int64_t>::max() - 100, 1));
    BOOST_CHECK(!ExpiryTime(std::numeric_limits<int64_t>::min() + 100, 1));
    BOOST_CHECK(!ExpiryTime(0, 0));
}

BOOST_AUTO_TEST_CASE(test_vectors_shared_with_encode_py)
{
    // Same vectors as contrib/killswitch/test_encode.py.
    BOOST_CHECK_EQUAL(*EncodeValue(uint64_t{1} << 4, 168), 0x00A8000000000010LL); // SMSG_NET.show, 7 days
    BOOST_CHECK_EQUAL(*EncodeValue((uint64_t{1} << 1) | (uint64_t{1} << 2), 24), 0x0018000000000006LL);
    BOOST_CHECK_EQUAL(*EncodeValue(MASK_ALL, 1), 0x0001FFFFFFFFFFFFLL);
    BOOST_CHECK_EQUAL(*EncodeValue(0, 168), 0);
}

BOOST_AUTO_TEST_CASE(catalogue_consistency)
{
    const auto& defs = GetGroupDefs();
    BOOST_CHECK_EQUAL(defs.size(), NUM_GROUPS);
    std::set<std::string> group_names;
    for (size_t g = 0; g < defs.size(); ++g) {
        BOOST_CHECK_EQUAL(GroupIndex(defs[g].group), g);
        BOOST_CHECK(group_names.insert(std::string(defs[g].name)).second);
        // Every group has its spork, defined with default 0 and the matching name.
        const SporkId id = CSporkManager::GetSporkIDByName("SPORK_OMEGA_KILL_" + std::string(defs[g].name));
        BOOST_CHECK_EQUAL(int(id), SporkIdForGroup(defs[g].group));
        bool found = false;
        for (const auto& sd : sporkDefs) {
            if (sd.sporkId == id) {
                found = true;
                BOOST_CHECK_EQUAL(sd.defaultValue, 0);
            }
        }
        BOOST_CHECK(found);
        std::set<uint8_t> idx;
        std::set<std::string> names;
        for (const auto& b : defs[g].bits) {
            BOOST_CHECK(b.index < MASK_BITS);
            BOOST_CHECK(idx.insert(b.index).second);
            BOOST_CHECK(names.insert(std::string(b.name)).second);
            // round trip through the option names
            const std::string full = std::string(defs[g].name) + "." + std::string(b.name);
            auto parsed = ParseBitName(full);
            BOOST_REQUIRE(parsed);
            BOOST_CHECK(parsed->group == defs[g].group);
            BOOST_CHECK_EQUAL(parsed->index, b.index);
            BOOST_CHECK_EQUAL(BitName(*parsed), full);
        }
    }
    BOOST_CHECK(!ParseBitName(""));
    BOOST_CHECK(!ParseBitName("SMSG_NET"));
    BOOST_CHECK(!ParseBitName("SMSG_NET."));
    BOOST_CHECK(!ParseBitName(".show"));
    BOOST_CHECK(!ParseBitName("SMSG_NET.nosuchbit"));
    BOOST_CHECK(!ParseBitName("smsg_net.show")); // case sensitive
    BOOST_CHECK(!ParseBitName("ROOMS.room_index")); // reserved
    BOOST_CHECK(!ParseBitName("MEMPOOL_SCRIPT.checkdatasig")); // reserved
    BOOST_CHECK(!ParseBitName("SMSG_NET.4"));
    BOOST_CHECK_EQUAL(BitName(Bit{Group::SMSG_NET, 47}), "SMSG_NET.47");

    // Named constants match the catalogue.
    BOOST_CHECK_EQUAL(BitName(bit::SMSG_NET_SHOW), "SMSG_NET.show");
    BOOST_CHECK_EQUAL(BitName(bit::TROLLBOX_STORE), "TROLLBOX.store");
    BOOST_CHECK_EQUAL(BitName(bit::QT_URI_HANDLER), "QT.uri_handler");
    BOOST_CHECK_EQUAL(BitName(bit::MEMPOOL_BIG_TX), "MEMPOOL_SCRIPT.big_tx");
    BOOST_CHECK_EQUAL(BitName(bit::WALLET_KEY_IO), "WALLET_RPC.key_io");
    BOOST_CHECK_EQUAL(int(SPORK_OMEGA_KILL_APP), 10111);
}

BOOST_AUTO_TEST_CASE(never_disable_lists)
{
    std::set<std::string> rpc(NeverDisableRPC().begin(), NeverDisableRPC().end());
    for (const auto& m : RpcKillTableMethods()) {
        BOOST_CHECK_MESSAGE(!rpc.count(m), "never-disable RPC in kill table: " + m);
    }
    // Every mining RPC and getkillswitch stay available whatever is killed.
    for (const auto& m : NeverDisableRPC()) {
        BOOST_CHECK(!RpcKillBit(std::string(m), UniValue(UniValue::VARR)));
    }
    std::set<std::string> p2p(NeverDisableP2P().begin(), NeverDisableP2P().end());
    for (const auto& [b, msg] : P2PHookTable()) {
        BOOST_CHECK_MESSAGE(!p2p.count(std::string(msg)), "never-disable P2P message in hook table: " + std::string(msg));
    }
}

// Every registered RPC that is neither in the kill table nor in NeverDisableRPC(),
// each reviewed (security report M-4). Adding an RPC means placing it in exactly one
// of the three lists: rpc_every_method_classified fails until then.
static const std::set<std::string>& ReviewedNotKillableRPC()
{
    static const std::set<std::string> list{
        // Chain, mempool and index queries (read only; block data is not decrypted user data).
        "dumptxoutset", "estimaterawfee", "estimatesmartfee", "getaddressbalance", "getaddressdeltas",
        "getaddressmempool", "getaddresstxids", "getaddressutxos", "getbestblockhash", "getbestchainlock",
        "getblock", "getblockfilter", "getblockhash", "getblockhashes", "getblockheader", "getblockheaders",
        "getblockstats", "getchaintips", "getchaintxstats", "getdifficulty", "getgovernanceinfo",
        "getmempoolancestors", "getmempooldescendants", "getmempoolentry", "getmempoolinfo", "getmerkleblocks",
        "getnetworkhashps", "getrawmempool", "getrawtransaction", "getspecialtxes", "getspentinfo",
        "getsuperblockbudget", "gettxout", "gettxoutproof", "gettxoutsetinfo", "scantxoutset",
        "testmempoolaccept", "verifychain", "verifychainlock", "verifyislock", "verifytxoutproof",
        "waitforblock", "waitforblockheight", "waitfornewblock",
        // Node operation: the operator must keep control of their node during an incident.
        "addnode", "clearbanned", "cleardiscouraged", "debug", "disconnectnode", "getaddednodeinfo",
        "getconnectioncount", "getmemoryinfo", "getnettotals", "getnodeaddresses", "getpeerinfo",
        "getrpcinfo", "getzmqnotifications", "invalidateblock", "listbanned", "logging", "mnsync", "ping",
        "preciousblock", "pruneblockchain", "reconsiderblock", "savemempool", "setban", "setnetworkactive",
        "uptime",
        // Masternodes, quorums, governance, CoinJoin. Governance has its own pause; CoinJoin
        // spends go through CWallet::CreateTransaction (WALLET_RPC.send).
        "bls", "coinjoin", "getcoinjoininfo", "getpoolinfo", "gobject", "masternode", "mnauth", "quorum",
        "masternodelist", "setcoinjoinamount", "setcoinjoinrounds", "voteraw",
        // Stateless transaction, PSBT, script and address tools (no wallet; nothing broadcast).
        "analyzepsbt", "combinepsbt", "combinerawtransaction", "converttopsbt", "createmultisig", "createpsbt",
        "createrawtransaction", "decodepsbt", "decoderawtransaction", "decodescript", "deriveaddresses",
        "finalizepsbt", "getdescriptorinfo", "joinpsbts", "signmessagewithprivkey", "signrawtransactionwithkey",
        "utxoupdatepsbt", "validateaddress", "verifymessage",
        // Wallet, neither a spend nor a key import/export. Every spend, fundrawtransaction included,
        // stops in CWallet::CreateTransaction under WALLET_RPC.send. Left open on purpose:
        // loadwallet/createwallet/backupwallet/encryptwallet/walletpassphrasechange (report M-4).
        "abandontransaction", "abortrescan", "addmultisigaddress", "backupwallet", "createwallet",
        "encryptwallet", "fundrawtransaction", "getaddressesbylabel", "getbalance", "getaddressinfo", "getbalances",
        "getnewaddress", "getrawchangeaddress", "getreceivedbyaddress", "getreceivedbylabel", "gettransaction",
        "getunconfirmedbalance", "getwalletinfo", "keypoolrefill", "listaddressbalances",
        "listaddressgroupings", "listlabels", "listlockunspent", "listunspent", "listreceivedbyaddress",
        "listreceivedbylabel", "listsinceblock", "listtransactions", "listwalletdir", "listwallets",
        "loadwallet", "lockunspent", "removeprunedfunds", "rescanblockchain", "setlabel", "settxfee",
        "setwalletflag", "signmessage", "signrawtransactionwithwallet", "unloadwallet", "upgradewallet", "walletlock",
        "walletpassphrase", "walletpassphrasechange", "wipewallettxes",
        // SMSG configuration and status (no message content, no key export; report M-4, low impact).
        "smsgaddaddress", "smsgaddlocaladdress", "smsgaddresses", "smsgbuckets", "smsgdebug", "smsgdisable",
        "smsgenable", "smsggetdifficulty", "smsggetfeerate", "smsggetinfo", "smsggetpubkey", "smsglisttopics",
        "smsglocalkeys", "smsgoptions", "smsgpeers", "smsgremoveaddress", "smsgsetwallet", "smsgzmqpush",
        // SMSG bucket sync. smsgbucketmessages returns stored messages, still encrypted: the same
        // bytes any SMSG peer receives. The kill for DM relay is the gateway's (GATEWAY messages_read).
        "smsgbucketindex", "smsgbucketmessages",
        // Regression test helpers.
        "echo", "echojson", "mockscheduler", "setmocktime", "syncwithvalidationinterfacequeue",
    };
    return list;
}

BOOST_AUTO_TEST_CASE(rpc_every_method_classified)
{
    // The same registrations as AppInitMain (init.cpp), on a local table.
    CRPCTable table;
    RegisterAllCoreRPCCommands(table);
    RegisterSmsgRPCCommands(table);
#ifdef ENABLE_WALLET
    for (const CRPCCommand& command : GetWalletRPCCommands()) {
        BOOST_REQUIRE(table.appendCommand(command.name, &command));
    }
#endif
#if ENABLE_ZMQ
    RegisterZMQRPCCommands(table);
#endif
    const std::vector<std::string> registered_list = table.listCommands();
    const std::set<std::string> registered(registered_list.begin(), registered_list.end());
    BOOST_REQUIRE(registered.count("getkillswitch")); // the table really was filled

    const std::vector<std::string> kill_list = RpcKillTableMethods();
    const std::set<std::string> killable(kill_list.begin(), kill_list.end());
    const std::set<std::string> never(NeverDisableRPC().begin(), NeverDisableRPC().end());
    const std::set<std::string>& reviewed = ReviewedNotKillableRPC();

    for (const auto& m : registered) {
        const int lists = int(killable.count(m)) + int(never.count(m)) + int(reviewed.count(m));
        BOOST_CHECK_MESSAGE(lists == 1, "RPC \"" + m + "\" is in " + ToString(lists) +
                                            " of: kill table, NeverDisableRPC, ReviewedNotKillableRPC (need exactly 1)");
    }
    // Every RPC registered on this build appears in a list. With wallet and ZMQ built in, every
    // RPC on any build is registered here, so a stale or misspelt name in a list fails too.
#if defined(ENABLE_WALLET) && ENABLE_ZMQ
    for (const std::set<std::string>* names : {&killable, &never, &reviewed}) {
        for (const auto& m : *names) {
            BOOST_CHECK_MESSAGE(registered.count(m), "listed RPC \"" + m + "\" is not registered");
        }
    }
#endif
    // The kill table answers for its own methods and for nothing in the other lists.
    UniValue no_params(UniValue::VARR);
    for (const auto& m : reviewed) BOOST_CHECK_MESSAGE(!RpcKillBit(m, no_params), m);
    for (const auto& m : killable) {
        if (m == "protx") continue; // subcommand-dependent, covered in rpc_table
        BOOST_CHECK_MESSAGE(RpcKillBit(m, no_params), m);
    }
}

BOOST_AUTO_TEST_CASE(rpc_table)
{
    KillSwitchReset reset;
    UniValue params(UniValue::VARR);
    BOOST_CHECK(RpcKillBit("smsgsend", params)->index == bit::SMSG_LOCAL_SEND.index);
    BOOST_CHECK(!RpcKillBit("getblockcount", params));
    BOOST_CHECK(!RpcKillBit("protx", params)); // no subcommand
    // Room names: write RPCs under ROOMS.create, reads under ROOMS.room_read.
    for (const char* m : {"smsgregistername", "smsgupdatename", "smsgadminname"}) {
        BOOST_CHECK_MESSAGE(RpcKillBit(m, params)->index == bit::ROOMS_CREATE.index, m);
    }
    for (const char* m : {"smsgnameinfo", "smsglistnames"}) {
        BOOST_CHECK_MESSAGE(RpcKillBit(m, params)->index == bit::ROOMS_ROOM_READ.index, m);
    }

    UniValue p(UniValue::VARR);
    p.push_back("register_fund");
    BOOST_CHECK(RpcKillBit("protx", p));
    UniValue l(UniValue::VARR);
    l.push_back("list");
    BOOST_CHECK(!RpcKillBit("protx", l));
    UniValue r(UniValue::VARR);
    r.push_back("revoke");
    BOOST_CHECK(RpcKillBit("protx", r));
    UniValue n(UniValue::VARR);
    n.push_back(5);
    BOOST_CHECK(!RpcKillBit("protx", n)); // non-string subcommand

    // Every key import/export path is behind WALLET_RPC.key_io.
    for (const char* m : {"importprivkey", "importwallet", "importelectrumwallet", "importmulti", "upgradetohd",
                          "dumpprivkey", "dumpwallet", "dumphdinfo"}) {
        const auto b = RpcKillBit(m, params);
        BOOST_REQUIRE_MESSAGE(b, m);
        BOOST_CHECK(b->group == bit::WALLET_KEY_IO.group && b->index == bit::WALLET_KEY_IO.index);
    }
    // Reading stored messages (decrypted again on every read) is behind SMSG_LOCAL.read.
    for (const char* m : {"smsginbox", "smsgoutbox", "smsgview"}) {
        const auto b = RpcKillBit(m, params);
        BOOST_REQUIRE_MESSAGE(b, m);
        BOOST_CHECK(b->group == bit::SMSG_LOCAL_READ.group && b->index == bit::SMSG_LOCAL_READ.index);
    }
    BOOST_CHECK(ParseBitName("SMSG_LOCAL.read").has_value());
    BOOST_CHECK(!IsFreezeBit(bit::SMSG_LOCAL_READ));

    // Watch-only imports change what the wallet trusts as its own: key_io.
    for (const char* m : {"importaddress", "importpubkey", "importprunedfunds"}) {
        const auto b = RpcKillBit(m, params);
        BOOST_REQUIRE_MESSAGE(b, m);
        BOOST_CHECK(b->group == bit::WALLET_KEY_IO.group && b->index == bit::WALLET_KEY_IO.index);
    }

    // smsg "id" reads one message (SMSG_LOCAL.read); {"delete": true} also needs SMSG_LOCAL.destructive.
    {
        const auto b = RpcKillBit("smsg", params);
        BOOST_REQUIRE(b);
        BOOST_CHECK(b->group == bit::SMSG_LOCAL_READ.group && b->index == bit::SMSG_LOCAL_READ.index);
        UniValue del_params(UniValue::VARR);
        del_params.push_back("00");
        UniValue opts(UniValue::VOBJ);
        opts.pushKV("delete", true);
        del_params.push_back(opts);
        UniValue keep_params(UniValue::VARR);
        keep_params.push_back("00");
        UniValue keep(UniValue::VOBJ);
        keep.pushKV("delete", false);
        keep_params.push_back(keep);
        std::string err;
        BOOST_REQUIRE(ApplyArgs({"-killswitchforce=SMSG_LOCAL.destructive"}, err));
        BOOST_CHECK_THROW(CheckRpc("smsg", del_params), UniValue);
        BOOST_CHECK_NO_THROW(CheckRpc("smsg", keep_params));
        BOOST_CHECK_NO_THROW(CheckRpc("smsg", params));
        BOOST_REQUIRE(ApplyArgs({}, err));
        BOOST_CHECK_NO_THROW(CheckRpc("smsg", del_params));
    }
    // Offline signing and relay of sporks stay available whatever is killed.
    BOOST_CHECK(!RpcKillBit("sporksign", params));
    BOOST_CHECK(!RpcKillBit("sporkrelay", params));

    // Reject reason prefix used to keep kill refusals out of recentRejects.
    BOOST_CHECK(IsKillSwitchReject("killswitch-MEMPOOL_SCRIPT.big_tx"));
    BOOST_CHECK(IsKillSwitchReject("killswitch-"));
    BOOST_CHECK(!IsKillSwitchReject("killswitch"));
    BOOST_CHECK(!IsKillSwitchReject(""));
    BOOST_CHECK(!IsKillSwitchReject("bad-txns-inputs-missingorspent"));
    BOOST_CHECK(!IsKillSwitchReject("tx-size killswitch-"));

    // Not killed: no throw. Killed: RPC_MISC_ERROR.
    BOOST_CHECK_NO_THROW(CheckRpc("trollboxsend", params));
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=TROLLBOX.send"}, error));
    try {
        CheckRpc("trollboxsend", params);
        BOOST_ERROR("expected throw");
    } catch (const UniValue& e) {
        BOOST_CHECK_EQUAL(find_value(e, "code").get_int(), RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(find_value(e, "message").get_str(), "disabled by network kill switch: TROLLBOX.send");
    }
    BOOST_CHECK_NO_THROW(CheckRpc("trollboxlist", params));
    BOOST_CHECK_NO_THROW(CheckRpc("getkillswitch", params));
}

BOOST_AUTO_TEST_CASE(veto_value_and_freeze_bits)
{
    // Veto values: key index mask, no ttl, indices must exist.
    BOOST_CHECK_EQUAL(*DecodeVeto(0, 3, 0), 0U);
    BOOST_CHECK_EQUAL(*DecodeVeto(0b111, 3, 0), 0b111U);
    BOOST_CHECK(!DecodeVeto(0b1000, 3, 0));          // key 3 does not exist
    BOOST_CHECK(!DecodeVeto(1, 0, 0));
    BOOST_CHECK(!DecodeVeto(-1, 3, 0));
    BOOST_CHECK(!DecodeVeto(std::numeric_limits<int64_t>::min(), 3, 0));
    BOOST_CHECK_EQUAL(*DecodeVeto(int64_t(MASK_ALL), 48, 0), MASK_ALL);
    BOOST_CHECK_EQUAL(*DecodeVeto(int64_t(MASK_ALL), 60, 0), MASK_ALL); // no shift overflow

    // Key-set epoch in bits 48..55: a veto names keys of one key set only.
    const int64_t e1 = int64_t{1} << 48;
    BOOST_CHECK(!DecodeVeto(e1, 48, 0));               // epoch 1 veto on an epoch 0 node
    BOOST_CHECK_EQUAL(*DecodeVeto(e1, 3, 1), 0U);      // epoch alone: the lift
    BOOST_CHECK_EQUAL(*DecodeVeto(e1 | 0b10, 3, 1), 0b10U);
    BOOST_CHECK(!DecodeVeto(0b10, 3, 1));              // epoch 0 veto on an epoch 1 node
    BOOST_CHECK_EQUAL(*DecodeVeto(int64_t{0xFF} << 48 | 1, 3, 0xFF), 1U);
    BOOST_CHECK(!DecodeVeto(int64_t{1} << 56 | 1, 3, 0)); // bits 56..63 must be zero
    BOOST_CHECK_EQUAL(*VetoEpoch(e1 | 1), 1);
    BOOST_CHECK(!VetoEpoch(int64_t{1} << 56));
    BOOST_CHECK(!VetoEpoch(-1));
    BOOST_CHECK_EQUAL(*EncodeVeto(0b101, 3, 2), (int64_t{2} << 48) | 0b101);
    BOOST_CHECK(!EncodeVeto(0b1000, 3, 0));
    BOOST_CHECK(!EncodeVeto(uint64_t{1} << 48, 60, 0));

    BOOST_CHECK(IsValidRangeValue(SPORK_ID_VETO, 0b11, 2, 0));
    BOOST_CHECK(!IsValidRangeValue(SPORK_ID_VETO, 0b11, 2, 1));
    BOOST_CHECK(!IsValidRangeValue(SPORK_ID_VETO, *EncodeValue(1, 1), 2, 0)); // a kill value is not a veto
    BOOST_CHECK(IsValidRangeValue(SPORK_OMEGA_KILL_QT, *EncodeValue(1, 1), 2, 0));
    BOOST_CHECK(!IsValidRangeValue(SPORK_OMEGA_KILL_QT, 0b11, 2, 0));         // a veto value is not a kill
    BOOST_CHECK_EQUAL(int(SPORK_OMEGA_KILL_VETO), SPORK_ID_VETO);
    BOOST_CHECK(CSporkManager::GetSporkIDByName("SPORK_OMEGA_KILL_VETO") == SPORK_OMEGA_KILL_VETO);

    // Freeze bits: exactly the owner's list.
    std::set<std::string> freeze;
    for (const auto& def : GetGroupDefs()) {
        for (const auto& b : def.bits) {
            const Bit bit{def.group, b.index};
            BOOST_CHECK_EQUAL(IsFreezeBit(bit), b.two_keys);
            if (b.two_keys) freeze.insert(BitName(bit));
        }
    }
    const std::set<std::string> expected{"WALLET_RPC.send", "WALLET_RPC.sendraw", "WALLET_RPC.protx", "WALLET_RPC.psbt",
                                         "WALLET_RPC.key_io", "MEMPOOL_SPECIAL.prouprev", "APP.wallet_send", "APP.escrow"};
    BOOST_CHECK(freeze == expected);
    BOOST_CHECK(!IsFreezeBit(Bit{Group::WALLET_RPC, 47})); // unnamed bit
}

BOOST_AUTO_TEST_CASE(local_overrides)
{
    KillSwitchReset reset;
    std::string error;
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));

    BOOST_CHECK(!ApplyArgs({"-killswitchforce=SMSG_NET.nosuch"}, error));
    BOOST_CHECK(error.find("SMSG_NET.nosuch") != std::string::npos);
    BOOST_CHECK(!ApplyArgs({"-killswitchignore=BOGUS.show"}, error));

    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=SMSG_NET.show", "-killswitchforce=QT.mn_wizard"}, error));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(IsKilled(bit::QT_MN_WIZARD));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_HAVE));
    BOOST_CHECK(!IsKilled(bit::QT_UPDATE_CHECK));

    // -killswitch=0 does not cancel a local force
    BOOST_REQUIRE(ApplyArgs({"-killswitch=0", "-killswitchforce=ANCHOR.commit"}, error));
    BOOST_CHECK(IsKilled(bit::ANCHOR_COMMIT));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW)); // previous force replaced

    // out-of-range bits never report killed
    BOOST_CHECK(!IsKilled(Bit{Group::SMSG_NET, 63}));

    const UniValue j = ToJson();
    BOOST_CHECK_EQUAL(find_value(j, "enabled").get_bool(), false);
    const UniValue anchor = find_value(find_value(j, "groups"), "ANCHOR");
    BOOST_CHECK_EQUAL(find_value(anchor, "forced_mask").get_str(), "000000000002");
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Spork manager integration: two keys, OR rule, expiry, persistence, no-ban paths.
// TestingSetup runs on mainnet parameters (hash-signed sporks since 0.21.0).
// ---------------------------------------------------------------------------

namespace {

struct SporkFixture : public TestingSetup {
    CKey keyA, keyB, keyC, keyRetired, keyUnknown;
    std::unique_ptr<CConnman> connman;
    std::unique_ptr<BanMan> banman;
    std::unique_ptr<PeerLogicValidation> peer_logic;
    std::unique_ptr<CNode> node;

    //! n_keys 2: keys A and B (no veto); 3 adds keyC (2-of-3, veto active: the mainnet layout).
    explicit SporkFixture(int n_keys = 2)
    {
        ResetForTesting();
        keyA.MakeNewKey(true);
        keyB.MakeNewKey(true);
        keyC.MakeNewKey(true);
        keyRetired.MakeNewKey(true);
        keyUnknown.MakeNewKey(true);
        BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyA.GetPubKey()))));
        BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyB.GetPubKey()))));
        if (n_keys >= 3) BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyC.GetPubKey()))));
        BOOST_REQUIRE(sporkManager->SetMinSporkKeys(2));
        BOOST_REQUIRE(sporkManager->SetRetiredSporkAddress(EncodeDestination(PKHash(keyRetired.GetPubKey()))));
        // an active address cannot also be retired
        BOOST_CHECK(!sporkManager->SetRetiredSporkAddress(EncodeDestination(PKHash(keyA.GetPubKey()))));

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

    ~SporkFixture()
    {
        bool dummy;
        peer_logic->FinalizeNode(node->GetId(), dummy);
        SetMockTime(0);
        sporkManager->Clear();
        ResetForTesting();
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
};

const int32_t ID_SMSG_NET = SPORK_OMEGA_KILL_SMSG_NET;

struct SporkFixture3 : public SporkFixture {
    SporkFixture3() : SporkFixture(3) {}
};

//! Veto value naming key indices.
int64_t VetoValue(std::initializer_list<int> indices)
{
    uint64_t m = 0;
    for (int i : indices) m |= uint64_t{1} << i;
    return static_cast<int64_t>(m);
}

int64_t Kill(std::initializer_list<Bit> bits, int ttl = 168)
{
    uint64_t m = 0;
    for (const auto& b : bits) m |= uint64_t{1} << b.index;
    return *EncodeValue(m, ttl);
}

} // namespace

BOOST_AUTO_TEST_SUITE(killswitch_spork_tests) // fixture per case: SporkFixture

BOOST_FIXTURE_TEST_CASE(either_key_kills_and_masks_or, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);

    // key A kills SMSG_NET.show
    Process(SignedSpork(ID_SMSG_NET, *EncodeValue(uint64_t{1} << bit::SMSG_NET_SHOW.index, 168), now, keyA));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_HAVE));

    // key B kills SMSG_NET.have: both apply (OR)
    Process(SignedSpork(ID_SMSG_NET, *EncodeValue(uint64_t{1} << bit::SMSG_NET_HAVE.index, 24), now, keyB));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_HAVE));

    // key A signs 0: lifts only its own kill
    Process(SignedSpork(ID_SMSG_NET, 0, now + 1, keyA));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_HAVE));

    // an older message from B is ignored (seen)
    Process(SignedSpork(ID_SMSG_NET, 0, now - 10, keyB));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_HAVE));

    // B's 24 h kill expires lazily, with no new spork
    SetMockTime(now + 24 * 3600 - 1);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_HAVE));
    SetMockTime(now + 24 * 3600);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_HAVE));

    // neither key was punished
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // kill sporks never read as active, never through the majority value
    BOOST_CHECK(!sporkManager->IsSporkActive(SPORK_OMEGA_KILL_SMSG_NET));
    BOOST_CHECK_EQUAL(sporkManager->GetSporkValue(SPORK_OMEGA_KILL_SMSG_NET), 0);
}

BOOST_FIXTURE_TEST_CASE(invalid_value_and_ignore, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // An invalid value (ttl 0) kills nothing and raises a warning.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 1, now, keyA));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK(GetWarnings(false).find("Invalid kill switch spork value") != std::string::npos);

    // -killswitchignore removes one network bit; -killswitch=0 removes all.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, *EncodeValue(0x3, 168), now + 1, keyA));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK(GetWarnings(false).find("TROLLBOX.store") != std::string::npos);
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchignore=TROLLBOX.store"}, error));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    BOOST_REQUIRE(ApplyArgs({"-killswitch=0"}, error));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));
    BOOST_REQUIRE(ApplyArgs({}, error));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
}

BOOST_FIXTURE_TEST_CASE(persistence_and_expiry_from_stored_time, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    Process(SignedSpork(SPORK_OMEGA_KILL_ROOMS, *EncodeValue(uint64_t{1} << bit::ROOMS_CREATE.index, 2), now, keyB));
    BOOST_CHECK(IsKilled(bit::ROOMS_CREATE));

    // Restart: serialise as sporks.dat does, clear, reload, refresh.
    CDataStream ds(SER_DISK, CLIENT_VERSION);
    ds << *sporkManager;
    sporkManager->Clear();
    Refresh();
    BOOST_CHECK(!IsKilled(bit::ROOMS_CREATE));
    ds >> *sporkManager;
    sporkManager->CheckAndRemove();
    Refresh();
    BOOST_CHECK(IsKilled(bit::ROOMS_CREATE));

    // Expiry is recomputed from the stored nTimeSigned.
    SetMockTime(now + 2 * 3600);
    Refresh();
    BOOST_CHECK(!IsKilled(bit::ROOMS_CREATE));
}

BOOST_FIXTURE_TEST_CASE(consensus_sporks_need_both_keys, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    BOOST_CHECK(!sporkManager->IsSporkActive(SPORK_2_INSTANTSEND_ENABLED));
    Process(SignedSpork(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyA));
    BOOST_CHECK(!sporkManager->IsSporkActive(SPORK_2_INSTANTSEND_ENABLED));
    BOOST_CHECK_EQUAL(sporkManager->GetSporkValue(SPORK_2_INSTANTSEND_ENABLED), 4070908800LL);
    Process(SignedSpork(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyB));
    BOOST_CHECK(sporkManager->IsSporkActive(SPORK_2_INSTANTSEND_ENABLED));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(retired_key_no_ban_unknown_key_ban, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // Retired key: dropped silently, not stored, no ban.
    const CSporkMessage retired = SignedSpork(ID_SMSG_NET, *EncodeValue(MASK_ALL, 168), now, keyRetired);
    Process(retired);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
    BOOST_CHECK(sporkManager->GetSporkMessagesInRange(SPORK_ID_FIRST, SPORK_ID_RANGE_LAST).empty());
    // Remembered, so announcements of it are not requested again (no repeated signature recovery).
    BOOST_CHECK(sporkManager->HaveSporkHash(retired.GetHash()));
    BOOST_CHECK(!sporkManager->GetSporkByHash(retired.GetHash()));
    Process(retired);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // Unknown third signer: existing Misbehaving(100).
    Process(SignedSpork(ID_SMSG_NET, *EncodeValue(MASK_ALL, 168), now, keyUnknown));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));
    BOOST_CHECK_EQUAL(Misbehavior(), 100);
}

BOOST_FIXTURE_TEST_CASE(unknown_range_ids_reported_raw, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // A future group (10150) signed by a newer signer build: stored, relayed and reported raw.
    Process(SignedSpork(10150, *EncodeValue(1, 168), now, keyA));
    const UniValue j = ToJson();
    const UniValue unknown = find_value(j, "unknown");
    BOOST_REQUIRE(unknown.isObject());
    BOOST_CHECK(find_value(unknown, "10150").isArray());
    BOOST_CHECK_EQUAL(find_value(unknown, "10150").size(), 1U);
    // ... and it never kills a known group.
    for (const auto& def : GetGroupDefs()) {
        for (const auto& b : def.bits) BOOST_CHECK(!IsKilled(Bit{def.group, b.index}));
    }
}

BOOST_FIXTURE_TEST_CASE(future_dated_kill_spork_held_without_ban, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::SMSG_NET_SHOW.index, 1);

    // One second past the kill window: held, not stored, not applied, no ban.
    const CSporkMessage ahead = SignedSpork(ID_SMSG_NET, kill, now + MAX_FUTURE_SIGNED_SECONDS + 1, keyA);
    Process(ahead);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(sporkManager->GetSporkMessagesInRange(SPORK_ID_FIRST, SPORK_ID_RANGE_LAST).empty());
    BOOST_CHECK(!sporkManager->GetSporkByHash(ahead.GetHash())); // never served while held
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK(sporkManager->HaveSporkHash(ahead.GetHash()));   // announcements not re-requested
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // A copy pushed again is skipped; one from the same key that is not newer does not replace it.
    Process(ahead);
    Process(SignedSpork(ID_SMSG_NET, 0, now + MAX_FUTURE_SIGNED_SECONDS + 1, keyA)); // same time: not newer
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);

    // Still outside the window: the scheduler task keeps holding it.
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);

    // Inside the window: accepted and applied by the scheduler task alone,
    // without a new peer or a new announcement (slow-clock node).
    SetMockTime(now + 1);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(sporkManager->GetSporkByHash(ahead.GetHash()).has_value());
    Process(ahead); // a late copy changes nothing
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // Exactly at the window edge is accepted.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, *EncodeValue(1, 1), now + 1 + MAX_FUTURE_SIGNED_SECONDS, keyB));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));

    // Consensus sporks are held the same way (no longer stored up to 2 h ahead).
    const CSporkMessage is_ahead = SignedSpork(SPORK_2_INSTANTSEND_ENABLED, 0, now + 1 + 3600, keyA);
    Process(is_ahead);
    BOOST_CHECK(sporkManager->GetSporkMessagesInRange(SPORK_2_INSTANTSEND_ENABLED, SPORK_2_INSTANTSEND_ENABLED).empty());
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    SetMockTime(now + 1 + 3600 - MAX_FUTURE_SIGNED_SECONDS);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK_EQUAL(sporkManager->GetSporkMessagesInRange(SPORK_2_INSTANTSEND_ENABLED, SPORK_2_INSTANTSEND_ENABLED).size(), 1U);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // Over 2 h ahead: dropped, never held, not remembered (may be fetched again
    // once inside the window), and never a ban (clocks differ between nodes).
    const int64_t t_now = now + 1 + 3600 - MAX_FUTURE_SIGNED_SECONDS;
    const CSporkMessage too_far = SignedSpork(ID_SMSG_NET, 0, t_now + CSporkManager::SPORK_MAX_FUTURE_SECONDS + 1, keyA);
    Process(too_far);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(!sporkManager->HaveSporkHash(too_far.GetHash()));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    // Exactly 2 h ahead is held.
    Process(SignedSpork(ID_SMSG_NET, 0, t_now + CSporkManager::SPORK_MAX_FUTURE_SECONDS, keyA));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(held_kill_spork_follows_latest_wins, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::TROLLBOX_SEND.index, 168);
    const int64_t t_far = now + MAX_FUTURE_SIGNED_SECONDS + 600;

    // Two held messages from one key: only the newest is kept.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, t_far - 60, keyA));
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, t_far, keyA));
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, t_far - 30, keyA));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);

    // A message from the same key inside the window is stored meanwhile.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now, keyA));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));

    // Once inside the window, the held (newer) message wins, as it would on
    // any node that received it later: per-key latest by signing time.
    SetMockTime(t_far - MAX_FUTURE_SIGNED_SECONDS);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));

    // A held message that a newer stored message from the same key has
    // overtaken (before the scheduler ran) is discarded when its time comes.
    const int64_t m0 = t_far - MAX_FUTURE_SIGNED_SECONDS;
    const int64_t h = m0 + MAX_FUTURE_SIGNED_SECONDS + 100;
    Process(SignedSpork(SPORK_OMEGA_KILL_ROOMS, *EncodeValue(1, 168), h, keyB));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK(!IsKilled(bit::ROOMS_RECV_TOPIC));
    SetMockTime(m0 + 200);
    Process(SignedSpork(SPORK_OMEGA_KILL_ROOMS, 0, h + 50, keyB)); // inside the window: stored
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK(!IsKilled(bit::ROOMS_RECV_TOPIC));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(expiry_applied_without_hook_reads, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const Bit dm_send{Group::APP, 4}; // reported only: no daemon hook reads it
    Process(SignedSpork(SPORK_OMEGA_KILL_APP, Kill({dm_send}, 1), now, keyA));
    BOOST_CHECK(GetWarnings(true).find("APP.dm_send") != std::string::npos);

    // Expired, but nothing has looked yet: the warning is stale until a refresh.
    SetMockTime(now + 3600);
    BOOST_CHECK(GetWarnings(true).find("APP.dm_send") != std::string::npos);
    RefreshIfExpired(); // what the 30 s scheduler task runs
    BOOST_CHECK(GetWarnings(true).find("APP.dm_send") == std::string::npos);
    BOOST_CHECK(GetWarnings(true).find("Network kill switch active") == std::string::npos);
    const UniValue app = find_value(find_value(ToJson(), "groups"), "APP");
    BOOST_CHECK_EQUAL(find_value(app, "network_mask").get_str(), "000000000000");

    // Nothing expired: no work, nothing changes.
    Process(SignedSpork(SPORK_OMEGA_KILL_APP, Kill({dm_send}, 2), now + 3600, keyA));
    RefreshIfExpired();
    BOOST_CHECK(GetWarnings(true).find("APP.dm_send") != std::string::npos);
}

BOOST_FIXTURE_TEST_CASE(update_spork_signs_after_own_stored_message, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    const CKeyID idA = keyA.GetPubKey().GetID();

    auto own_time = [&](int32_t id) {
        const auto msgs = sporkManager->GetSporkMessagesInRange(id, id); // own the map: no dangling range
        const auto it = msgs.find(id);
        if (it == msgs.end()) {
            BOOST_ERROR("no message for spork");
            return int64_t{0};
        }
        for (const auto& [signer, msg] : it->second) {
            if (signer == idA) {
                BOOST_CHECK(msg.GetSignerKeyID() == idA); // re-signed, still verifies
                return msg.nTimeSigned;
            }
        }
        BOOST_ERROR("no message from key A");
        return int64_t{0};
    };

    // Kill and lift in the same second: the lift is signed one second later.
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::TROLLBOX_SEND.index, 168);
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_TROLLBOX), now);
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_TROLLBOX), now + 1);
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));

    // A future-dated kill from the same key (fast clock, or a thief): the lift
    // goes after it, so peers holding it accept the lift.
    const CSporkMessage ahead = SignedSpork(ID_SMSG_NET, *EncodeValue(MASK_ALL, 168), now + 300, keyA);
    Process(ahead);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_ALL));
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_SMSG_NET, 0, *connman));
    BOOST_CHECK_EQUAL(own_time(ID_SMSG_NET), now + 301);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));

    // A peer that held the future-dated kill accepts the relayed lift.
    CSporkMessage lift;
    {
        auto msgs = sporkManager->GetSporkMessagesInRange(ID_SMSG_NET, ID_SMSG_NET)[ID_SMSG_NET];
        BOOST_REQUIRE_EQUAL(msgs.size(), 1U);
        lift = msgs[0].second;
    }
    sporkManager->Clear();
    Process(ahead);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_ALL));
    Process(lift);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // Other keys' messages do not move the signing time.
    Process(SignedSpork(SPORK_OMEGA_KILL_ROOMS, *EncodeValue(1, 1), now + 500, keyB));
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_ROOMS, *EncodeValue(2, 1), *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_ROOMS), now);

    // Own stored message at the edge of the window: signing after it would
    // put the new message outside peers' window, so it is refused until time moves.
    Process(SignedSpork(SPORK_OMEGA_KILL_ANCHOR, *EncodeValue(1, 1), now + MAX_FUTURE_SIGNED_SECONDS, keyA));
    BOOST_CHECK(IsKilled(bit::ANCHOR_QUEUE));
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_ANCHOR, 0, *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_ANCHOR), now + MAX_FUTURE_SIGNED_SECONDS);
    BOOST_CHECK(IsKilled(bit::ANCHOR_QUEUE));
    SetMockTime(now + 1);
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_ANCHOR, 0, *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_ANCHOR), now + MAX_FUTURE_SIGNED_SECONDS + 1);
    BOOST_CHECK(!IsKilled(bit::ANCHOR_QUEUE));

    // Own held (future-dated) message: it would replace an earlier-dated lift
    // once accepted, so signing is refused until it is inside the window.
    Process(SignedSpork(SPORK_OMEGA_KILL_QT, *EncodeValue(1, 1), now + 1 + MAX_FUTURE_SIGNED_SECONDS + 60, keyA));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_QT, 0, *connman));
    SetMockTime(now + 1 + 61);
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_QT, 0, *connman));
    BOOST_CHECK_EQUAL(own_time(SPORK_OMEGA_KILL_QT), now + 1 + MAX_FUTURE_SIGNED_SECONDS + 61);
    sporkManager->ProcessPendingSporks(*connman); // the held kill is older now: discarded
    BOOST_CHECK(!IsKilled(bit::QT_UPDATE_CHECK));

    // Invalid kill values are still refused.
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_ROOMS, 1, *connman));
}

BOOST_FIXTURE_TEST_CASE(freeze_bits_need_both_keys_with_two_keys, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // One key: the ordinary bit applies, the freeze bit does not.
    Process(SignedSpork(SPORK_OMEGA_KILL_MEMPOOL_SPECIAL, Kill({bit::MEMPOOL_PROREG, bit::MEMPOOL_PROUPREV}, 1), now, keyA));
    BOOST_CHECK(IsKilled(bit::MEMPOOL_PROREG));
    BOOST_CHECK(!IsKilled(bit::MEMPOOL_PROUPREV));
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, Kill({bit::WALLET_SEND, bit::WALLET_KEY_IO}), now, keyA));
    BOOST_CHECK(!IsKilled(bit::WALLET_SEND));
    BOOST_CHECK(!IsKilled(bit::WALLET_KEY_IO));

    // Second key: now live. Only bits both keys set.
    Process(SignedSpork(SPORK_OMEGA_KILL_MEMPOOL_SPECIAL, Kill({bit::MEMPOOL_PROUPREV}), now, keyB));
    BOOST_CHECK(IsKilled(bit::MEMPOOL_PROUPREV));
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, Kill({bit::WALLET_SEND}), now, keyB));
    BOOST_CHECK(IsKilled(bit::WALLET_SEND));
    BOOST_CHECK(!IsKilled(bit::WALLET_KEY_IO));
    BOOST_CHECK(GetWarnings(false).find("WALLET_RPC.send") != std::string::npos);

    // A's 1 h message expires: prouprev falls back below two keys, lazily.
    SetMockTime(now + 3600);
    BOOST_CHECK(!IsKilled(bit::MEMPOOL_PROUPREV));
    BOOST_CHECK(!IsKilled(bit::MEMPOOL_PROREG));
    BOOST_CHECK(IsKilled(bit::WALLET_SEND));

    // One key lifting is enough to unfreeze.
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, 0, now + 3601, keyB));
    BOOST_CHECK(!IsKilled(bit::WALLET_SEND));

    // -killswitchforce still freezes locally with no key.
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=WALLET_RPC.psbt"}, error));
    BOOST_CHECK(IsKilled(bit::WALLET_PSBT));

    const UniValue j = ToJson();
    BOOST_CHECK_EQUAL(find_value(j, "veto_active").get_bool(), false);
    BOOST_CHECK_EQUAL(find_value(j, "keys").size(), 2U);
    for (const auto& b : find_value(find_value(find_value(j, "groups"), "WALLET_RPC"), "bits").getValues()) {
        BOOST_CHECK_EQUAL(find_value(b, "min_keys").get_int(), 2);
    }
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(no_veto_with_two_keys, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, Kill({bit::TROLLBOX_SEND}), now, keyB));
    // A names B: with two keys a veto has no effect (a thief could cancel the owner).
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({1}), now, keyA));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0}), now, keyB));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    // The veto spork is not reported as an unknown range ID.
    BOOST_CHECK(find_value(ToJson(), "unknown").getKeys().empty());
    BOOST_CHECK_EQUAL(find_value(ToJson(), "vetoes").size(), 2U);
}

BOOST_FIXTURE_TEST_CASE(proofs_let_clients_verify_without_the_node, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t value = *EncodeValue(uint64_t{1} << 4, 168);
    BOOST_CHECK_EQUAL(value, 47287796087390224LL);

    // Shared vectors with contrib/killswitch/test_verify.py (hash scheme, mainnet since 0.21.0).
    BOOST_CHECK(CSporkMessage::IsHashSigned());
    const CSporkMessage unsigned_kill(SPORK_OMEGA_KILL_TROLLBOX, value, now);
    BOOST_CHECK(unsigned_kill.GetSignedDigest() == unsigned_kill.GetSignatureHash());
    uint256 d = unsigned_kill.GetSignedDigest();
    BOOST_CHECK_EQUAL(HexStr(Span<const unsigned char>(d.begin(), d.size())), "cd7fb1b34c27f0da7cb4e278f8acf87c3c47164150c16a26fd4bf9171c6cf25a");
    d = CSporkMessage(SPORK_OMEGA_KILL_VETO, 4, now).GetSignedDigest();
    BOOST_CHECK_EQUAL(HexStr(Span<const unsigned char>(d.begin(), d.size())), "d13142a6bddf69820da1fe7b2b7b9b17a7d637cacf6d1158188d98b50744543c");
    // The legacy message-scheme digest differs: a signmessage signature cannot be replayed as a spork.
    {
        CHashWriter ss(SER_GETHASH, 0);
        ss << MESSAGE_MAGIC;
        ss << unsigned_kill.GetSignedMessage();
        BOOST_CHECK(ss.GetHash() != unsigned_kill.GetSignedDigest());
    }

    const CSporkMessage kill = SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, value, now, keyA);
    Process(kill);
    Process(SignedSpork(SPORK_ID_VETO, 0b01, now, keyB));
    const UniValue j = ToJson();

    const UniValue signing = find_value(j, "signing");
    BOOST_CHECK_EQUAL(find_value(signing, "network").get_str(), "main");
    BOOST_CHECK_EQUAL(find_value(signing, "scheme").get_str(), "hash");
    BOOST_CHECK(find_value(signing, "message_magic").isNull());
    const UniValue key0 = find_value(j, "keys")[0];
    const CKeyID idA = keyA.GetPubKey().GetID();
    BOOST_CHECK_EQUAL(find_value(key0, "key_id").get_str(), HexStr(Span<const unsigned char>(idA.begin(), idA.size())));

    // Everything a client needs comes from "proof", and checks out on its own.
    auto check_proof = [&](const UniValue& entry, const CSporkMessage& expect, const CKeyID& signer) {
        const UniValue proof = find_value(entry, "proof");
        BOOST_REQUIRE(proof.isObject());
        std::vector<unsigned char> raw = ParseHex(find_value(proof, "raw").get_str());
        CDataStream ss(raw, SER_NETWORK, PROTOCOL_VERSION);
        CSporkMessage parsed;
        ss >> parsed;
        BOOST_CHECK(ss.empty());
        BOOST_CHECK(parsed.GetHash() == expect.GetHash()); // id, value, time and signature
        const uint256 digest = parsed.GetSignedDigest();
        BOOST_CHECK_EQUAL(find_value(proof, "sighash").get_str(), HexStr(Span<const unsigned char>(digest.begin(), digest.size())));
        BOOST_CHECK(find_value(proof, "message").isNull()); // hash scheme: no signed text
        bool invalid = false;
        const std::vector<unsigned char> sig = DecodeBase64(find_value(proof, "signature").get_str().c_str(), &invalid);
        BOOST_CHECK(!invalid);
        BOOST_CHECK(sig == parsed.GetSignature());
        CPubKey recovered;
        BOOST_REQUIRE(recovered.RecoverCompact(digest, sig));
        BOOST_CHECK(recovered.GetID() == signer);
        BOOST_CHECK(parsed.GetSignerKeyID() == signer); // same key as the daemon's own rule
    };
    const UniValue signers = find_value(find_value(find_value(j, "groups"), "TROLLBOX"), "signers");
    BOOST_REQUIRE_EQUAL(signers.size(), 1U);
    check_proof(signers[0], kill, idA);
    const UniValue vetoes = find_value(j, "vetoes");
    BOOST_REQUIRE_EQUAL(vetoes.size(), 1U);
    check_proof(vetoes[0], SignedSpork(SPORK_ID_VETO, 0b01, now, keyB), keyB.GetPubKey().GetID());
}

BOOST_FIXTURE_TEST_CASE(concurrent_refresh_never_publishes_stale_state, SporkFixture)
{
    // Regression for a race: Refresh() read the spork messages before taking
    // its mutex, so a concurrent refresh holding an older read could publish
    // after the one triggered by a new spork, undoing a kill or a lift.
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t kill = *EncodeValue(uint64_t{1} << bit::SMSG_NET_SHOW.index, 168);

    std::atomic<bool> stop{false};
    std::vector<std::thread> refreshers;
    // Join on every exit path: a failed BOOST_REQUIRE throws past the loop.
    struct Joiner {
        std::atomic<bool>& stop;
        std::vector<std::thread>& threads;
        ~Joiner() { stop.store(true); for (auto& t : threads) if (t.joinable()) t.join(); }
    } joiner{stop, refreshers};
    // getkillswitch must show signers and masks from the same refresh.
    std::atomic<int> json_mismatches{0};
    for (int t = 0; t < 4; ++t) {
        refreshers.emplace_back([&] {
            while (!stop.load()) {
                Refresh();
                const UniValue g = find_value(find_value(ToJson(), "groups"), "SMSG_NET");
                const UniValue signers = find_value(g, "signers");
                const bool masked = find_value(g, "network_mask").get_str() != "000000000000";
                const bool active = signers.size() == 1 && find_value(signers[0], "state").get_str() == "active";
                if (masked != active) ++json_mismatches;
            }
        });
    }
    int mismatches = 0;
    int warning_mismatches = 0;
    for (int i = 0; i < 3000; ++i) {
        const bool killing = (i % 2) == 0;
        // One update per pace interval from this key, so none is held.
        SetMockTime(now + int64_t{i} * CSporkManager::SPORK_UPDATE_INTERVAL_SECONDS);
        Process(SignedSpork(ID_SMSG_NET, killing ? kill : 0, now - 4000 + i, keyA));
        // Once ProcessSpork has returned, every later refresh reads this message.
        if (IsKilled(bit::SMSG_NET_SHOW) != killing) ++mismatches;
        // The warning text is published in the same order as the masks.
        if ((GetWarnings(true).find("SMSG_NET.show") != std::string::npos) != killing) ++warning_mismatches;
    }
    stop.store(true);
    for (auto& t : refreshers) t.join();
    BOOST_CHECK_EQUAL(mismatches, 0);
    BOOST_CHECK_EQUAL(warning_mismatches, 0);
    BOOST_CHECK_EQUAL(json_mismatches.load(), 0);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW)); // last message is a lift
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(unknown_spork_ids_dropped_without_ban, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // IDs outside sporkDefs and 10100..10199: not stored, not relayed, no ban,
    // remembered so announcements are not fetched again.
    for (const int32_t id : {12345, 10200, 10099, -1, 0}) {
        const CSporkMessage m = SignedSpork(id, 1, now, keyA);
        Process(m);
        BOOST_CHECK(!sporkManager->GetSporkByHash(m.GetHash()));
        BOOST_CHECK(sporkManager->HaveSporkHash(m.GetHash()));
        BOOST_CHECK(sporkManager->GetSporkMessagesInRange(id, id).empty());
    }
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
    BOOST_CHECK(!CSporkManager::IsKnownSporkId(SporkId(12345)));
    BOOST_CHECK(CSporkManager::IsKnownSporkId(SPORK_2_INSTANTSEND_ENABLED));
    BOOST_CHECK(CSporkManager::IsKnownSporkId(SporkId(10150)));
    BOOST_CHECK(CSporkManager::IsKnownSporkId(SporkId(SPORK_ID_VETO)));

    // The node's own signer refuses them too.
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    std::string err;
    BOOST_CHECK(!sporkManager->SignSpork(SporkId(12345), 1, err));
    BOOST_CHECK(!err.empty());

    // Junk from a peer without a key is still punished, whatever the ID or time:
    // the signer is checked before those drops.
    Process(SignedSpork(12346, 1, now, keyUnknown));
    BOOST_CHECK_EQUAL(Misbehavior(), 100);
}

BOOST_FIXTURE_TEST_CASE(far_future_junk_from_unknown_signer_punished, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // From an active key: dropped, no ban (see future_dated_kill_spork_held_without_ban).
    Process(SignedSpork(ID_SMSG_NET, 0, now + CSporkManager::SPORK_MAX_FUTURE_SECONDS + 1, keyA));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
    // From no key: banned as before.
    Process(SignedSpork(ID_SMSG_NET, 0, now + CSporkManager::SPORK_MAX_FUTURE_SECONDS + 1, keyUnknown));
    BOOST_CHECK_EQUAL(Misbehavior(), 100);
}

BOOST_FIXTURE_TEST_CASE(replaced_message_hash_pruned, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const CSporkMessage m1 = SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, Kill({bit::TROLLBOX_SEND}), now - 2, keyA);
    const CSporkMessage m2 = SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now - 1, keyA);
    const CSporkMessage b1 = SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now - 5, keyB);
    Process(m1);
    Process(b1);
    BOOST_CHECK(sporkManager->GetSporkByHash(m1.GetHash()).has_value());
    Process(m2);
    // One message per (spork, key): the replaced one is no longer served...
    BOOST_CHECK(!sporkManager->GetSporkByHash(m1.GetHash()));
    BOOST_CHECK(sporkManager->GetSporkByHash(m2.GetHash()).has_value());
    BOOST_CHECK(sporkManager->GetSporkByHash(b1.GetHash()).has_value()); // other key untouched
    // ... and not fetched again.
    BOOST_CHECK(sporkManager->HaveSporkHash(m1.GetHash()));
    Process(m1);
    BOOST_CHECK(!sporkManager->GetSporkByHash(m1.GetHash()));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(sporks_dat_from_older_build_pruned, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // An older build kept superseded messages in mapSporksByHash and stored any ID.
    const CSporkMessage old_msg = SignedSpork(SPORK_OMEGA_KILL_ROOMS, Kill({bit::ROOMS_CREATE}), now - 10, keyA);
    const CSporkMessage cur_msg = SignedSpork(SPORK_OMEGA_KILL_ROOMS, 0, now - 5, keyA);
    const CSporkMessage unknown = SignedSpork(12345, 1, now, keyA);
    std::unordered_map<uint256, CSporkMessage, StaticSaltedHasher> by_hash;
    std::unordered_map<SporkId, std::map<CKeyID, CSporkMessage>> active;
    for (const auto* m : {&old_msg, &cur_msg, &unknown}) by_hash[m->GetHash()] = *m;
    active[SPORK_OMEGA_KILL_ROOMS][keyA.GetPubKey().GetID()] = cur_msg;
    active[SporkId(12345)][keyA.GetPubKey().GetID()] = unknown;
    CDataStream ds(SER_DISK, CLIENT_VERSION);
    ds << std::string("CSporkManager-Version-2") << by_hash << active;
    ds >> *sporkManager;
    sporkManager->CheckAndRemove();
    BOOST_CHECK(sporkManager->GetSporkByHash(cur_msg.GetHash()).has_value());
    BOOST_CHECK(!sporkManager->GetSporkByHash(old_msg.GetHash()));
    BOOST_CHECK(!sporkManager->GetSporkByHash(unknown.GetHash()));
    BOOST_CHECK(sporkManager->GetSporkMessagesInRange(12345, 12345).empty());
    BOOST_CHECK_EQUAL(sporkManager->GetSporkMessagesInRange(SPORK_OMEGA_KILL_ROOMS, SPORK_OMEGA_KILL_ROOMS).size(), 1U);
}

BOOST_FIXTURE_TEST_CASE(fast_updates_from_one_key_are_paced, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    const int64_t kill = Kill({bit::SMSG_NET_SHOW});
    // A burst of SPORK_UPDATE_BURST is stored at once.
    for (int i = 0; i < CSporkManager::SPORK_UPDATE_BURST; ++i) {
        Process(SignedSpork(ID_SMSG_NET, (i % 2) ? 0 : kill, now - 100 + i, keyA));
    }
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW)); // third message (i = 2) is a kill
    // The next ones from the same key are held: newest only, no ban.
    const CSporkMessage held1 = SignedSpork(ID_SMSG_NET, 0, now - 50, keyA);
    const CSporkMessage held2 = SignedSpork(ID_SMSG_NET, 0, now - 40, keyA);
    Process(held1);
    Process(held2);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(!sporkManager->GetSporkByHash(held2.GetHash()));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // Other keys and other sporks have their own pace.
    Process(SignedSpork(ID_SMSG_NET, Kill({bit::SMSG_NET_HAVE}), now, keyB));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_HAVE));
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, Kill({bit::TROLLBOX_SEND}), now, keyA));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));

    // Before the interval: still held.
    SetMockTime(now + CSporkManager::SPORK_UPDATE_INTERVAL_SECONDS - 1);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    // One interval later the newest held message is accepted.
    SetMockTime(now + CSporkManager::SPORK_UPDATE_INTERVAL_SECONDS);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK(sporkManager->GetSporkByHash(held2.GetHash()).has_value());
    // The budget refilled by one only: the next update is held again.
    Process(SignedSpork(ID_SMSG_NET, kill, now - 30, keyA));
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_SHOW));

    // The node's own signer is not paced (operator action).
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyB)));
    for (int i = 0; i < 2 * CSporkManager::SPORK_UPDATE_BURST; ++i) {
        BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_QT, (i % 2) ? 0 : Kill({bit::QT_MN_WIZARD}), *connman));
    }
    BOOST_CHECK(!IsKilled(bit::QT_MN_WIZARD));

    // A clock moved back does not stall the bucket or refill it.
    SetMockTime(now - 100);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 1U);
    SetMockTime(now - 100 + CSporkManager::SPORK_UPDATE_INTERVAL_SECONDS);
    sporkManager->ProcessPendingSporks(*connman);
    BOOST_CHECK_EQUAL(sporkManager->PendingSporkCount(), 0U);
    BOOST_CHECK(IsKilled(bit::SMSG_NET_SHOW));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(retired_key_legacy_scheme_no_ban, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // A 0.20.x peer relays a message-scheme spork signed by the retired key.
    auto legacy_signed = [](int32_t id, int64_t value, int64_t t, const CKey& key) {
        const CSporkMessage unsigned_msg(static_cast<SporkId>(id), value, t);
        CHashWriter hw(SER_GETHASH, 0);
        hw << MESSAGE_MAGIC;
        hw << unsigned_msg.GetSignedMessage();
        std::vector<unsigned char> sig;
        BOOST_REQUIRE(key.SignCompact(hw.GetHash(), sig));
        CDataStream ds(SER_NETWORK, PROTOCOL_VERSION);
        ds << unsigned_msg.nSporkID << unsigned_msg.nValue << unsigned_msg.nTimeSigned << sig;
        CSporkMessage m;
        ds >> m;
        return m;
    };
    const CSporkMessage retired = legacy_signed(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyRetired);
    BOOST_CHECK(retired.GetLegacyMessageSignerKeyID() == keyRetired.GetPubKey().GetID());
    BOOST_CHECK(retired.GetSignerKeyID() != keyRetired.GetPubKey().GetID());
    Process(retired);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
    BOOST_CHECK(sporkManager->HaveSporkHash(retired.GetHash()));
    BOOST_CHECK(!sporkManager->GetSporkByHash(retired.GetHash()));

    // An active key under the old scheme is not a valid spork on this network: punished as before.
    Process(legacy_signed(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyA));
    BOOST_CHECK_EQUAL(Misbehavior(), 100);
    BOOST_CHECK(sporkManager->GetSporkMessagesInRange(SPORK_2_INSTANTSEND_ENABLED, SPORK_2_INSTANTSEND_ENABLED).empty());
}

BOOST_FIXTURE_TEST_CASE(offline_sign_then_relay, SporkFixture)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyA)));
    const int64_t kill = Kill({bit::TROLLBOX_SEND});
    std::string err;
    const auto signed_kill = sporkManager->SignSpork(SPORK_OMEGA_KILL_TROLLBOX, kill, err);
    BOOST_REQUIRE_MESSAGE(signed_kill, err);
    BOOST_CHECK(signed_kill->GetSignerKeyID() == keyA.GetPubKey().GetID());
    BOOST_CHECK_EQUAL(signed_kill->nTimeSigned, now);
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND)); // stored on the signing node
    // Invalid values are refused before signing.
    BOOST_CHECK(!sporkManager->SignSpork(SPORK_OMEGA_KILL_TROLLBOX, 1, err));
    BOOST_CHECK(!sporkManager->SignSpork(SPORK_OMEGA_KILL_VETO, int64_t{1} << 48, err)); // wrong epoch

    // The online node: fresh state (it needs no key; this one keeps it unused).
    sporkManager->Clear();
    Refresh();
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK_EQUAL(sporkManager->RelaySignedSpork(*signed_kill, *connman), "");
    BOOST_CHECK(IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK_EQUAL(sporkManager->RelaySignedSpork(*signed_kill, *connman), ""); // relay again: allowed
    BOOST_CHECK(sporkManager->GetSporkByHash(signed_kill->GetHash()).has_value());

    // Refusals, each with a reason.
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now - 1, keyA), *connman).empty()); // older
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now, keyUnknown), *connman).empty());
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now, keyRetired), *connman).empty());
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_QT, 0, now + MAX_FUTURE_SIGNED_SECONDS + 1, keyB), *connman).empty());
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_QT, Kill({bit::QT_MN_WIZARD}, 1), now - 3600, keyB), *connman).empty()); // expired
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_QT, 1, now, keyB), *connman).empty()); // invalid value
    BOOST_CHECK(!sporkManager->RelaySignedSpork(SignedSpork(12345, 1, now, keyB), *connman).empty());
    BOOST_CHECK(!IsKilled(bit::QT_MN_WIZARD));
    // A lift is never refused as expired.
    BOOST_CHECK_EQUAL(sporkManager->RelaySignedSpork(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 0, now + 1, keyA), *connman), "");
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_SEND));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Three keys: 2-of-3 consensus sporks, key veto, freeze bits need two keys.
// Key indices follow configuration order: A = 0, B = 1, C = 2.
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_SUITE(killswitch_veto_tests) // fixture per case: SporkFixture3

BOOST_FIXTURE_TEST_CASE(key_order_is_configuration_order, SporkFixture3)
{
    const auto keys = sporkManager->GetSporkKeyIDs();
    BOOST_REQUIRE_EQUAL(keys.size(), 3U);
    BOOST_CHECK(keys[0] == keyA.GetPubKey().GetID());
    BOOST_CHECK(keys[1] == keyB.GetPubKey().GetID());
    BOOST_CHECK(keys[2] == keyC.GetPubKey().GetID());
    // A repeated address is not added twice.
    BOOST_REQUIRE(sporkManager->SetSporkAddress(EncodeDestination(PKHash(keyB.GetPubKey()))));
    BOOST_CHECK_EQUAL(sporkManager->GetSporkKeyIDs().size(), 3U);
    // 2-of-3 is valid, 1-of-3 is not.
    BOOST_CHECK(!sporkManager->SetMinSporkKeys(1));
    BOOST_CHECK(sporkManager->SetMinSporkKeys(3));
    BOOST_CHECK(sporkManager->SetMinSporkKeys(2));
}

BOOST_FIXTURE_TEST_CASE(consensus_sporks_two_of_three, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    Process(SignedSpork(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyA));
    BOOST_CHECK(!sporkManager->IsSporkActive(SPORK_2_INSTANTSEND_ENABLED));
    Process(SignedSpork(SPORK_2_INSTANTSEND_ENABLED, 0, now, keyC));
    BOOST_CHECK(sporkManager->IsSporkActive(SPORK_2_INSTANTSEND_ENABLED));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(two_other_keys_veto_a_key, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // Thief holding C kills TROLLBOX.store.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, Kill({bit::TROLLBOX_STORE}), now, keyC));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));

    // One veto is not enough.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyA));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));
    // C's own veto of A does not reach the threshold either.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0}), now, keyC));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));

    // B joins: C is vetoed everywhere, fail-open.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyB));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK(GetWarnings(false).find("Kill switch spork key vetoed: 2") != std::string::npos);

    // C re-signs a fresh kill on another group: still nothing.
    Process(SignedSpork(SPORK_OMEGA_KILL_SMSG_NET, Kill({bit::SMSG_NET_ALL}), now + 1, keyC));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));
    // C cannot undo the veto alone (it can only lift its own veto messages).
    Process(SignedSpork(SPORK_ID_VETO, 0, now + 1, keyC));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));

    // The veto has no expiry: 30 days later C's renewed kill is still ignored.
    SetMockTime(now + 30 * 24 * 3600);
    Process(SignedSpork(SPORK_OMEGA_KILL_SMSG_NET, Kill({bit::SMSG_NET_ALL}), now + 30 * 24 * 3600, keyC));
    BOOST_CHECK(!IsKilled(bit::SMSG_NET_ALL));

    // The honest keys still kill normally.
    Process(SignedSpork(SPORK_OMEGA_KILL_QT, Kill({bit::QT_MN_WIZARD}), now + 30 * 24 * 3600, keyA));
    BOOST_CHECK(IsKilled(bit::QT_MN_WIZARD));

    // A lifts its veto: C's live kill applies again at once.
    Process(SignedSpork(SPORK_ID_VETO, 0, now + 30 * 24 * 3600 + 1, keyA));
    BOOST_CHECK(IsKilled(bit::SMSG_NET_ALL));
    BOOST_CHECK(GetWarnings(false).find("vetoed") == std::string::npos);

    const UniValue j = ToJson();
    BOOST_CHECK_EQUAL(find_value(j, "veto_active").get_bool(), true);
    for (const auto& k : find_value(j, "keys").getValues()) BOOST_CHECK(!find_value(k, "vetoed").get_bool());
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(self_bit_ignored_and_invalid_veto, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    Process(SignedSpork(SPORK_OMEGA_KILL_ANCHOR, Kill({bit::ANCHOR_COMMIT}), now, keyA));
    // A names itself and B; C names A. A gets only one vote (C): not vetoed.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0, 1}), now, keyA));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0}), now, keyC));
    BOOST_CHECK(IsKilled(bit::ANCHOR_COMMIT));
    // B also names A: vetoed.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0}), now, keyB));
    BOOST_CHECK(!IsKilled(bit::ANCHOR_COMMIT));

    // An invalid veto (key 3 does not exist) counts as no veto, with a warning.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0, 3}), now + 1, keyB));
    BOOST_CHECK(IsKilled(bit::ANCHOR_COMMIT));
    BOOST_CHECK(GetWarnings(false).find("Invalid kill switch spork value") != std::string::npos);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);

    // sporkupdate refuses invalid vetoes and kill-encoded values on the veto ID.
    BOOST_REQUIRE(sporkManager->SetPrivKey(EncodeSecret(keyB)));
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_VETO, VetoValue({3}), *connman));
    BOOST_CHECK(!sporkManager->UpdateSpork(SPORK_OMEGA_KILL_VETO, *EncodeValue(1, 1), *connman));
    BOOST_REQUIRE(sporkManager->UpdateSpork(SPORK_OMEGA_KILL_VETO, VetoValue({0}), *connman));
    BOOST_CHECK(!IsKilled(bit::ANCHOR_COMMIT));
}

BOOST_FIXTURE_TEST_CASE(freeze_bits_with_three_keys_and_veto, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    // One stolen key cannot freeze wallets.
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, Kill({bit::WALLET_SEND, bit::WALLET_SENDRAW}), now, keyC));
    Process(SignedSpork(SPORK_OMEGA_KILL_APP, Kill({Bit{Group::APP, 0}, Bit{Group::APP, 1}, Bit{Group::APP, 4}}), now, keyC));
    BOOST_CHECK(!IsKilled(bit::WALLET_SEND));
    BOOST_CHECK(!IsKilled(Bit{Group::APP, 0}));  // wallet_send
    BOOST_CHECK(!IsKilled(Bit{Group::APP, 1}));  // escrow
    BOOST_CHECK(IsKilled(Bit{Group::APP, 4}));   // dm_send: ordinary bit, one key

    // Any second key completes the freeze.
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, Kill({bit::WALLET_SEND}), now, keyA));
    BOOST_CHECK(IsKilled(bit::WALLET_SEND));
    BOOST_CHECK(!IsKilled(bit::WALLET_SENDRAW));

    // If A and B veto C, C no longer counts: the freeze drops (A alone).
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyA));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyB));
    BOOST_CHECK(!IsKilled(bit::WALLET_SEND));
    BOOST_CHECK(!IsKilled(Bit{Group::APP, 4}));

    // A and B together can still freeze.
    Process(SignedSpork(SPORK_OMEGA_KILL_WALLET_RPC, Kill({bit::WALLET_SEND}), now, keyB));
    BOOST_CHECK(IsKilled(bit::WALLET_SEND));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(vetoes_bound_to_key_epoch, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    struct EpochReset {
        ~EpochReset() { sporkManager->SetSporkKeyEpoch(0); }
    } epoch_reset;
    sporkManager->SetSporkKeyEpoch(1); // after a key rotation
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, Kill({bit::TROLLBOX_STORE}), now, keyC));
    // Vetoes signed for the previous key set (epoch 0) are stale: ignored, no warning.
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyA));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyB));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK(GetWarnings(false).find("Invalid kill switch spork value") == std::string::npos);
    UniValue j = ToJson();
    BOOST_CHECK_EQUAL(find_value(j, "key_epoch").get_int(), 1);
    BOOST_REQUIRE_EQUAL(find_value(j, "vetoes").size(), 2U);
    for (const auto& v : find_value(j, "vetoes").getValues()) {
        BOOST_CHECK_EQUAL(find_value(v, "state").get_str(), "stale");
        BOOST_CHECK_EQUAL(find_value(v, "epoch").get_int(), 0);
    }
    // Re-signed for epoch 1: C is vetoed.
    const int64_t e1 = int64_t{1} << 48;
    Process(SignedSpork(SPORK_ID_VETO, e1 | VetoValue({2}), now + 1, keyA));
    Process(SignedSpork(SPORK_ID_VETO, e1 | VetoValue({2}), now + 1, keyB));
    BOOST_CHECK(!IsKilled(bit::TROLLBOX_STORE));
    j = ToJson();
    for (const auto& v : find_value(j, "vetoes").getValues()) BOOST_CHECK_EQUAL(find_value(v, "state").get_str(), "active");
    // The epoch alone lifts.
    Process(SignedSpork(SPORK_ID_VETO, e1, now + 2, keyA));
    BOOST_CHECK(IsKilled(bit::TROLLBOX_STORE));
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_FIXTURE_TEST_CASE(vetoed_key_cannot_change_warnings, SporkFixture3)
{
    const int64_t now = 1800000000;
    SetMockTime(now);
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyA));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({2}), now, keyB));
    BOOST_CHECK(GetWarnings(false).find("Kill switch spork key vetoed: 2") != std::string::npos);
    // C, vetoed, signs invalid values: no "invalid value" warning from it.
    Process(SignedSpork(SPORK_OMEGA_KILL_TROLLBOX, 1, now, keyC));
    Process(SignedSpork(SPORK_ID_VETO, VetoValue({0, 7}), now, keyC));
    BOOST_CHECK(GetWarnings(false).find("Invalid kill switch spork value") == std::string::npos);
    // The same from a key that is not vetoed does warn.
    Process(SignedSpork(SPORK_OMEGA_KILL_QT, 1, now, keyA));
    BOOST_CHECK(GetWarnings(false).find("Invalid kill switch spork value") != std::string::npos);
    BOOST_CHECK_EQUAL(Misbehavior(), 0);
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Consensus regression: kills are mempool policy only, blocks stay valid.
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_SUITE(killswitch_block_tests) // fixture per case: TestChain100Setup

BOOST_FIXTURE_TEST_CASE(killed_txs_rejected_by_mempool_accepted_in_block, TestChain100Setup)
{
    KillSwitchReset reset;
    // Kill every named bit locally.
    std::vector<std::string> args;
    for (const auto& def : GetGroupDefs()) {
        for (const auto& b : def.bits) args.push_back("-killswitchforce=" + std::string(def.name) + "." + std::string(b.name));
    }
    std::string error;
    BOOST_REQUIRE_MESSAGE(ApplyArgs(args, error), error);

    // The test transactions are non-standard (huge OP_RETURN). Standardness runs before the
    // kill switch, so turn it off to reach the kill check (as -acceptnonstdtxn=1 would).
    struct RequireStandardGuard {
        const bool saved{fRequireStandard};
        RequireStandardGuard() { fRequireStandard = false; }
        ~RequireStandardGuard() { fRequireStandard = saved; }
    } require_standard_guard;

    const CScript p2pk = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    auto spend = [&](int coinbase_index, const CScript& extra_out) {
        CMutableTransaction tx;
        tx.nVersion = 1;
        tx.vin.resize(1);
        tx.vin[0].prevout = COutPoint(m_coinbase_txns[coinbase_index]->GetHash(), 0);
        tx.vout.resize(2);
        tx.vout[0].nValue = 11 * CENT;
        tx.vout[0].scriptPubKey = p2pk;
        tx.vout[1].nValue = 0;
        tx.vout[1].scriptPubKey = extra_out;
        std::vector<unsigned char> sig;
        const uint256 hash = SignatureHash(p2pk, tx, 0, SIGHASH_ALL, 0, SigVersion::BASE);
        BOOST_REQUIRE(coinbaseKey.Sign(hash, sig));
        sig.push_back((unsigned char)SIGHASH_ALL);
        tx.vin[0].scriptSig = CScript() << sig;
        return tx;
    };

    // A 600-byte push (large_elements) and a >100 kB transaction (big_tx).
    const CMutableTransaction large = spend(0, CScript() << OP_RETURN << std::vector<unsigned char>(600, 0x42));
    const CMutableTransaction big = spend(1, CScript() << OP_RETURN << std::vector<unsigned char>(BIG_TX_KILL_SIZE, 0x43));

    {
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(!AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(large), nullptr, true, 0));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "killswitch-MEMPOOL_SCRIPT.large_elements");
        BOOST_CHECK(state.GetReason() == ValidationInvalidReason::TX_NOT_STANDARD); // never punished
        BOOST_CHECK(IsKillSwitchReject(state.GetRejectReason())); // kept out of recentRejects
        CValidationState state2;
        BOOST_CHECK(!AcceptToMemoryPool(*m_node.mempool, state2, MakeTransactionRef(big), nullptr, true, 0));
        BOOST_CHECK(state2.GetRejectReason() == "killswitch-MEMPOOL_SCRIPT.big_tx" ||
                    state2.GetRejectReason() == "killswitch-MEMPOOL_SCRIPT.large_elements");
    }

    // The same transactions are valid in a block while every bit is killed.
    // One empty block first: coinbase 1 must reach COINBASE_MATURITY, or the
    // block below fails for premature spend instead of testing the kill switch.
    CreateAndProcessBlock({}, p2pk);
    const int height_before = WITH_LOCK(cs_main, return ::ChainActive().Height());
    const CBlock block = CreateAndProcessBlock({large, big}, p2pk);
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), height_before + 1);
        BOOST_CHECK(::ChainActive().Tip()->GetBlockHash() == block.GetHash());
    }

    // Plain blocks keep coming.
    CreateAndProcessBlock({}, p2pk);
    BOOST_CHECK_EQUAL(WITH_LOCK(cs_main, return ::ChainActive().Height()), height_before + 2);
}

BOOST_FIXTURE_TEST_CASE(mempool_kill_removes_pending_transactions, TestChain100Setup)
{
    KillSwitchReset reset;
    struct RequireStandardGuard {
        const bool saved{fRequireStandard};
        RequireStandardGuard() { fRequireStandard = false; }
        ~RequireStandardGuard() { fRequireStandard = saved; }
    } require_standard_guard;

    const CScript p2pk = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    auto spend = [&](int coinbase_index, const CScript& extra_out) {
        CMutableTransaction tx;
        tx.nVersion = 1;
        tx.vin.resize(1);
        tx.vin[0].prevout = COutPoint(m_coinbase_txns[coinbase_index]->GetHash(), 0);
        tx.vout.resize(2);
        tx.vout[0].nValue = 11 * CENT;
        tx.vout[0].scriptPubKey = p2pk;
        tx.vout[1].nValue = 0;
        tx.vout[1].scriptPubKey = extra_out;
        std::vector<unsigned char> sig;
        const uint256 hash = SignatureHash(p2pk, tx, 0, SIGHASH_ALL, 0, SigVersion::BASE);
        BOOST_REQUIRE(coinbaseKey.Sign(hash, sig));
        sig.push_back((unsigned char)SIGHASH_ALL);
        tx.vin[0].scriptSig = CScript() << sig;
        return tx;
    };
    const CMutableTransaction large = spend(0, CScript() << OP_RETURN << std::vector<unsigned char>(600, 0x42));
    const CMutableTransaction plain = spend(1, CScript() << OP_RETURN << std::vector<unsigned char>(10, 0x44));
    CreateAndProcessBlock({}, p2pk); // coinbase 1 reaches COINBASE_MATURITY
    {
        LOCK(cs_main);
        for (const auto* tx : {&large, &plain}) {
            CValidationState state;
            BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(*tx), nullptr, true, 0), state.GetRejectReason());
        }
    }
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 2U);
    MempoolKillScan scan;
    // Nothing killed: nothing removed.
    BOOST_CHECK_EQUAL(RemoveKilledFromMempool(*m_node.mempool, scan), 0U);
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 2U);
    // An unrelated kill removes nothing.
    std::string error;
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=MEMPOOL_SPECIAL.proreg"}, error));
    BOOST_CHECK_EQUAL(RemoveKilledFromMempool(*m_node.mempool, scan), 0U);
    // The matching kill removes only the refused transaction.
    BOOST_REQUIRE(ApplyArgs({"-killswitchforce=MEMPOOL_SCRIPT.large_elements"}, error));
    BOOST_CHECK_EQUAL(RemoveKilledFromMempool(*m_node.mempool, scan), 1U);
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 1U);
    BOOST_CHECK(m_node.mempool->exists(plain.GetHash()));
    BOOST_CHECK(!m_node.mempool->exists(large.GetHash()));
    // While the kill holds, the transaction is refused on the way in.
    {
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(!AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(large), nullptr, true, 0));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "killswitch-MEMPOOL_SCRIPT.large_elements");
    }
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 1U);
}

// The mempool is walked only when the kill state can have left something to
// remove: a newly killed bit, or a lift since the last call. Transactions are
// put in with addUnchecked, past the kill check of AcceptToMemoryPool, so an
// entry that stays shows that no walk took place.
BOOST_FIXTURE_TEST_CASE(mempool_kill_walks_only_when_kill_state_changes, TestChain100Setup)
{
    KillSwitchReset reset;
    CTxMemPool& pool = *m_node.mempool;
    unsigned int n_tx = 0;
    auto make_tx = [&](const CScript& out) {
        CMutableTransaction tx;
        tx.nVersion = 1;
        tx.vin.resize(1);
        tx.vin[0].prevout = COutPoint(InsecureRand256(), n_tx++);
        tx.vout.resize(1);
        tx.vout[0].nValue = 0;
        tx.vout[0].scriptPubKey = out;
        return MakeTransactionRef(tx);
    };
    // Refused by large_elements only (one 600-byte push).
    auto large = [&] { return make_tx(CScript() << OP_RETURN << std::vector<unsigned char>(600, 0x42)); };
    // Refused by big_tx only (over BIG_TX_KILL_SIZE bytes, every push 500 bytes).
    auto big = [&] {
        CScript out = CScript() << OP_RETURN;
        while (out.size() <= BIG_TX_KILL_SIZE) out << std::vector<unsigned char>(500, 0x43);
        return make_tx(out);
    };
    auto inject = [&](const CTransactionRef& tx) {
        LOCK2(cs_main, pool.cs);
        pool.addUnchecked(TestMemPoolEntryHelper().FromTx(tx));
    };
    auto walk = [&](MempoolKillScan& scan) { return RemoveKilledFromMempool(pool, scan); };
    std::string error;
    const std::string LARGE = "-killswitchforce=MEMPOOL_SCRIPT.large_elements";
    const std::string BIG = "-killswitchforce=MEMPOOL_SCRIPT.big_tx";
    MempoolKillScan scan;

    // Nothing killed: no walk.
    const CTransactionRef l1 = large();
    inject(l1);
    BOOST_CHECK_EQUAL(walk(scan), 0U);
    BOOST_CHECK(pool.exists(l1->GetHash()));

    // Engage: one walk.
    BOOST_REQUIRE(ApplyArgs({LARGE}, error));
    BOOST_CHECK_EQUAL(walk(scan), 1U);
    BOOST_CHECK(!pool.exists(l1->GetHash()));

    // Unchanged kill state: no further walk.
    const CTransactionRef l2 = large();
    inject(l2);
    BOOST_CHECK_EQUAL(walk(scan), 0U);
    BOOST_CHECK_EQUAL(walk(scan), 0U);
    BOOST_CHECK(pool.exists(l2->GetHash()));

    // A second bit killed: walks again, with every live bit.
    const CTransactionRef b1 = big();
    inject(b1);
    BOOST_REQUIRE(ApplyArgs({LARGE, BIG}, error));
    BOOST_CHECK_EQUAL(walk(scan), 2U);
    BOOST_CHECK(!pool.exists(l2->GetHash()));
    BOOST_CHECK(!pool.exists(b1->GetHash()));

    // One bit lifted, one still killed: the lift alone triggers a walk.
    BOOST_REQUIRE(ApplyArgs({LARGE}, error));
    const CTransactionRef l3 = large();
    inject(l3);
    BOOST_CHECK_EQUAL(walk(scan), 1U);
    BOOST_CHECK(!pool.exists(l3->GetHash()));

    // Lifted and engaged again between two calls (the same bits as at the last
    // walk): what came in while it was lifted is removed.
    BOOST_REQUIRE(ApplyArgs({}, error));
    const CTransactionRef l4 = large();
    inject(l4);
    BOOST_REQUIRE(ApplyArgs({LARGE}, error));
    BOOST_CHECK_EQUAL(walk(scan), 1U);
    BOOST_CHECK(!pool.exists(l4->GetHash()));
    BOOST_CHECK_EQUAL(walk(scan), 0U);

    // Everything lifted: no walk, entries stay.
    BOOST_REQUIRE(ApplyArgs({}, error));
    const CTransactionRef l5 = large();
    inject(l5);
    BOOST_CHECK_EQUAL(walk(scan), 0U);
    BOOST_CHECK_EQUAL(walk(scan), 0U);
    BOOST_CHECK(pool.exists(l5->GetHash()));

    // Engaged again after a quiet spell: one walk.
    BOOST_REQUIRE(ApplyArgs({LARGE}, error));
    BOOST_CHECK_EQUAL(walk(scan), 1U);
    BOOST_CHECK(!pool.exists(l5->GetHash()));

    // A fresh scan state (as at startup) walks once if anything is killed.
    const CTransactionRef l6 = large();
    inject(l6);
    MempoolKillScan fresh;
    BOOST_CHECK_EQUAL(walk(fresh), 1U);
    BOOST_CHECK(!pool.exists(l6->GetHash()));
}

// Every named bit of both mempool groups is part of the scan state, so a bit
// added to the catalogue later triggers a walk without further changes.
BOOST_FIXTURE_TEST_CASE(mempool_kill_scan_covers_every_mempool_bit, TestChain100Setup)
{
    KillSwitchReset reset;
    const std::array<Group, 2> groups{Group::MEMPOOL_SPECIAL, Group::MEMPOOL_SCRIPT};
    size_t n_bits = 0;
    for (size_t i = 0; i < groups.size(); ++i) {
        const GroupDef& gd = GetGroupDefs()[GroupIndex(groups[i])];
        BOOST_REQUIRE(gd.group == groups[i]);
        for (const BitDef& bd : gd.bits) {
            std::string error;
            BOOST_REQUIRE(ApplyArgs({"-killswitchforce=" + std::string(gd.name) + "." + std::string(bd.name)}, error));
            MempoolKillScan scan;
            RemoveKilledFromMempool(*m_node.mempool, scan);
            for (size_t j = 0; j < groups.size(); ++j) {
                BOOST_CHECK_EQUAL(scan.killed[j], j == i ? uint64_t{1} << bd.index : uint64_t{0});
            }
            ++n_bits;
        }
    }
    BOOST_CHECK_EQUAL(n_bits, 8U); // 6 MEMPOOL_SPECIAL + 2 MEMPOOL_SCRIPT named bits today
}

BOOST_FIXTURE_TEST_CASE(large_elements_not_standard_and_retired_at_end_height, TestChain100Setup)
{
    // 0.21.0: stack items over 520 bytes are never standard, and blocks stop
    // allowing them at nLargeElementsEndHeight (mainnet: the stall-recovery fork).
    // Here a 300-byte push is doubled with OP_CAT inside a P2SH redeem script,
    // so no push anywhere is over 520 bytes.
    KillSwitchReset reset;
    const CScript p2pk = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    const CScript redeem = CScript() << OP_DUP << OP_CAT << OP_SIZE << 600 << OP_EQUALVERIFY << OP_DROP << OP_1;
    const CScript p2sh = GetScriptForDestination(ScriptHash(redeem));
    const CScript small_redeem = CScript() << OP_DUP << OP_CAT << OP_SIZE << 400 << OP_EQUALVERIFY << OP_DROP << OP_1;
    const CScript small_p2sh = GetScriptForDestination(ScriptHash(small_redeem));

    CMutableTransaction fund;
    fund.nVersion = 1;
    fund.vin.resize(1);
    fund.vin[0].prevout = COutPoint(m_coinbase_txns[0]->GetHash(), 0);
    fund.vout.resize(3);
    for (auto& out : fund.vout) out.nValue = 11 * CENT;
    fund.vout[0].scriptPubKey = p2sh;
    fund.vout[1].scriptPubKey = p2sh;
    fund.vout[2].scriptPubKey = small_p2sh;
    {
        std::vector<unsigned char> sig;
        const uint256 hash = SignatureHash(p2pk, fund, 0, SIGHASH_ALL, 0, SigVersion::BASE);
        BOOST_REQUIRE(coinbaseKey.Sign(hash, sig));
        sig.push_back((unsigned char)SIGHASH_ALL);
        fund.vin[0].scriptSig = CScript() << sig;
    }
    CreateAndProcessBlock({fund}, p2pk);

    auto spend = [&](uint32_t n, const CScript& rs, size_t half) {
        CMutableTransaction tx;
        tx.nVersion = 1;
        tx.vin.resize(1);
        tx.vin[0].prevout = COutPoint(fund.GetHash(), n);
        tx.vin[0].scriptSig = CScript() << std::vector<unsigned char>(half, 0x42) << ToByteVector(rs);
        tx.vout.resize(1);
        tx.vout[0].nValue = 10 * CENT;
        tx.vout[0].scriptPubKey = p2pk;
        return tx;
    };
    const CMutableTransaction large_a = spend(0, redeem, 300);
    const CMutableTransaction large_b = spend(1, redeem, 300);
    const CMutableTransaction small_tx = spend(2, small_redeem, 200);

    auto check_refused = [&](const CMutableTransaction& tx) {
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(!AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(tx), nullptr, false, 0));
        BOOST_CHECK_MESSAGE(state.GetRejectReason().rfind("non-mandatory-script-verify-flag", 0) == 0, state.GetRejectReason());
        // Not punished: a 0.20.x peer may still relay it before the fork.
        BOOST_CHECK(state.GetReason() == ValidationInvalidReason::TX_NOT_STANDARD);
        BOOST_CHECK(!m_node.mempool->exists(tx.GetHash()));
    };
    // Never standard, killed or not.
    check_refused(large_a);
    std::string error;
    BOOST_REQUIRE_MESSAGE(ApplyArgs({"-killswitchforce=MEMPOOL_SCRIPT.large_elements"}, error), error);
    check_refused(large_a);
    BOOST_REQUIRE(ApplyArgs({}, error));
    // Items up to 520 bytes built with OP_CAT stay standard.
    {
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK_MESSAGE(AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(small_tx), nullptr, false, 0, /* test_accept= */ true),
                            FormatStateMessage(state));
    }

    // Regtest never ends the large-element rule: still valid in a block.
    const int h0 = WITH_LOCK(cs_main, return ::ChainActive().Height());
    CreateAndProcessBlock({large_a}, p2pk);
    BOOST_CHECK_EQUAL(WITH_LOCK(cs_main, return ::ChainActive().Height()), h0 + 1);

    // End height reached: the same construction makes the block invalid (soft fork).
    auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
    struct Restore {
        Consensus::Params& c;
        const int saved;
        ~Restore() { c.nLargeElementsEndHeight = saved; }
    } restore{consensus, consensus.nLargeElementsEndHeight};
    consensus.nLargeElementsEndHeight = h0 + 2;
    BOOST_CHECK(consensus.LargeElementsActive(h0 + 1));
    BOOST_CHECK(!consensus.LargeElementsActive(h0 + 2));
    const CBlock bad = CreateAndProcessBlock({large_b}, p2pk);
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), h0 + 1);
        BOOST_CHECK(::ChainActive().Tip()->GetBlockHash() != bad.GetHash());
    }
    // Items up to 520 bytes are still fine after the end height.
    CreateAndProcessBlock({small_tx}, p2pk);
    BOOST_CHECK_EQUAL(WITH_LOCK(cs_main, return ::ChainActive().Height()), h0 + 2);
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Testnet signs sporks over GetSignatureHash() (hash scheme).
// ---------------------------------------------------------------------------

namespace {
struct TestnetSetup : public BasicTestingSetup {
    TestnetSetup() : BasicTestingSetup(CBaseChainParams::TESTNET) {}
};
} // namespace

BOOST_AUTO_TEST_SUITE(killswitch_testnet_tests) // fixture per case: TestnetSetup

BOOST_FIXTURE_TEST_CASE(testnet_sporks_are_hash_signed, TestnetSetup)
{
    BOOST_CHECK(CSporkMessage::IsHashSigned());
    const int64_t value = *EncodeValue(uint64_t{1} << 4, 168);
    CSporkMessage m(SPORK_OMEGA_KILL_TROLLBOX, value, 1800000000);
    BOOST_CHECK(m.GetSignedDigest() == m.GetSignatureHash());
    const uint256 d = m.GetSignedDigest();
    // Shared vector with contrib/killswitch/test_verify.py.
    BOOST_CHECK_EQUAL(HexStr(Span<const unsigned char>(d.begin(), d.size())), "cd7fb1b34c27f0da7cb4e278f8acf87c3c47164150c16a26fd4bf9171c6cf25a");
    CKey key;
    key.MakeNewKey(true);
    BOOST_REQUIRE(m.Sign(key));
    CPubKey recovered;
    BOOST_REQUIRE(recovered.RecoverCompact(m.GetSignedDigest(), m.GetSignature()));
    BOOST_CHECK(recovered.GetID() == key.GetPubKey().GetID());
    BOOST_CHECK(m.GetSignerKeyID() == key.GetPubKey().GetID());
}

namespace {
//! Load a chain's spork key set the way init.cpp does; false if init would refuse it.
bool LoadLikeInit(const CChainParams& p, CSporkManager& sm)
{
    for (const auto& a : p.SporkAddresses()) {
        if (!sm.SetSporkAddress(a)) return false;
    }
    sm.SetSporkKeyEpoch(p.SporkKeyEpoch());
    for (const auto& a : p.RetiredSporkAddresses()) {
        if (!sm.SetRetiredSporkAddress(a)) return false;
    }
    return sm.SetMinSporkKeys(p.MinSporkKeys());
}

//! Testnet and devnet: three keys, 2-of-3, the 0.20.x testnet key retired, relay gated as on mainnet.
void CheckTestnetKeySet(const CChainParams& p)
{
    const CPubKey pubs[3] = {
        CPubKey(ParseHex("0272698811bd5e0eb28fe282aca0914c4c44b97eefc83edc05cb9b4cb2388ec6a6")),
        CPubKey(ParseHex("0311379e3744e43bf8fc2272db3ba40abca675f995f638684e5b46445086781e77")),
        CPubKey(ParseHex("03e6522ac5d149c0f08724977013f1f81562de3f824005dc04a79f47f993dd0bab")),
    };
    const char* expected[3] = {"yND1Y1mQcxN4h1gSrgZajPriVvtMgScFJq", "ygeTgEALzt1DjgWckSRvc1r8gg6sKQUPb9",
                               "yMPiCJXtZzqy2tu8VGJU2pbP7W3daqWSzj"};
    const auto& addrs = p.SporkAddresses();
    BOOST_REQUIRE_EQUAL(addrs.size(), 3U);
    for (int i = 0; i < 3; ++i) {
        BOOST_REQUIRE(pubs[i].IsFullyValid());
        BOOST_CHECK(pubs[i].IsCompressed());
        BOOST_CHECK_EQUAL(addrs[i], EncodeDestination(PKHash(pubs[i])));
        BOOST_CHECK_EQUAL(addrs[i], expected[i]);
    }
    BOOST_CHECK_EQUAL(p.MinSporkKeys(), 2);
    BOOST_CHECK(addrs.size() >= MIN_VETO_KEYS);
    BOOST_REQUIRE_EQUAL(p.RetiredSporkAddresses().size(), 1U);
    BOOST_CHECK_EQUAL(p.RetiredSporkAddresses()[0], "yjPtiKh2uwk3bDutTEA2q9mCtXyiZRWn55");
    BOOST_CHECK_EQUAL(p.SporkMinPeerProtoVersion(), SPORK_KEYS_V2_PROTO_VERSION);
    BOOST_CHECK_EQUAL(p.SporkKeyEpoch(), 0);

    CSporkManager sm;
    BOOST_REQUIRE(LoadLikeInit(p, sm));
    BOOST_CHECK_EQUAL(sm.GetSporkKeyIDs().size(), 3U); // distinct, in order
    for (int i = 0; i < 3; ++i) BOOST_CHECK(sm.GetSporkKeyIDs()[i] == pubs[i].GetID());
    BOOST_CHECK(!sm.SetMinSporkKeys(1)); // no 1-of-3 for consensus sporks
}
} // namespace

// The 0.21.0 test-network spork keys (mainnet is checked in mainnet_spork_keys_set).
BOOST_FIXTURE_TEST_CASE(test_network_spork_keys_set, TestnetSetup)
{
    CheckTestnetKeySet(Params());

    gArgs.SoftSetBoolArg("-devnet", true);
    const auto devnet = CreateChainParams(CBaseChainParams::DEVNET);
    gArgs.ForceRemoveArg("devnet");
    CheckTestnetKeySet(*devnet);

    // Regtest: one key (the functional test framework signs with one -sporkkey), no retired key,
    // relay not gated. The framework's key must be the one in chainparams.
    const auto regtest = CreateChainParams(CBaseChainParams::REGTEST);
    const CPubKey reg_pub(ParseHex("0270134009bbb326427a7da41ca22a6bffe2e681effe258a44e40a26cdf99701dd"));
    BOOST_REQUIRE(reg_pub.IsFullyValid());
    BOOST_REQUIRE_EQUAL(regtest->SporkAddresses().size(), 1U);
    BOOST_CHECK_EQUAL(regtest->SporkAddresses()[0], EncodeDestination(PKHash(reg_pub)));
    BOOST_CHECK_EQUAL(regtest->SporkAddresses()[0], "yf19tKN1yKMKafZ3Kume4ZvShnMoLdcoTA");
    BOOST_CHECK_EQUAL(regtest->MinSporkKeys(), 1);
    BOOST_CHECK(regtest->RetiredSporkAddresses().empty());
    BOOST_CHECK_EQUAL(regtest->SporkMinPeerProtoVersion(), 0);
    CSporkManager reg_sm;
    BOOST_REQUIRE(LoadLikeInit(*regtest, reg_sm));
    BOOST_CHECK(reg_sm.SetPrivKey("cVuxJ3pPqrG2Dc5qnue5sjcf7SqjtnsPonus5f4S4tkmSCipvXG4"));
    BOOST_CHECK(!reg_sm.SetPrivKey("cP4EKFyJsHT39LDqgdcB43Y3YXjNyjb5Fuas1GQSeAtjnZWmZEQK")); // old Dash regtest key

    // No key is shared between mainnet and the test networks (compared by key ID: the address
    // prefixes differ). Mainnet pubkeys as in mainnet_spork_keys_set.
    CSporkManager test_sm;
    BOOST_REQUIRE(LoadLikeInit(Params(), test_sm));
    const std::vector<CKeyID> test_vec = test_sm.GetSporkKeyIDs(); // returns a copy
    std::set<CKeyID> test_ids(test_vec.begin(), test_vec.end());
    BOOST_REQUIRE_EQUAL(test_ids.size(), 3U);
    test_ids.insert(reg_pub.GetID());
    BOOST_CHECK_EQUAL(test_ids.size(), 4U);
    for (const char* hex : {"02328f8aa00ef6b5b63727b0afa8bd252786cf70fe776f1d3d1eb2a034ae51d95a",
                            "022d3be48a8a27e4c753956214a647e64c92b374a84dbee7be19ae5058c5aa4fa8",
                            "031cdc1bff8e2783e8fa3bada972f6c2a66584d5907ec851b846beabd3ab161aa0"}) {
        BOOST_CHECK(!test_ids.count(CPubKey(ParseHex(hex)).GetID()));
    }
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Governance pause (mainnet parameters). CONSENSUS.
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_SUITE(governance_pause_tests) // fixture per case: BasicTestingSetup

BOOST_FIXTURE_TEST_CASE(pause_window, BasicTestingSetup)
{
    Consensus::Params p;
    p.nSuperblockCycle = 35000;
    // not configured: never paused
    BOOST_CHECK(!p.IsSuperblockPaused(0));
    BOOST_CHECK(!p.IsSuperblockPaused(std::numeric_limits<int>::max()));
    BOOST_CHECK(!p.IsGovernanceNetworkPaused(100));

    p.nGovernancePauseHeight = 3580000;
    p.nGovernanceResumeHeight = std::numeric_limits<int>::max();
    BOOST_CHECK(!p.IsSuperblockPaused(3579999)); // historical superblocks stay valid
    BOOST_CHECK(p.IsSuperblockPaused(3580000));
    BOOST_CHECK(p.IsSuperblockPaused(std::numeric_limits<int>::max())); // saturating
    BOOST_CHECK(p.IsGovernanceNetworkPaused(-1));
    BOOST_CHECK(p.IsGovernanceNetworkPaused(3480000));

    // A later release sets the resume height: superblocks one full cycle later.
    p.nGovernanceResumeHeight = 4000000;
    BOOST_CHECK(p.IsSuperblockPaused(4000000 + 35000 - 1));
    BOOST_CHECK(!p.IsSuperblockPaused(4000000 + 35000));
    BOOST_CHECK(p.IsGovernanceNetworkPaused(3999999));
    BOOST_CHECK(!p.IsGovernanceNetworkPaused(4000000));
}

BOOST_FIXTURE_TEST_CASE(large_elements_end_at_mainnet_fork, BasicTestingSetup)
{
    // CONSENSUS: 4096-byte stack items only in [3,200,000, 3,580,000) on mainnet.
    const auto main_params = CreateChainParams(CBaseChainParams::MAIN);
    const Consensus::Params& c = main_params->GetConsensus();
    BOOST_CHECK_EQUAL(c.nLargeElementsHeight, 3200000);
    BOOST_CHECK_EQUAL(c.nLargeElementsEndHeight, c.nPowEmergencyHeight);
    BOOST_CHECK_EQUAL(c.nLargeElementsEndHeight, 3580000);
    BOOST_CHECK(!c.LargeElementsActive(3199999));
    BOOST_CHECK(c.LargeElementsActive(3200000));
    BOOST_CHECK(c.LargeElementsActive(3579999));
    BOOST_CHECK(!c.LargeElementsActive(3580000));
    BOOST_CHECK(!c.LargeElementsActive(std::numeric_limits<int>::max()));
    // Testnet: ends where it started, so never active.
    {
        const auto t = CreateChainParams(CBaseChainParams::TESTNET);
        const Consensus::Params& tc = t->GetConsensus();
        BOOST_CHECK_EQUAL(tc.nLargeElementsEndHeight, tc.nLargeElementsHeight);
        for (const int h : {0, 99, 100, 101, 1000000, std::numeric_limits<int>::max() - 1}) {
            BOOST_CHECK(!tc.LargeElementsActive(h));
        }
    }
    // Regtest keeps the rule (no end height), so the 4096-byte path stays testable.
    {
        const auto r = CreateChainParams(CBaseChainParams::REGTEST);
        BOOST_CHECK_EQUAL(r->GetConsensus().nLargeElementsEndHeight, std::numeric_limits<int>::max());
        BOOST_CHECK(r->GetConsensus().LargeElementsActive(std::numeric_limits<int>::max() - 1));
    }
    // Never standard, so no mempool holds such an item when the rule ends.
    BOOST_CHECK((STANDARD_SCRIPT_VERIFY_FLAGS & SCRIPT_ENABLE_LARGE_ELEMENTS) == 0);
}

BOOST_FIXTURE_TEST_CASE(mainnet_parameters, BasicTestingSetup)
{
    const auto& c = Params().GetConsensus();
    BOOST_CHECK_EQUAL(Params().NetworkIDString(), CBaseChainParams::MAIN);
    // Pause starts with the stall-recovery fork, end of January 2027.
    BOOST_CHECK_EQUAL(c.nPowEmergencyHeight, 3580000);
    BOOST_CHECK_EQUAL(c.nPowEmergencyEnforcementHeight, 3578500);
    BOOST_CHECK_EQUAL(c.nGovernancePauseHeight, c.nPowEmergencyHeight);
    BOOST_CHECK_EQUAL(c.nGovernanceResumeHeight, std::numeric_limits<int>::max());
    BOOST_CHECK(Params().CoinJoinDisabled());
    BOOST_CHECK_EQUAL(Params().MinSporkKeys(), 2);
    BOOST_CHECK_EQUAL(Params().SporkMinPeerProtoVersion(), SPORK_KEYS_V2_PROTO_VERSION);
    BOOST_CHECK(PROTOCOL_VERSION >= SPORK_KEYS_V2_PROTO_VERSION);
    BOOST_CHECK(SPORK_KEYS_V2_PROTO_VERSION >= FORK_3580000_MIN_PROTO_VERSION);
    BOOST_CHECK_EQUAL(Params().RetiredSporkAddresses().size(), 1U);
}

/**
 * The three 0.21.0 mainnet spork keys: valid, distinct, not retired, the expected ones and in the
 * expected order (veto values name keys by index). 2-of-3 for consensus sporks, veto active.
 */
BOOST_FIXTURE_TEST_CASE(mainnet_spork_keys_set, BasicTestingSetup)
{
    const auto& addrs = Params().SporkAddresses();
    BOOST_REQUIRE_EQUAL(addrs.size(), 3U);
    const CPubKey pubs[3] = {
        CPubKey(ParseHex("02328f8aa00ef6b5b63727b0afa8bd252786cf70fe776f1d3d1eb2a034ae51d95a")),
        CPubKey(ParseHex("022d3be48a8a27e4c753956214a647e64c92b374a84dbee7be19ae5058c5aa4fa8")),
        CPubKey(ParseHex("031cdc1bff8e2783e8fa3bada972f6c2a66584d5907ec851b846beabd3ab161aa0")),
    };
    const char* expected[3] = {"ofqW5u6h6cMkgTADPQM4BeiGXEtfKSq482", "oX431wkdnzGDQSDmvvfZbRVDzyD2oJejJV",
                               "oZdVmQQb7cD3wps1c52kdiFsRedUK2XCC2"};
    for (int i = 0; i < 3; ++i) {
        BOOST_REQUIRE(pubs[i].IsFullyValid());
        BOOST_CHECK(pubs[i].IsCompressed());
        BOOST_CHECK_EQUAL(addrs[i], EncodeDestination(PKHash(pubs[i])));
        BOOST_CHECK_EQUAL(addrs[i], expected[i]);
    }
    BOOST_CHECK_EQUAL(Params().MinSporkKeys(), 2); // 2-of-3
    BOOST_CHECK(addrs.size() >= MIN_VETO_KEYS);     // veto active
    // The 0.20.x key stays retired, so peers relaying its sporks are not banned.
    BOOST_REQUIRE_EQUAL(Params().RetiredSporkAddresses().size(), 1U);
    BOOST_CHECK_EQUAL(Params().RetiredSporkAddresses()[0], "oLDnqdsFSFRZCjcBKsz8xeoYCn7SiateZd");
    std::set<CKeyID> ids;
    for (const auto& a : addrs) {
        const CTxDestination dest = DecodeDestination(a);
        const PKHash* pkh = std::get_if<PKHash>(&dest);
        BOOST_CHECK_MESSAGE(pkh != nullptr, "mainnet spork address is not a valid P2PKH address: " + a);
        if (pkh) ids.insert(CKeyID(*pkh));
    }
    BOOST_CHECK_EQUAL(ids.size(), 3U);
    for (const auto& r : Params().RetiredSporkAddresses()) {
        const CTxDestination dest = DecodeDestination(r);
        const PKHash* pkh = std::get_if<PKHash>(&dest);
        BOOST_REQUIRE(pkh);
        BOOST_CHECK(!ids.count(CKeyID(*pkh)));
    }
}

BOOST_FIXTURE_TEST_CASE(superblock_paused_at_mainnet_heights, BasicTestingSetup)
{
    // Superblock heights are multiples of the cycle: 3,570,000 is before the pause
    // (and before the fork), 3,605,000 is the first one inside it.
    BOOST_REQUIRE(CSuperblock::IsValidBlockHeight(3570000));
    BOOST_REQUIRE(CSuperblock::IsValidBlockHeight(3605000));

    CSporkManager sporks; // SPORK_9 not signed: OFF
    CGovernanceManager govman;
    auto connman = std::make_unique<CConnman>(0x1337, 0x1337);
    CMasternodeSync mn_sync(*connman); // not synced: the old "max bounds only" shortcut applies

    auto block_paying = [](CAmount value) {
        CMutableTransaction cb;
        cb.vin.resize(1);
        cb.vin[0].prevout.SetNull();
        cb.vout.resize(1);
        cb.vout[0].nValue = value;
        CBlock block;
        block.vtx.push_back(MakeTransactionRef(cb));
        return block;
    };
    const CAmount reward = 5 * COIN;
    std::string err;

    // Inside the pause: anything above the block reward is refused, synced or not.
    BOOST_CHECK(!IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward + 1), 3605000, reward, err));
    BOOST_CHECK(err.find("superblocks are paused") != std::string::npos);
    BOOST_CHECK(IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward), 3605000, reward, err));
    BOOST_CHECK(!AreSuperblocksEnabled(sporks, 3605000));

    // Before the pause the existing rules are unchanged (unsynced: superblock max bound only).
    const CAmount limit = CSuperblock::GetPaymentsLimit(3570000);
    if (limit > 0) {
        BOOST_CHECK(IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward + 1), 3570000, reward, err));
    }
    BOOST_CHECK(!IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward + limit + 1), 3570000, reward, err));
    BOOST_CHECK(err.find("superblocks are paused") == std::string::npos);

    // Non-superblock heights inside the pause: unchanged block reward rule.
    BOOST_CHECK(!IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward + 1), 3605001, reward, err));
    BOOST_CHECK(IsBlockValueValid(sporks, govman, mn_sync, block_paying(reward), 3605001, reward, err));
}

BOOST_AUTO_TEST_SUITE_END()
