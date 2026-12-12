// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_KILLSWITCH_H
#define BITCOIN_KILLSWITCH_H

/**
 * Network kill switch (SPORK_KILLSWITCH_PLAN.md).
 *
 * Twelve groups, one spork each (IDs 10100..10111, range 10100..10199 reserved).
 * A spork value is one int64:
 *   bits  0..47  kill mask
 *   bits 48..55  ttl in hours, 1..168; expiry = nTimeSigned + ttl * 3600
 *   bits 56..63  must be 0
 *   value 0      nothing killed
 * Invalid values are ignored (treated as 0) and raise a warning.
 *
 * Kill sporks are 1-of-n: the live mask of a group is the OR of the valid,
 * unexpired masks of every spork key that is not vetoed. Expiry is computed
 * per key. Freeze bits (BitDef::two_keys: wallet spending, ProTx revocation,
 * app wallet and escrow) are live only when min(2, n) such keys set them.
 *
 * Veto spork (ID 10199): bits 0..47 name spork keys by index, in configured
 * order (vSporkAddresses / -sporkaddr); bits 48..55 carry the spork key-set
 * epoch (CChainParams::SporkKeyEpoch); bits 56..63 must be 0. No expiry: a
 * veto stays until its signer signs a lift (mask 0, same epoch). A veto from
 * another epoch is ignored without a warning, so a key rotation (which bumps
 * the epoch) voids every earlier veto. With n >= 3 keys, a key named by every
 * other key is vetoed: none of its kill bits apply (fail-open). A key's bit
 * for itself is ignored. With fewer than 3 keys there is no veto.
 *
 * CONSENSUS: IsKilled() must never be called from block or transaction
 * validity code (ConnectBlock, CheckBlock, ContextualCheckBlock*,
 * CheckSpecialTx, ProcessSpecialTxsInBlock, BuildNewListFromBlock,
 * IsBlockValueValid, IsBlockPayeeValid, CSuperblockManager, script flags).
 * A kill only drops, refuses or skips work; it never bans, disconnects or
 * changes stored records.
 */

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class ArgsManager;
class UniValue;

