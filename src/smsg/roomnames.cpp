// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <smsg/roomnames.h>

#include <evo/smsgroomtx.h>
#include <evo/specialtx.h>
#include <hash.h>
#include <script/standard.h>
#include <tinyformat.h>

#include <stdexcept>

namespace roomnames {

namespace {

bool IsLowerAlnum(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

/** Parse the payload of a room transaction. False for anything else. */
bool GetRoomPayload(const CTransaction& tx, CSmsgRoomTx& payload)
{
    if (tx.nVersion != 3 || tx.nType != TRANSACTION_SMSG_ROOM) return false;
    return GetTxPayload(tx.vExtraPayload, payload);
}

/**
 * One output pays at least the fee to budgetScript (spec §3.2, §4).
 * An empty budgetScript (placeholder) never matches: an empty scriptPubKey
 * is anyone-can-spend.
 */
bool PaysFee(const CTransaction& tx, const Params& params)
{
    if (params.budgetScript.empty()) return false;
    for (const CTxOut& out : tx.vout) {
        if (out.scriptPubKey == params.budgetScript && out.nValue >= params.nRoomNameFee) return true;
    }
    return false;
}

/** Some spent output has exactly this scriptPubKey. Empty never matches. */
bool SpendsScript(const std::vector<CTxOut>& spent, const CScript& script)
{
    if (script.empty()) return false;
    for (const CTxOut& out : spent) {
        if (out.scriptPubKey == script) return true;
    }
    return false;
}

/** P2PKH(Hash160(pubkey bytes)) (spec §4.2). Hashes the stored bytes as they are. */
CScript OwnerScript(const std::vector<uint8_t>& owner_pubkey)
{
    return GetScriptForDestination(PKHash(Hash160(owner_pubkey)));
}

} // namespace

SyncRefusal CheckSync(const SyncState& state, std::string& message)
{
    message.clear();
    if (state.initial_block_download) {
        message = "Omega Core is still downloading blocks; names it shows as free may be taken. Try again once it is in sync.";
        return SyncRefusal::INITIAL_BLOCK_DOWNLOAD;
    }
    if (state.tip_height < 0) {
        message = "Omega Core has no chain tip yet. Try again once it is in sync.";
        return SyncRefusal::NO_TIP;
    }
    if (state.best_header_more_work) {
        message = strprintf("Omega Core knows block headers up to height %d but its chain tip is at %d; names it shows as free may be taken. Try again once it is in sync.",
                            state.best_header_height, state.tip_height);
        return SyncRefusal::HEADERS_AHEAD;
    }
    if (state.index_height < state.tip_height) {
        message = strprintf("The room name index is at height %d, below the chain tip at %d; try again shortly.",
                            state.index_height, state.tip_height);
        return SyncRefusal::INDEX_NOT_AT_TIP;
    }
    if (state.index_height > state.tip_height) {
        message = strprintf("The room name index is at height %d, above the chain tip at %d (a reorganisation is being processed); try again shortly.",
                            state.index_height, state.tip_height);
        return SyncRefusal::INDEX_NOT_AT_TIP;
    }
    if (!state.index_block_is_tip) {
        message = strprintf("The room name index is at height %d on a different block from the chain tip (a reorganisation is being processed); try again shortly.",
                            state.index_height);
        return SyncRefusal::INDEX_NOT_AT_TIP;
    }
    if (state.peers == 0) {
        message = "Omega Core has no peers, so it cannot tell whether it is in sync. Try again once it is connected.";
        return SyncRefusal::NO_PEERS;
    }
    return SyncRefusal::NONE;
}

bool CheckNetworkParams(const Params& params, bool is_regtest, std::string& error)
{
    if (is_regtest || params.nRoomNamesHeight == NOT_ACTIVE) return true;
    if (params.budgetScript.empty() || params.adminScript.empty()) {
        error = "room names are set to activate (nRoomNamesHeight) but the budget or admin script is still a placeholder";
        return false;
    }
    return true;
}

std::optional<std::string> Normalise(const std::string& raw)
{
    // 1. Reject any byte >= 0x80.
    for (unsigned char c : raw) {
        if (c >= 0x80) return std::nullopt;
    }

    // 2. ASCII lowercase. 3. '-' and '_' become a space. Nothing else changes:
    // no collapsing, no trimming, no other whitespace.
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c == '-' || c == '_') c = ' ';
        out.push_back(static_cast<char>(c));
    }

    // Eligibility (§2.3): ^[a-z0-9]+( [a-z0-9]+)*$, 1-64 characters. That is:
    // only [a-z0-9] and the space, no leading or trailing space, no two spaces
    // in a row.
    if (out.empty() || out.size() > MAX_NAME_BYTES) return std::nullopt;
    if (out.front() == ' ' || out.back() == ' ') return std::nullopt;
    bool prev_space = false;
    for (unsigned char c : out) {
        if (c == ' ') {
            if (prev_space) return std::nullopt;
            prev_space = true;
        } else if (IsLowerAlnum(c)) {
            prev_space = false;
        } else {
            return std::nullopt;
        }
    }
    return out;
}

std::optional<std::string> ExtractRawName(const CTransaction& tx)
{
    const CScript* script = nullptr;
    for (const CTxOut& out : tx.vout) {
        if (!out.scriptPubKey.empty() && out.scriptPubKey[0] == OP_RETURN) {
            if (script) return std::nullopt; // more than one OP_RETURN output
            script = &out.scriptPubKey;
        }
    }
    if (!script) return std::nullopt;

    CScript::const_iterator pc = script->begin() + 1;
    opcodetype opcode;
    std::vector<unsigned char> data;
    if (!script->GetOp(pc, opcode, data)) return std::nullopt;
    if (opcode > OP_PUSHDATA4) return std::nullopt; // not a data push (OP_1..OP_16 included)
    if (data.size() > MAX_NAME_BYTES) return std::nullopt;
    return std::string(data.begin(), data.end());
}

