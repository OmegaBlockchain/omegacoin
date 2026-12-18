// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <killswitch.h>

#include <chainparams.h>
#include <key_io.h>
#include <logging.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <spork.h>
#include <streams.h>
#include <sync.h>
#include <timedata.h>
#include <ui_interface.h>
#include <univalue.h>
#include <util/message.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/system.h>
#include <util/time.h>
#include <version.h>
#include <warnings.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <system_error>
#include <thread>

namespace killswitch {

namespace {

struct GroupState {
    std::atomic<uint64_t> net_mask{0};      //!< live network mask, ignores already removed
    std::atomic<int64_t> next_expiry{std::numeric_limits<int64_t>::max()};
};

std::array<GroupState, NUM_GROUPS> g_state;
std::array<std::atomic<uint64_t>, NUM_GROUPS> g_forced{};
//! See LastLift(). Written under g_refresh_mutex: time first, then seq (release).
std::array<std::atomic<uint64_t>, NUM_GROUPS> g_lift_seq{};
std::array<std::atomic<int64_t>, NUM_GROUPS> g_lift_time{};
std::array<std::atomic<uint64_t>, NUM_GROUPS> g_ignored{};
std::atomic<bool> g_network_enabled{DEFAULT_KILLSWITCH};

Mutex g_refresh_mutex;
//! Last published state, to log once per change and never per message.
std::array<uint64_t, NUM_GROUPS> g_last_effective GUARDED_BY(g_refresh_mutex){};
//! Last network-decided mask, before -killswitch=0 and -killswitchignore.
std::array<uint64_t, NUM_GROUPS> g_last_decided GUARDED_BY(g_refresh_mutex){};
std::string g_last_warning GUARDED_BY(g_refresh_mutex);
std::string g_last_vetoed GUARDED_BY(g_refresh_mutex);
//! -alertnotify rate limit: the latest warning text not yet delivered, and when it last ran.
std::string g_alert_pending GUARDED_BY(g_refresh_mutex);
int64_t g_alert_last_run GUARDED_BY(g_refresh_mutex){std::numeric_limits<int64_t>::min()};

uint64_t BitMask(const Bit& b) { return uint64_t{1} << b.index; }

} // namespace

const std::array<GroupDef, NUM_GROUPS>& GetGroupDefs()
{
    static const std::array<GroupDef, NUM_GROUPS> defs{{
        {Group::SMSG_NET, "SMSG_NET", {
            {0, "all"}, {1, "recv_free"}, {2, "recv_paid"}, {3, "inv"}, {4, "show"}, {5, "have"},
            {6, "want"}, {7, "msg"}, {8, "match"}, {9, "peer_control"}, {10, "announce"}}},
        {Group::SMSG_LOCAL, "SMSG_LOCAL", {
            {0, "scan"}, {1, "send"}, {2, "send_anon"}, {3, "import"}, {4, "paid_fund"}, {5, "block_scan"},
            {6, "chain_scan"}, {7, "bucket_scan"}, {8, "zmq_hash"}, {9, "zmq_raw"}, {10, "key_io"},
            {11, "destructive"}, {12, "qt_messages"}, {13, "read"}}},
        {Group::TROLLBOX, "TROLLBOX", {{0, "store"}, {1, "send"}, {2, "paid"}, {3, "list"}}},
        {Group::ROOMS, "ROOMS", {
            {0, "recv_topic"}, {1, "topic_scan"}, {2, "topic_index"}, {3, "getmessages"}, {4, "subscribe"},
            {5, "create"}, {6, "room_read"}}},
        {Group::ANCHOR, "ANCHOR", {{0, "queue"}, {1, "commit"}, {2, "autocommit"}, {3, "verify"}}},
        {Group::P2P_SERVICES, "P2P_SERVICES", {
            {0, "bloom"}, {1, "cfilters"}, {2, "mempool_msg"}, {3, "mnlistdiff"}, {4, "qrotation"}, {5, "legacy_txlock"}}},
        {Group::MEMPOOL_SPECIAL, "MEMPOOL_SPECIAL", {
            {0, "smsg_room"}, {1, "proreg"}, {2, "proupserv"}, {3, "proupreg"}, {4, "prouprev", true}, {5, "mnhf"}}},
        {Group::MEMPOOL_SCRIPT, "MEMPOOL_SCRIPT", {{0, "large_elements"}, {1, "big_tx"}}},
        // Freeze bits (true): need min(FREEZE_MIN_KEYS, n) keys.
        {Group::WALLET_RPC, "WALLET_RPC", {
            {0, "send", true}, {1, "sendraw", true}, {2, "protx", true}, {3, "psbt", true}, {4, "key_io", true}}},
        {Group::QT, "QT", {{0, "update_check"}, {1, "mn_wizard"}, {2, "uri_handler"}}},
        {Group::GATEWAY, "GATEWAY", {
            {0, "send"}, {1, "trollbox_send"}, {2, "new_sessions"}, {3, "ws"}, {4, "pubkey"}, {5, "rooms_read"},
            {6, "messages_read"}, {7, "trollbox_read"}}},
        {Group::APP, "APP", {
            {0, "wallet_send", true}, {1, "escrow", true}, {2, "marketplace_publish"}, {3, "marketplace_browse"}, {4, "dm_send"},
            {5, "dm_read"}, {6, "room_send"}, {7, "room_create"}, {8, "trollbox_read"}, {9, "trollbox_send"},
            {10, "anchor"}, {11, "shared_mode"}, {12, "zmq_push"}}},
    }};
    return defs;
}

std::string BitName(const Bit& b)
{
    const auto& def = GetGroupDefs().at(GroupIndex(b.group));
    for (const auto& bd : def.bits) {
        if (bd.index == b.index) return strprintf("%s.%s", def.name, bd.name);
    }
    return strprintf("%s.%u", def.name, b.index);
}

std::optional<Bit> ParseBitName(std::string_view name)
{
    const size_t dot = name.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size()) return std::nullopt;
    const std::string_view group_name = name.substr(0, dot);
    const std::string_view bit_name = name.substr(dot + 1);
    for (const auto& def : GetGroupDefs()) {
        if (def.name != group_name) continue;
        for (const auto& bd : def.bits) {
            if (bd.name == bit_name) return Bit{def.group, bd.index};
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<KillValue> DecodeValue(int64_t value)
{
    if (value == 0) return KillValue{};
    if (value < 0) return std::nullopt; // bit 63 set
    const uint64_t u = static_cast<uint64_t>(value);
    if ((u >> 56) != 0) return std::nullopt;
    const int ttl = static_cast<int>((u >> MASK_BITS) & 0xFF);
    const uint64_t mask = u & MASK_ALL;
    if (mask == 0) return std::nullopt; // ttl set with an empty mask
    if (ttl < 1 || ttl > MAX_TTL_HOURS) return std::nullopt;
    return KillValue{mask, ttl};
}

std::optional<int64_t> EncodeValue(uint64_t mask, int ttl_hours)
{
    if (mask == 0) return int64_t{0};
    if ((mask & ~MASK_ALL) != 0) return std::nullopt;
    if (ttl_hours < 1 || ttl_hours > MAX_TTL_HOURS) return std::nullopt;
    return static_cast<int64_t>((static_cast<uint64_t>(ttl_hours) << MASK_BITS) | mask);
}

std::optional<int64_t> ExpiryTime(int64_t time_signed, int ttl_hours)
{
    if (ttl_hours < 1 || ttl_hours > MAX_TTL_HOURS) return std::nullopt;
    const int64_t ttl_seconds = int64_t{ttl_hours} * 3600;
    if (time_signed > std::numeric_limits<int64_t>::max() - ttl_seconds) return std::nullopt;
    if (time_signed < std::numeric_limits<int64_t>::min() + ttl_seconds) return std::nullopt;
    return time_signed + ttl_seconds;
}

std::optional<uint8_t> VetoEpoch(int64_t value)
{
    if (value < 0) return std::nullopt;
    const uint64_t u = static_cast<uint64_t>(value);
    if ((u >> 56) != 0) return std::nullopt;
    return static_cast<uint8_t>((u >> MASK_BITS) & 0xFF);
}

std::optional<uint64_t> DecodeVeto(int64_t value, size_t n_keys, uint8_t epoch)
{
    const auto value_epoch = VetoEpoch(value);
    if (!value_epoch || *value_epoch != epoch) return std::nullopt;
    const uint64_t mask = static_cast<uint64_t>(value) & MASK_ALL;
    if (n_keys < MASK_BITS && (mask >> n_keys) != 0) return std::nullopt; // names a key that does not exist
    return mask;
}

std::optional<int64_t> EncodeVeto(uint64_t mask, size_t n_keys, uint8_t epoch)
{
    if ((mask & ~MASK_ALL) != 0) return std::nullopt;
    if (n_keys < MASK_BITS && (mask >> n_keys) != 0) return std::nullopt;
    return static_cast<int64_t>((uint64_t{epoch} << MASK_BITS) | mask);
}

bool IsValidRangeValue(int32_t id, int64_t value, size_t n_keys, uint8_t epoch)
{
    if (id == SPORK_ID_VETO) return DecodeVeto(value, n_keys, epoch).has_value();
    return DecodeValue(value).has_value();
}

bool IsFreezeBit(const Bit& b)
{
    const size_t g = GroupIndex(b.group);
    if (g >= NUM_GROUPS) return false;
    for (const auto& bd : GetGroupDefs()[g].bits) {
        if (bd.index == b.index) return bd.two_keys;
    }
    return false;
}

bool IsKilled(const Bit& b)
{
    const size_t g = GroupIndex(b.group);
    if (g >= NUM_GROUPS || b.index >= MASK_BITS) return false;
    const uint64_t bm = BitMask(b);
    if (g_forced[g].load(std::memory_order_relaxed) & bm) return true;
    if (!(g_state[g].net_mask.load(std::memory_order_acquire) & bm)) return false;
    if (GetAdjustedTime() >= g_state[g].next_expiry.load(std::memory_order_acquire)) {
        Refresh();
    }
    return (g_state[g].net_mask.load(std::memory_order_acquire) & bm) != 0;
}

LiftEvent LastLift(Group group)
{
    const size_t g = GroupIndex(group);
    if (g >= NUM_GROUPS) return {};
    LiftEvent e;
    e.seq = g_lift_seq[g].load(std::memory_order_acquire);
    e.time = g_lift_time[g].load(std::memory_order_relaxed); // this lift's time or a later one's
    return e;
}

bool AnyKilledInGroup(Group group)
{
    const size_t g = GroupIndex(group);
    if (g >= NUM_GROUPS) return false;
    for (const auto& bd : GetGroupDefs()[g].bits) {
        if (IsKilled(Bit{group, bd.index})) return true;
    }
    return false;
}

std::string KilledMessage(const Bit& b)
{
    return "disabled by network kill switch: " + BitName(b);
}

void AddOptions(ArgsManager& argsman)
{
    argsman.AddArg("-killswitch", strprintf("Obey network kill switch sporks (default: %u). With 0, -killswitchforce still applies", DEFAULT_KILLSWITCH), ArgsManager::ALLOW_BOOL, OptionsCategory::OPTIONS);
    argsman.AddArg("-killswitchignore=<group.bit>", "Ignore one network kill switch bit, e.g. SMSG_NET.show (can be specified multiple times)", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-killswitchforce=<group.bit>", "Kill one feature locally with no expiry, e.g. TROLLBOX.send (can be specified multiple times)", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
}

std::string SporkOverrideWarning(const ArgsManager& args, const std::string& network)
{
    if (network != CBaseChainParams::MAIN) return {};
    std::vector<std::string> set;
    for (const char* arg : {"-sporkaddr", "-minsporkkeys"}) {
        if (args.IsArgSet(arg)) set.emplace_back(arg);
    }
    if (set.empty()) return {};
    return strprintf("%s set on mainnet: this node does not use the built-in spork keys and signer threshold, "
                     "so it may apply or ignore sporks (kill switch kills and vetoes included) differently from the rest "
                     "of the network. Remove %s unless you are sure.",
                     Join(set, " and "), set.size() > 1 ? "them" : "it");
}

bool InitFromArgs(const ArgsManager& args, std::string& error)
{
    std::array<uint64_t, NUM_GROUPS> forced{};
    std::array<uint64_t, NUM_GROUPS> ignored{};
    for (const std::string& name : args.GetArgs("-killswitchignore")) {
        const auto b = ParseBitName(name);
        if (!b) {
            error = strprintf("Unknown kill switch bit '%s' in -killswitchignore", name);
            return false;
        }
        ignored[GroupIndex(b->group)] |= BitMask(*b);
    }
    for (const std::string& name : args.GetArgs("-killswitchforce")) {
        const auto b = ParseBitName(name);
        if (!b) {
            error = strprintf("Unknown kill switch bit '%s' in -killswitchforce", name);
            return false;
        }
        forced[GroupIndex(b->group)] |= BitMask(*b);
    }
    for (size_t g = 0; g < NUM_GROUPS; ++g) {
        g_forced[g].store(forced[g]);
        g_ignored[g].store(ignored[g]);
    }
    g_network_enabled.store(args.GetBoolArg("-killswitch", DEFAULT_KILLSWITCH));
    Refresh();
    return true;
}

namespace {

struct SignerEval {
    CKeyID signer;
    CSporkMessage msg;
    std::optional<KillValue> decoded;
    std::optional<int64_t> expiry;
    bool live{false};
};

std::vector<SignerEval> EvaluateSporks(const std::vector<std::pair<CKeyID, CSporkMessage>>& msgs, int64_t now)
{
    std::vector<SignerEval> out;
    out.reserve(msgs.size());
    for (const auto& [signer, msg] : msgs) {
        SignerEval e{signer, msg, DecodeValue(msg.nValue), std::nullopt, false};
        if (e.decoded && e.decoded->mask != 0) {
            e.expiry = ExpiryTime(msg.nTimeSigned, e.decoded->ttl_hours);
            if (!e.expiry) {
                e.decoded = std::nullopt; // overflowing time is treated as invalid
            } else {
                e.live = *e.expiry > now;
            }
        }
        out.push_back(std::move(e));
    }
    return out;
}

using SignerMsgs = std::vector<std::pair<CKeyID, CSporkMessage>>;

struct VetoState {
    std::vector<bool> vetoed;          //!< per key index
    bool invalid_seen{false};
};

/**
 * Keys vetoed by every other key (n >= MIN_VETO_KEYS). Messages from signers
 * outside keys are ignored; a key's bit for itself is ignored. A veto naming
 * another key-set epoch is stale (from before a rotation): ignored, no warning.
 */
VetoState ComputeVetoes(const std::vector<CKeyID>& keys, const SignerMsgs* veto_msgs, uint8_t epoch)
{
    VetoState out;
    out.vetoed.assign(keys.size(), false);
    if (!veto_msgs) return out;
    std::vector<size_t> votes(keys.size(), 0);
    std::vector<bool> invalid_from(keys.size(), false);
    for (const auto& [signer, msg] : *veto_msgs) {
        const auto it = std::find(keys.begin(), keys.end(), signer);
        if (it == keys.end()) continue;
        const size_t self = static_cast<size_t>(it - keys.begin());
        if (const auto e = VetoEpoch(msg.nValue); e && *e != epoch) continue; // stale epoch
        const auto mask = DecodeVeto(msg.nValue, keys.size(), epoch);
        if (!mask) {
            invalid_from[self] = true;
            continue;
        }
        // DecodeVeto keeps the mask within MASK_BITS; never shift past it.
        for (size_t i = 0; i < std::min<size_t>(keys.size(), MASK_BITS); ++i) {
            if (i != self && ((*mask >> i) & 1)) ++votes[i];
        }
    }
    if (keys.size() >= MIN_VETO_KEYS) {
        for (size_t i = 0; i < keys.size(); ++i) {
            out.vetoed[i] = votes[i] >= keys.size() - 1;
        }
    }
    // A vetoed key cannot raise the "invalid value" warning either.
    for (size_t i = 0; i < keys.size(); ++i) {
        if (invalid_from[i] && !out.vetoed[i]) out.invalid_seen = true;
    }
    return out;
}

bool IsVetoed(const std::vector<CKeyID>& keys, const VetoState& veto, const CKeyID& signer)
{
    const auto it = std::find(keys.begin(), keys.end(), signer);
    if (it == keys.end()) return true; // not an active key: never counts
    return veto.vetoed[static_cast<size_t>(it - keys.begin())];
}

uint64_t FreezeMask(const GroupDef& def)
{
    uint64_t m = 0;
    for (const auto& bd : def.bits) {
        if (bd.two_keys) m |= uint64_t{1} << bd.index;
    }
    return m;
}

size_t FreezeKeysNeeded(size_t n_keys) { return std::max<size_t>(1, std::min(FREEZE_MIN_KEYS, n_keys)); }

//! Run -alertnotify for the pending text if the rate limit allows it.
void MaybeRunAlertNotify() EXCLUSIVE_LOCKS_REQUIRED(g_refresh_mutex)
{
    if (g_alert_pending.empty()) return;
    const int64_t now = GetTime();
    if (g_alert_last_run != std::numeric_limits<int64_t>::min() &&
        now - g_alert_last_run < ALERTNOTIFY_MIN_INTERVAL_SECONDS && now >= g_alert_last_run) {
        return; // delivered later by FlushAlertNotify (scheduler)
    }
    const std::string message = std::move(g_alert_pending);
    g_alert_pending.clear();
    g_alert_last_run = now;
#if HAVE_SYSTEM
    std::string cmd = gArgs.GetArg("-alertnotify", "");
    if (cmd.empty()) return;
    // Same quoting as AlertNotify in validation.cpp: strip unsafe characters and single-quote.
    const std::string safe = "'" + SanitizeString(message) + "'";
    ReplaceAll(cmd, "%s", safe);
    try {
        std::thread t(runCommand, cmd);
        t.detach();
    } catch (const std::system_error& e) {
        LogPrintf("killswitch: -alertnotify not run: %s\n", e.what());
    }
#endif
}

/** Queue a kill switch warning for -alertnotify (latest text wins), at most one run per interval. */
void RunAlertNotify(const std::string& message) EXCLUSIVE_LOCKS_REQUIRED(g_refresh_mutex)
{
    g_alert_pending = message;
    MaybeRunAlertNotify();
}

/** What one refresh used and published, for getkillswitch (one consistent view). */
struct RefreshSnapshot {
    std::map<int32_t, SignerMsgs> msgs;
    std::vector<CKeyID> keys;
    uint8_t epoch{0};
    int64_t now{0};
    std::array<uint64_t, NUM_GROUPS> net{};
    std::array<int64_t, NUM_GROUPS> next{};
};

void DoRefresh(RefreshSnapshot* out)
{
    std::vector<std::string> log_lines;
    bool warning_changed = false;
    {
        LOCK(g_refresh_mutex);
        std::string warning;
        // Read the messages under g_refresh_mutex: read outside it, a refresh
        // holding an older read could publish after one holding a newer read.
        // Lock order g_refresh_mutex -> CSporkManager::cs (Refresh is never
        // called with cs held).
        std::map<int32_t, SignerMsgs> msgs;
        std::vector<CKeyID> keys;
        uint8_t epoch{0};
        if (sporkManager) {
            msgs = sporkManager->GetSporkMessagesInRange(SPORK_ID_FIRST, SPORK_ID_RANGE_LAST);
            keys = sporkManager->GetSporkKeyIDs();
            epoch = sporkManager->GetSporkKeyEpoch();
        }
        const int64_t now = GetAdjustedTime();
        const bool network_enabled = g_network_enabled.load();
        std::vector<std::string> killed_names;

        const auto it_veto = msgs.find(SPORK_ID_VETO);
        const VetoState veto = ComputeVetoes(keys, it_veto != msgs.end() ? &it_veto->second : nullptr, epoch);
        bool invalid_seen = veto.invalid_seen;
        std::vector<std::string> vetoed_names;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (veto.vetoed[i]) vetoed_names.push_back(strprintf("%u (%s)", i, EncodeDestination(PKHash(keys[i]))));
        }
        const size_t freeze_keys = FreezeKeysNeeded(keys.size());

        for (size_t g = 0; g < NUM_GROUPS; ++g) {
            const auto& def = GetGroupDefs()[g];
            uint64_t set_once = 0;  // set by at least one counted key
            uint64_t set_twice = 0; // set by at least two counted keys
            int64_t next = std::numeric_limits<int64_t>::max();
            const auto it = msgs.find(SporkIdForGroup(def.group));
            if (it != msgs.end()) {
                for (const auto& e : EvaluateSporks(it->second, now)) {
                    // A vetoed key counts for nothing, not even for the warning text.
                    if (IsVetoed(keys, veto, e.signer)) continue;
                    if (!e.decoded) {
                        invalid_seen = true;
                        continue;
                    }
                    if (!e.live) continue;
                    set_twice |= set_once & e.decoded->mask;
                    set_once |= e.decoded->mask;
                    next = std::min(next, *e.expiry);
                }
            }
            const uint64_t freeze = FreezeMask(def);
            uint64_t mask = (set_once & ~freeze) | ((freeze_keys >= 2 ? set_twice : set_once) & freeze);
            const uint64_t decided = mask; // what peers that follow the network apply
            if (!network_enabled) mask = 0;
            mask &= ~g_ignored[g].load();
            // Keyed on the network's decision, not the local mask, so a kill that
            // is live only on the network still gets its expiry refresh (and lift).
            if (decided == 0) next = std::numeric_limits<int64_t>::max();

            // Store expiry before the mask so a reader that sees the new mask
            // never pairs it with a stale, already-passed expiry.
            g_state[g].next_expiry.store(next, std::memory_order_release);
            g_state[g].net_mask.store(mask, std::memory_order_release);
            if (out) {
                out->net[g] = mask;
                out->next[g] = next;
            }

            const uint64_t effective = mask | g_forced[g].load();
            // A lift here, or on the network while ignored here (peers dropped
            // this node's traffic). Recorded after the mask is published.
            if ((g_last_effective[g] & ~effective) || (g_last_decided[g] & ~decided)) {
                g_lift_time[g].store(GetTime(), std::memory_order_relaxed);
                g_lift_seq[g].fetch_add(1, std::memory_order_release);
            }
            g_last_decided[g] = decided;
            if (effective != g_last_effective[g]) {
                log_lines.push_back(strprintf("killswitch: %s mask %012x -> %012x (network %012x, forced %012x, ignored %012x)",
                                              def.name, g_last_effective[g], effective, mask, g_forced[g].load(), g_ignored[g].load()));
                g_last_effective[g] = effective;
            }
            for (uint8_t i = 0; i < MASK_BITS; ++i) {
                if (effective & (uint64_t{1} << i)) killed_names.push_back(BitName(Bit{def.group, i}));
            }
        }

        if (!killed_names.empty()) {
            warning = "Network kill switch active: " + Join(killed_names, ", ");
        }
        if (const std::string vetoed = Join(vetoed_names, ", "); vetoed != g_last_vetoed) {
            log_lines.push_back(strprintf("killswitch: vetoed keys [%s] -> [%s]", g_last_vetoed, vetoed));
            g_last_vetoed = vetoed;
        }
        if (!vetoed_names.empty()) {
            warning += std::string(warning.empty() ? "" : ". ") + "Kill switch spork key vetoed: " + Join(vetoed_names, ", ");
        }
        if (invalid_seen) {
            warning += std::string(warning.empty() ? "" : ". ") + "Invalid kill switch spork value ignored";
        }
        if (warning != g_last_warning) {
            g_last_warning = warning;
            warning_changed = true;
            // Published under g_refresh_mutex: published outside it, a refresh
            // holding an older text could overwrite a newer one. Lock order
            // g_refresh_mutex -> g_warnings_mutex / cs_args (both leaf locks).
            SetKillSwitchWarning(warning);
            if (!warning.empty()) {
                RunAlertNotify(warning);
            } else {
                g_alert_pending.clear(); // nothing left to report
            }
        }
        if (out) {
            out->msgs = std::move(msgs);
            out->keys = std::move(keys);
            out->epoch = epoch;
            out->now = now;
        }
    }

    for (const auto& line : log_lines) {
        LogPrintf("%s\n", line);
    }
    // Only tells listeners to re-read GetWarnings(), so it may run outside the lock.
    if (warning_changed) uiInterface.NotifyAlertChanged();
}

} // namespace

void Refresh()
{
    DoRefresh(nullptr);
}

void RefreshIfExpired()
{
    const int64_t now = GetAdjustedTime();
    for (const auto& s : g_state) {
        if (now >= s.next_expiry.load(std::memory_order_acquire)) {
            Refresh();
            break;
        }
    }
    // Deliver a warning held back by the -alertnotify rate limit.
    LOCK(g_refresh_mutex);
    MaybeRunAlertNotify();
}

namespace {

struct RpcEntry {
    std::string_view method;
    Bit bit;
};

const std::vector<RpcEntry>& RpcTable()
{
    static const std::vector<RpcEntry> table{
        // SMSG_LOCAL
        {"smsgsend", bit::SMSG_LOCAL_SEND},
        {"smsgsendanon", bit::SMSG_LOCAL_SEND_ANON},
        {"smsgimport", bit::SMSG_LOCAL_IMPORT},
        {"smsgfund", bit::SMSG_LOCAL_PAID_FUND},
        {"smsgscanchain", bit::SMSG_LOCAL_CHAIN_SCAN},
        {"smsgscanbuckets", bit::SMSG_LOCAL_BUCKET_SCAN},
        {"smsgimportprivkey", bit::SMSG_LOCAL_KEY_IO},
        {"smsgdumpprivkey", bit::SMSG_LOCAL_KEY_IO},
        {"smsgremoveprivkey", bit::SMSG_LOCAL_KEY_IO},
        {"smsgpurge", bit::SMSG_LOCAL_DESTRUCTIVE},
        {"smsgclearbuckets", bit::SMSG_LOCAL_DESTRUCTIVE},
        {"smsginbox", bit::SMSG_LOCAL_READ}, // mode "clear" also needs SMSG_LOCAL.destructive
        {"smsgoutbox", bit::SMSG_LOCAL_READ}, // mode "clear" also needs SMSG_LOCAL.destructive
        {"smsgview", bit::SMSG_LOCAL_READ},
        {"smsg", bit::SMSG_LOCAL_READ}, // one message by id; its "delete" option also needs SMSG_LOCAL.destructive
        // TROLLBOX
        {"trollboxsend", bit::TROLLBOX_SEND},
        {"trollboxlist", bit::TROLLBOX_LIST},
        // ROOMS
        {"smsggetmessages", bit::ROOMS_GETMESSAGES},
        {"smsgsubscribe", bit::ROOMS_SUBSCRIBE},
        {"smsgunsubscribe", bit::ROOMS_SUBSCRIBE},
        {"smsgjoinroom", bit::ROOMS_SUBSCRIBE},
        {"smsgcreateroom", bit::ROOMS_CREATE},
        {"smsglistrooms", bit::ROOMS_ROOM_READ},
        {"smsggetroominfo", bit::ROOMS_ROOM_READ},
        // Room names: the RPCs only. Nothing pauses the name index (see reserved ROOMS bit 7).
        {"smsgregistername", bit::ROOMS_CREATE},
        {"smsgupdatename", bit::ROOMS_CREATE},
        {"smsgadminname", bit::ROOMS_CREATE},
        {"smsgnameinfo", bit::ROOMS_ROOM_READ},
        {"smsglistnames", bit::ROOMS_ROOM_READ},
        // ANCHOR
        {"anchormsg", bit::ANCHOR_QUEUE},
        {"anchorcommit", bit::ANCHOR_COMMIT},
        {"verifymsg", bit::ANCHOR_VERIFY},
        {"getmsgproof", bit::ANCHOR_VERIFY},
        // WALLET_RPC
        {"sendtoaddress", bit::WALLET_SEND},
        {"sendmany", bit::WALLET_SEND},
        {"instantsendtoaddress", bit::WALLET_SEND},
        {"sendrawtransaction", bit::WALLET_SENDRAW},
        {"walletprocesspsbt", bit::WALLET_PSBT},
        {"walletcreatefundedpsbt", bit::WALLET_PSBT},
        {"importprivkey", bit::WALLET_KEY_IO},
        {"importwallet", bit::WALLET_KEY_IO},
        {"importelectrumwallet", bit::WALLET_KEY_IO},
        {"importmulti", bit::WALLET_KEY_IO},
        {"importaddress", bit::WALLET_KEY_IO},
        {"importpubkey", bit::WALLET_KEY_IO},
        {"importprunedfunds", bit::WALLET_KEY_IO},
        {"upgradetohd", bit::WALLET_KEY_IO},
        {"dumpprivkey", bit::WALLET_KEY_IO},
        {"dumpwallet", bit::WALLET_KEY_IO},
        {"dumphdinfo", bit::WALLET_KEY_IO},
    };
    return table;
}

bool StartsWith(std::string_view s, std::string_view prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

} // namespace

std::optional<Bit> RpcKillBit(const std::string& method, const UniValue& params)
{
    if (method == "protx") {
        // Only the write subcommands; protx list/info/diff stay available.
        if (!params.isArray() || params.size() < 1 || !params[0].isStr()) return std::nullopt;
        const std::string& sub = params[0].get_str();
        if (StartsWith(sub, "register") || StartsWith(sub, "update_") || sub == "revoke") {
            return bit::WALLET_PROTX;
        }
        return std::nullopt;
    }
    for (const auto& e : RpcTable()) {
        if (e.method == method) return e.bit;
    }
    return std::nullopt;
}

namespace {

//! The argument the handler will see at position pos. Named arguments are
//! still an object here (they become positional after this check); a name
//! given twice keeps its last value, as in that conversion.
const UniValue& HandlerArg(const UniValue& params, size_t pos, const std::string& name)
{
    if (params.isArray()) return params[pos];
    if (params.isObject()) {
        const auto& keys = params.getKeys();
        const auto& values = params.getValues();
        for (size_t i = keys.size(); i-- > 0;) {
            if (keys[i] == name) return values[i];
        }
    }
    return NullUniValue;
}

//! Argument-dependent deletes: they also need SMSG_LOCAL.destructive.
bool IsSmsgDestructiveCall(const std::string& method, const UniValue& params)
{
    if (method == "smsg") { // smsg "msgid" {"delete": true}
        const UniValue& options = HandlerArg(params, 1, "options");
        if (!options.isObject()) return false;
        const UniValue& del = find_value(options, "delete");
        return del.isBool() && del.get_bool();
    }
    if (method == "smsginbox" || method == "smsgoutbox") { // mode "clear" deletes every message
        const UniValue& mode = HandlerArg(params, 0, "mode");
        return mode.isStr() && mode.get_str() == "clear";
    }
    return false;
}

} // namespace

void CheckRpc(const std::string& method, const UniValue& params)
{
    const auto b = RpcKillBit(method, params);
    if (b && IsKilled(*b)) {
        throw JSONRPCError(RPC_MISC_ERROR, KilledMessage(*b));
    }
    if (IsKilled(bit::SMSG_LOCAL_DESTRUCTIVE) && IsSmsgDestructiveCall(method, params)) {
        throw JSONRPCError(RPC_MISC_ERROR, KilledMessage(bit::SMSG_LOCAL_DESTRUCTIVE));
    }
}

std::vector<std::string> RpcKillTableMethods()
{
    std::vector<std::string> out;
    for (const auto& e : RpcTable()) out.emplace_back(e.method);
    out.emplace_back("protx");
    return out;
}

const std::vector<std::string_view>& NeverDisableP2P()
{
    static const std::vector<std::string_view> list{
        "version", "verack", "ping", "pong", "addr", "addrv2", "sendaddrv2", "getaddr", "inv", "getdata",
        "notfound", "tx", "block", "cmpctblock", "getblocktxn", "blocktxn", "headers", "getheaders",
        "headers2", "getheaders2", "sendheaders", "sendheaders2", "sendcmpct", "getblocks", "spork",
        "getsporks", "mnauth", "ssc", "clsig", "islock", "isdlock",
        // LLMQ (q*) messages
        "qsendrecsigs", "qcontrib", "qcomplaint", "qjustify", "qpcommit", "qwatch", "qsigsesann",
        "qsigsinv", "qgetsigs", "qbsigs", "qsigrec", "qsigshare", "qgetdata", "qdata", "qfcommit",
    };
    return list;
}

const std::vector<std::string_view>& NeverDisableRPC()
{
    static const std::vector<std::string_view> list{
        "getkillswitch", "spork", "sporkupdate", "sporksign", "sporkrelay", "stop", "help", "getblockchaininfo", "getnetworkinfo",
        "getblockcount", "getblocktemplate", "generatetoaddress", "generatetodescriptor", "generateblock",
        "submitblock", "submitheader", "getmininginfo", "prioritisetransaction",
    };
    return list;
}

const std::vector<std::pair<Bit, std::string_view>>& P2PHookTable()
{
    static const std::vector<std::pair<Bit, std::string_view>> table{
        {bit::SMSG_NET_INV, "smsgInv"},
        {bit::SMSG_NET_SHOW, "smsgShow"},
        {bit::SMSG_NET_HAVE, "smsgHave"},
        {bit::SMSG_NET_WANT, "smsgWant"},
        {bit::SMSG_NET_MSG, "smsgMsg"},
        {bit::SMSG_NET_MATCH, "smsgMatch"},
        {bit::SMSG_NET_PEER_CONTROL, "smsgIgnore"},
        {bit::SMSG_NET_PEER_CONTROL, "smsgDisabled"},
        {bit::P2P_BLOOM, "filterload"},
        {bit::P2P_BLOOM, "filteradd"},
        {bit::P2P_BLOOM, "filterclear"},
        {bit::P2P_CFILTERS, "getcfilters"},
        {bit::P2P_CFILTERS, "getcfheaders"},
        {bit::P2P_CFILTERS, "getcfcheckpt"},
        {bit::P2P_MEMPOOL_MSG, "mempool"},
        {bit::P2P_MNLISTDIFF, "getmnlistd"},
        {bit::P2P_QROTATION, "getqrinfo"},
        {bit::P2P_LEGACY_TXLOCK, "ix"},
    };
    return table;
}

namespace {

//! Bytes in signing order (not uint256::GetHex, which reverses them).
std::string BytesHex(const unsigned char* p, size_t n) { return HexStr(Span<const unsigned char>(p, n)); }

/**
 * Everything a client needs to verify msg against its own pinned spork keys,
 * without trusting this node (doc/killswitch.md, "Verifying kill sporks").
 */
UniValue ProofJson(const CSporkMessage& msg)
{
    UniValue p(UniValue::VOBJ);
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << msg;
    const std::vector<unsigned char> raw(ss.begin(), ss.end());
    p.pushKV("raw", HexStr(raw));
    const uint256 digest = msg.GetSignedDigest();
    p.pushKV("sighash", BytesHex(digest.begin(), digest.size()));
    p.pushKV("signature", EncodeBase64(msg.GetSignature()));
    if (!CSporkMessage::IsHashSigned()) p.pushKV("message", msg.GetSignedMessage());
    return p;
}

} // namespace

UniValue ToJson()
{
    // One refresh supplies the messages, keys, time and masks shown below, so
    // the signers and the masks always describe the same state.
    RefreshSnapshot snap;
    DoRefresh(&snap);
    const std::map<int32_t, SignerMsgs>& msgs = snap.msgs;
    const std::vector<CKeyID>& keys = snap.keys;
    const uint8_t epoch = snap.epoch;
    const int64_t now = snap.now;

    const auto it_veto = msgs.find(SPORK_ID_VETO);
    const VetoState veto = ComputeVetoes(keys, it_veto != msgs.end() ? &it_veto->second : nullptr, epoch);
    const size_t freeze_keys = FreezeKeysNeeded(keys.size());

    auto signers_json = [&](const SignerMsgs& v) {
        UniValue arr(UniValue::VARR);
        for (const auto& e : EvaluateSporks(v, now)) {
            UniValue o(UniValue::VOBJ);
            o.pushKV("signer", EncodeDestination(PKHash(e.signer)));
            o.pushKV("vetoed", IsVetoed(keys, veto, e.signer));
            o.pushKV("proof", ProofJson(e.msg));
            o.pushKV("value", e.msg.nValue);
            o.pushKV("value_hex", strprintf("%016x", static_cast<uint64_t>(e.msg.nValue)));
            o.pushKV("time_signed", e.msg.nTimeSigned);
            if (!e.decoded) {
                o.pushKV("state", "invalid");
            } else if (e.decoded->mask == 0) {
                o.pushKV("state", "lifted");
            } else {
                o.pushKV("mask", strprintf("%012x", e.decoded->mask));
                o.pushKV("ttl_hours", e.decoded->ttl_hours);
                o.pushKV("expires", *e.expiry);
                o.pushKV("expires_iso", FormatISO8601DateTime(*e.expiry));
                o.pushKV("state", e.live ? "active" : "expired");
            }
            arr.push_back(o);
        }
        return arr;
    };

    UniValue groups(UniValue::VOBJ);
    for (size_t g = 0; g < NUM_GROUPS; ++g) {
        const auto& def = GetGroupDefs()[g];
        const int32_t id = SporkIdForGroup(def.group);
        const uint64_t net = snap.net[g];
        const uint64_t forced = g_forced[g].load();
        const uint64_t ignored = g_ignored[g].load();
        const int64_t next = snap.next[g];

        UniValue o(UniValue::VOBJ);
        o.pushKV("spork_id", id);
        const auto it = msgs.find(id);
        o.pushKV("signers", it != msgs.end() ? signers_json(it->second) : UniValue(UniValue::VARR));
        o.pushKV("network_mask", strprintf("%012x", net));
        o.pushKV("forced_mask", strprintf("%012x", forced));
        o.pushKV("ignored_mask", strprintf("%012x", ignored));
        o.pushKV("effective_mask", strprintf("%012x", net | forced));
        if (net != 0) o.pushKV("expires", next);

        UniValue bits(UniValue::VARR);
        for (const auto& bd : def.bits) {
            const uint64_t bm = uint64_t{1} << bd.index;
            UniValue b(UniValue::VOBJ);
            b.pushKV("bit", bd.index);
            b.pushKV("name", std::string(bd.name));
            b.pushKV("min_keys", static_cast<uint64_t>(bd.two_keys ? freeze_keys : 1));
            b.pushKV("killed", ((net | forced) & bm) != 0);
            std::string source = "none";
            if (forced & bm) {
                source = "forced";
            } else if (net & bm) {
                source = "network";
            } else if (ignored & bm) {
                source = "ignored";
            }
            b.pushKV("source", source);
            bits.push_back(b);
        }
        o.pushKV("bits", bits);
        groups.pushKV(std::string(def.name), o);
    }

    // Raw report of the rest of the reserved range, so newer client groups work
    // through this daemon without an upgrade.
    UniValue other(UniValue::VOBJ);
    for (const auto& [id, v] : msgs) {
        if (id < SPORK_ID_FIRST + static_cast<int32_t>(NUM_GROUPS) || id == SPORK_ID_VETO) continue;
        other.pushKV(strprintf("%d", id), signers_json(v));
    }

    UniValue keys_json(UniValue::VARR);
    for (size_t i = 0; i < keys.size(); ++i) {
        UniValue k(UniValue::VOBJ);
        k.pushKV("index", static_cast<uint64_t>(i));
        k.pushKV("address", EncodeDestination(PKHash(keys[i])));
        k.pushKV("key_id", BytesHex(keys[i].begin(), keys[i].size()));
        k.pushKV("vetoed", static_cast<bool>(veto.vetoed[i]));
        keys_json.push_back(k);
    }
    UniValue vetoes_json(UniValue::VARR);
    if (it_veto != msgs.end()) {
        for (const auto& [signer, msg] : it_veto->second) {
            UniValue o(UniValue::VOBJ);
            o.pushKV("signer", EncodeDestination(PKHash(signer)));
            o.pushKV("value", msg.nValue);
            o.pushKV("time_signed", msg.nTimeSigned);
            const auto value_epoch = VetoEpoch(msg.nValue);
            const auto mask = DecodeVeto(msg.nValue, keys.size(), epoch);
            UniValue names(UniValue::VARR);
            if (mask) {
                for (size_t i = 0; i < std::min<size_t>(keys.size(), MASK_BITS); ++i) {
                    if ((*mask >> i) & 1) names.push_back(static_cast<uint64_t>(i));
                }
            }
            o.pushKV("keys", names);
            if (value_epoch) o.pushKV("epoch", static_cast<uint64_t>(*value_epoch));
            const bool stale = value_epoch && *value_epoch != epoch;
            o.pushKV("state", stale ? "stale" : !mask ? "invalid" : (*mask == 0 ? "lifted" : "active"));
            o.pushKV("proof", ProofJson(msg));
            vetoes_json.push_back(o);
        }
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("enabled", g_network_enabled.load());
    result.pushKV("adjusted_time", now);
    UniValue signing(UniValue::VOBJ);
    signing.pushKV("network", Params().NetworkIDString());
    signing.pushKV("scheme", CSporkMessage::IsHashSigned() ? "hash" : "message");
    if (!CSporkMessage::IsHashSigned()) signing.pushKV("message_magic", MESSAGE_MAGIC);
    result.pushKV("signing", signing);
    result.pushKV("keys", keys_json);
    result.pushKV("key_epoch", static_cast<uint64_t>(epoch));
    result.pushKV("veto_active", keys.size() >= MIN_VETO_KEYS);
    result.pushKV("vetoes", vetoes_json);
    result.pushKV("groups", groups);
    result.pushKV("unknown", other);
    return result;
}

void ResetForTesting()
{
    for (size_t g = 0; g < NUM_GROUPS; ++g) {
        g_forced[g].store(0);
        g_ignored[g].store(0);
        g_state[g].net_mask.store(0);
        g_state[g].next_expiry.store(std::numeric_limits<int64_t>::max());
    }
    g_network_enabled.store(DEFAULT_KILLSWITCH);
    Refresh();
    // After Refresh, which may record the reset as a lift.
    LOCK(g_refresh_mutex);
    g_last_decided.fill(0);
    for (size_t g = 0; g < NUM_GROUPS; ++g) {
        g_lift_seq[g].store(0);
        g_lift_time[g].store(0);
    }
}

} // namespace killswitch