namespace killswitch {

enum class Group : uint8_t {
    SMSG_NET = 0,
    SMSG_LOCAL,
    TROLLBOX,
    ROOMS,
    ANCHOR,
    P2P_SERVICES,
    MEMPOOL_SPECIAL,
    MEMPOOL_SCRIPT,
    WALLET_RPC,
    QT,
    GATEWAY,
    APP,
};

static constexpr size_t NUM_GROUPS = 12;
static constexpr int32_t SPORK_ID_FIRST = 10100;            //!< first group spork
static constexpr int32_t SPORK_ID_RANGE_LAST = 10199;       //!< end of the reserved kill/limit range
static constexpr int32_t SPORK_ID_VETO = SPORK_ID_RANGE_LAST; //!< key veto spork
static constexpr size_t MIN_VETO_KEYS = 3;                  //!< veto needs at least this many spork keys
static constexpr size_t FREEZE_MIN_KEYS = 2;                //!< keys needed for a freeze bit (capped at n)
static constexpr int MAX_TTL_HOURS = 168;
static constexpr int DEFAULT_TTL_HOURS = 168;
static constexpr unsigned int MASK_BITS = 48;
static constexpr uint64_t MASK_ALL = (uint64_t{1} << MASK_BITS) - 1;
static constexpr bool DEFAULT_KILLSWITCH = true;
//! -alertnotify runs for kill switch warnings at most this often; the latest text is delivered.
static constexpr int64_t ALERTNOTIFY_MIN_INTERVAL_SECONDS = 60;
//! Kill sporks signed further ahead of adjusted time than this are dropped
//! without a ban (node policy; all sporks over 2 h ahead are still punished).
static constexpr int64_t MAX_FUTURE_SIGNED_SECONDS = 10 * 60;
//! Prefix of every mempool reject reason produced by a kill.
static constexpr std::string_view REJECT_PREFIX = "killswitch-";
inline bool IsKillSwitchReject(std::string_view reason) { return reason.substr(0, REJECT_PREFIX.size()) == REJECT_PREFIX; }

inline constexpr bool IsKillRangeSporkId(int64_t id) { return id >= SPORK_ID_FIRST && id <= SPORK_ID_RANGE_LAST; }
inline constexpr int32_t SporkIdForGroup(Group g) { return SPORK_ID_FIRST + static_cast<int32_t>(g); }
inline constexpr size_t GroupIndex(Group g) { return static_cast<size_t>(g); }

struct Bit {
    Group group;
    uint8_t index;
};

//! Named bits (§4 of the plan). Reserved bit numbers are not listed.
namespace bit {
// SMSG_NET (10100)
inline constexpr Bit SMSG_NET_ALL{Group::SMSG_NET, 0};
inline constexpr Bit SMSG_NET_RECV_FREE{Group::SMSG_NET, 1};
inline constexpr Bit SMSG_NET_RECV_PAID{Group::SMSG_NET, 2};
inline constexpr Bit SMSG_NET_INV{Group::SMSG_NET, 3};
inline constexpr Bit SMSG_NET_SHOW{Group::SMSG_NET, 4};
inline constexpr Bit SMSG_NET_HAVE{Group::SMSG_NET, 5};
inline constexpr Bit SMSG_NET_WANT{Group::SMSG_NET, 6};
inline constexpr Bit SMSG_NET_MSG{Group::SMSG_NET, 7};
inline constexpr Bit SMSG_NET_MATCH{Group::SMSG_NET, 8};
inline constexpr Bit SMSG_NET_PEER_CONTROL{Group::SMSG_NET, 9};
inline constexpr Bit SMSG_NET_ANNOUNCE{Group::SMSG_NET, 10};
// SMSG_LOCAL (10101)
inline constexpr Bit SMSG_LOCAL_SCAN{Group::SMSG_LOCAL, 0};
inline constexpr Bit SMSG_LOCAL_SEND{Group::SMSG_LOCAL, 1};
inline constexpr Bit SMSG_LOCAL_SEND_ANON{Group::SMSG_LOCAL, 2};
inline constexpr Bit SMSG_LOCAL_IMPORT{Group::SMSG_LOCAL, 3};
inline constexpr Bit SMSG_LOCAL_PAID_FUND{Group::SMSG_LOCAL, 4};
inline constexpr Bit SMSG_LOCAL_BLOCK_SCAN{Group::SMSG_LOCAL, 5};
inline constexpr Bit SMSG_LOCAL_CHAIN_SCAN{Group::SMSG_LOCAL, 6};
inline constexpr Bit SMSG_LOCAL_BUCKET_SCAN{Group::SMSG_LOCAL, 7};
inline constexpr Bit SMSG_LOCAL_ZMQ_HASH{Group::SMSG_LOCAL, 8};
inline constexpr Bit SMSG_LOCAL_ZMQ_RAW{Group::SMSG_LOCAL, 9};
inline constexpr Bit SMSG_LOCAL_KEY_IO{Group::SMSG_LOCAL, 10};
inline constexpr Bit SMSG_LOCAL_DESTRUCTIVE{Group::SMSG_LOCAL, 11};
inline constexpr Bit SMSG_LOCAL_QT_MESSAGES{Group::SMSG_LOCAL, 12};
//! Decrypting stored messages for reading (smsginbox, smsgoutbox, smsgview, Qt inbox,
//! outbox and trollbox views). The receive path is SMSG_LOCAL.scan.
inline constexpr Bit SMSG_LOCAL_READ{Group::SMSG_LOCAL, 13};
// TROLLBOX (10102)
inline constexpr Bit TROLLBOX_STORE{Group::TROLLBOX, 0};
inline constexpr Bit TROLLBOX_SEND{Group::TROLLBOX, 1};
inline constexpr Bit TROLLBOX_PAID{Group::TROLLBOX, 2};
inline constexpr Bit TROLLBOX_LIST{Group::TROLLBOX, 3};
// ROOMS (10103). Bit 7 (room_index) is reserved: the room index is a
// BaseIndex with no catch-up after skipped blocks, so it cannot be paused safely.
inline constexpr Bit ROOMS_RECV_TOPIC{Group::ROOMS, 0};
inline constexpr Bit ROOMS_TOPIC_SCAN{Group::ROOMS, 1};
inline constexpr Bit ROOMS_TOPIC_INDEX{Group::ROOMS, 2};
inline constexpr Bit ROOMS_GETMESSAGES{Group::ROOMS, 3};
inline constexpr Bit ROOMS_SUBSCRIBE{Group::ROOMS, 4};
inline constexpr Bit ROOMS_CREATE{Group::ROOMS, 5};
inline constexpr Bit ROOMS_ROOM_READ{Group::ROOMS, 6};
// ANCHOR (10104)
inline constexpr Bit ANCHOR_QUEUE{Group::ANCHOR, 0};
inline constexpr Bit ANCHOR_COMMIT{Group::ANCHOR, 1};
inline constexpr Bit ANCHOR_AUTOCOMMIT{Group::ANCHOR, 2};
inline constexpr Bit ANCHOR_VERIFY{Group::ANCHOR, 3};
// P2P_SERVICES (10105)
inline constexpr Bit P2P_BLOOM{Group::P2P_SERVICES, 0};
inline constexpr Bit P2P_CFILTERS{Group::P2P_SERVICES, 1};
inline constexpr Bit P2P_MEMPOOL_MSG{Group::P2P_SERVICES, 2};
inline constexpr Bit P2P_MNLISTDIFF{Group::P2P_SERVICES, 3};
inline constexpr Bit P2P_QROTATION{Group::P2P_SERVICES, 4};
inline constexpr Bit P2P_LEGACY_TXLOCK{Group::P2P_SERVICES, 5};
// MEMPOOL_SPECIAL (10106)
inline constexpr Bit MEMPOOL_SMSG_ROOM{Group::MEMPOOL_SPECIAL, 0};
inline constexpr Bit MEMPOOL_PROREG{Group::MEMPOOL_SPECIAL, 1};
inline constexpr Bit MEMPOOL_PROUPSERV{Group::MEMPOOL_SPECIAL, 2};
inline constexpr Bit MEMPOOL_PROUPREG{Group::MEMPOOL_SPECIAL, 3};
inline constexpr Bit MEMPOOL_PROUPREV{Group::MEMPOOL_SPECIAL, 4};
inline constexpr Bit MEMPOOL_MNHF{Group::MEMPOOL_SPECIAL, 5};
// MEMPOOL_SCRIPT (10107). Bits 2 (checkdatasig) and 3 (schnorr) are reserved
// until their policy-only interpreter flag is reviewed (plan §4.8).
inline constexpr Bit MEMPOOL_LARGE_ELEMENTS{Group::MEMPOOL_SCRIPT, 0};
inline constexpr Bit MEMPOOL_BIG_TX{Group::MEMPOOL_SCRIPT, 1};
// WALLET_RPC (10108)
inline constexpr Bit WALLET_SEND{Group::WALLET_RPC, 0};
inline constexpr Bit WALLET_SENDRAW{Group::WALLET_RPC, 1};
inline constexpr Bit WALLET_PROTX{Group::WALLET_RPC, 2};
inline constexpr Bit WALLET_PSBT{Group::WALLET_RPC, 3};
inline constexpr Bit WALLET_KEY_IO{Group::WALLET_RPC, 4};
// QT (10109)
inline constexpr Bit QT_UPDATE_CHECK{Group::QT, 0};
inline constexpr Bit QT_MN_WIZARD{Group::QT, 1};
inline constexpr Bit QT_URI_HANDLER{Group::QT, 2};
} // namespace bit

//! Transactions larger than this are refused by MEMPOOL_SCRIPT.big_tx.
static constexpr unsigned int BIG_TX_KILL_SIZE = 100000;

struct BitDef {
    uint8_t index;
    std::string_view name;
    bool two_keys{false};       //!< freeze bit: needs min(FREEZE_MIN_KEYS, n) keys
};

struct GroupDef {
    Group group;
    std::string_view name;      //!< e.g. "SMSG_NET"
    std::vector<BitDef> bits;   //!< named (non-reserved) bits
};

//! Catalogue of all groups and named bits, in group order.
const std::array<GroupDef, NUM_GROUPS>& GetGroupDefs();

//! "GROUP.bit" for a bit, or "GROUP.<n>" for an unnamed bit.
std::string BitName(const Bit& b);

//! Parse "GROUP.bit". Only named bits are accepted.
std::optional<Bit> ParseBitName(std::string_view name);

struct KillValue {
    uint64_t mask{0};
    int ttl_hours{0};
};

//! Decode a spork value. std::nullopt means invalid (treated as 0).
std::optional<KillValue> DecodeValue(int64_t value);

//! Encode a kill value. std::nullopt when mask/ttl are out of range.
//! mask == 0 encodes to 0 (lift) regardless of ttl.
std::optional<int64_t> EncodeValue(uint64_t mask, int ttl_hours);

//! Expiry time of a decoded non-zero value, std::nullopt on overflow.
std::optional<int64_t> ExpiryTime(int64_t time_signed, int ttl_hours);

//! Encode a veto value: key index mask plus the key-set epoch. std::nullopt when
//! the mask names a key index >= n_keys or is above bit 47.
std::optional<int64_t> EncodeVeto(uint64_t mask, size_t n_keys, uint8_t epoch);

//! Decode a veto value for n spork keys of key-set epoch: the mask of key indices,
//! or std::nullopt when invalid (bits 56..63 set, another epoch, or an index >= n).
std::optional<uint64_t> DecodeVeto(int64_t value, size_t n_keys, uint8_t epoch);

//! The key-set epoch a veto value names (bits 48..55); std::nullopt when bits 56..63 are set.
std::optional<uint8_t> VetoEpoch(int64_t value);

//! True when value is valid for spork id in the kill range (veto or kill encoding).
bool IsValidRangeValue(int32_t id, int64_t value, size_t n_keys, uint8_t epoch);

//! True for a freeze bit (needs more than one key).
bool IsFreezeBit(const Bit& b);

/**
 * Hot path. True when the bit is killed on this node, either by a live network
 * spork (and not ignored locally) or by -killswitchforce. Takes no lock unless
 * the bit is set by the network and its expiry may have passed.
 */
bool IsKilled(const Bit& b);

//! True when any named bit of group is killed on this node (network or forced).
bool AnyKilledInGroup(Group group);

/**
 * Refreshes in which a bit of a group stopped being killed (lift, expiry,
 * veto), here or on the network while -killswitchignore or -killswitch=0 keeps
 * it live here. SMSG uses it to announce its buckets again after kills that
 * dropped traffic.
 */
struct LiftEvent {
    uint64_t seq{0}; //!< number of such refreshes since startup (0: none)
    int64_t time{0}; //!< GetTime() of the last one (may be off if the clock stepped)
};
LiftEvent LastLift(Group group);

//! Error text used by RPCs and refused operations.
std::string KilledMessage(const Bit& b);

/**
 * Parse -killswitch, -killswitchignore and -killswitchforce. Must run before
 * networking starts. Returns false and sets error on an unknown name.
 */
bool InitFromArgs(const ArgsManager& args, std::string& error);

//! Register the command line options.
void AddOptions(ArgsManager& argsman);

/**
 * Startup warning when -sporkaddr or -minsporkkeys is set on mainnet (they
 * replace the built-in spork keys and kill switch threshold); empty otherwise.
 * network is the chain's NetworkIDString().
 */
std::string SporkOverrideWarning(const ArgsManager& args, const std::string& network);

/**
 * Recompute the snapshot from the spork manager. Called after a kill-range
 * spork is accepted or signed, after sporks.dat is loaded, and lazily on expiry.
 */
void Refresh();

/**
 * Refresh when any group's next expiry has passed. Run periodically (scheduler),
 * so expiry also clears warnings, the Qt banner and groups the daemon never
 * checks itself (GATEWAY, APP). Cheap when nothing has expired.
 */
void RefreshIfExpired();

/**
 * RPC kill table. Returns the bit that guards method (with params for
 * subcommand RPCs such as protx), or std::nullopt when the method is never killed.
 */
std::optional<Bit> RpcKillBit(const std::string& method, const UniValue& params);

//! Throws an RPC_MISC_ERROR JSONRPCError when the method is killed.
void CheckRpc(const std::string& method, const UniValue& params);

//! The never-disable lists (plan §6), used by unit tests.
const std::vector<std::string_view>& NeverDisableP2P();
const std::vector<std::string_view>& NeverDisableRPC();

//! P2P message types each SMSG_NET / P2P_SERVICES bit drops (for the never-disable test).
const std::vector<std::pair<Bit, std::string_view>>& P2PHookTable();

//! All RPC method names in the RPC kill table (for the never-disable test).
std::vector<std::string> RpcKillTableMethods();

//! getkillswitch JSON.
UniValue ToJson();

//! Test only: clear overrides and the snapshot.
void ResetForTesting();

} // namespace killswitch

#endif // BITCOIN_KILLSWITCH_H