State GetState(const NameRecord* rec, int h, const Params& params)
{
    if (!rec) return State::FREE;
    const int64_t height = h;
    const int64_t expiry = rec->expiry;
    if (height < expiry) return State::OWNED;
    if (height < expiry + params.nGrace) return State::GRACE;
    return State::FREE;
}

std::optional<std::string> NameOfTx(const CTransaction& tx)
{
    CSmsgRoomTx payload;
    if (!GetRoomPayload(tx, payload)) return std::nullopt;
    const std::optional<std::string> raw = ExtractRawName(tx);
    if (!raw) return std::nullopt;
    return Normalise(*raw);
}

ApplyResult ApplyTx(const CTransaction& tx, const std::vector<CTxOut>& spent, int h,
                    const Params& params, std::optional<NameRecord>& rec)
{
    if (spent.size() != tx.vin.size()) {
        throw std::invalid_argument("roomnames::ApplyTx: spent outputs do not match inputs");
    }

    ApplyResult result;
    CSmsgRoomTx payload;
    if (!GetRoomPayload(tx, payload)) return result;
    if (h < params.nRoomNamesHeight) return result;
    const std::optional<std::string> raw = ExtractRawName(tx);
    if (!raw || !Normalise(*raw)) return result;

    // §5 admin override: any state, no fee.
    if (SpendsScript(spent, params.adminScript)) {
        NameRecord r;
        r.display = *raw;
        r.room_txid = tx.GetHash();
        r.owner_pubkey = payload.vchRoomPubKey;
        r.flags = payload.nFlags;
        r.retention_days = payload.nRetentionDays;
        r.reg_height = h;
        r.expiry = h + params.nLease;
        rec = r;
        result.kind = TxKind::ADMIN;
        return result;
    }

    const State state = GetState(rec ? &*rec : nullptr, h, params);

    if (state != State::FREE) {
        // §4 owner update: condition 2 from the spent outputs only.
        if (!SpendsScript(spent, OwnerScript(rec->owner_pubkey))) {
            return result; // registration attempt on a taken name: plain room
        }
        result.kind = TxKind::UPDATE;
        // Renew. state != FREE already gives h < expiry + grace.
        if (PaysFee(tx, params) && int64_t{h} >= int64_t{rec->expiry} - params.nRenewWindow) {
            rec->expiry += params.nLease;
            result.renewed = true;
        }
        // Settings.
        rec->flags = payload.nFlags;
        rec->retention_days = payload.nRetentionDays;
        // Transfer.
        if (payload.vchRoomPubKey != rec->owner_pubkey) rec->owner_pubkey = payload.vchRoomPubKey;
        return result;
    }

    // §3 registration of a free name.
    if (!PaysFee(tx, params)) return result;
    NameRecord r;
    r.display = *raw;
    r.room_txid = tx.GetHash();
    r.owner_pubkey = payload.vchRoomPubKey;
    r.flags = payload.nFlags;
    r.retention_days = payload.nRetentionDays;
    r.reg_height = h;
    r.expiry = h + params.nLease;
    rec = r;
    result.kind = TxKind::REGISTER;
    return result;
}

bool ChangesOutcome(TxKind planned, const CTransaction& waiting, const std::vector<CTxOut>& spent,
                    int next, const Params& params, std::optional<NameRecord> rec)
{
    const TxKind kind = ApplyTx(waiting, spent, next, params, rec).kind;
    if (planned == TxKind::ADMIN) return kind == TxKind::ADMIN;
    return kind != TxKind::PLAIN;
}

std::set<std::string> NamesInBlock(const std::vector<CTransactionRef>& vtx)
{
    std::set<std::string> names;
    for (const CTransactionRef& tx : vtx) {
        if (std::optional<std::string> name = NameOfTx(*tx)) names.insert(std::move(*name));
    }
    return names;
}

std::vector<ApplyResult> ConnectBlock(const std::vector<CTransactionRef>& vtx,
                                      const std::vector<std::vector<CTxOut>>& spent,
                                      int h, const Params& params, NameMap& names,
                                      BlockUndo& undo)
{
    if (spent.size() != vtx.size()) {
        throw std::invalid_argument("roomnames::ConnectBlock: spent outputs do not match transactions");
    }
    undo.prev.clear();
    std::vector<ApplyResult> results(vtx.size());
    std::set<std::string> touched;

    for (size_t i = 0; i < vtx.size(); ++i) {
        const std::optional<std::string> name = NameOfTx(*vtx[i]);
        if (!name) continue;

        const auto it = names.find(*name);
        const bool had = it != names.end();
        std::optional<NameRecord> rec;
        if (had) rec = it->second;
        const std::optional<NameRecord> before = rec;

        results[i] = ApplyTx(*vtx[i], spent[i], h, params, rec);
        if (results[i].kind == TxKind::PLAIN) continue;

        if (touched.insert(*name).second) {
            undo.prev.emplace_back(*name, std::make_pair(had, had ? *before : NameRecord{}));
        }
        names[*name] = *rec;
    }
    return results;
}

void DisconnectBlock(const BlockUndo& undo, NameMap& names)
{
    for (auto it = undo.prev.rbegin(); it != undo.prev.rend(); ++it) {
        const std::string& name = it->first;
        const bool had = it->second.first;
        if (had) {
            names[name] = it->second.second;
        } else {
            names.erase(name);
        }
    }
}

} // namespace roomnames
