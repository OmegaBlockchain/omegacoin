// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_SMSG_ROOMNAMES_H
#define BITCOIN_SMSG_ROOMNAMES_H

#include <amount.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <serialize.h>
#include <uint256.h>

#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

/**
 * Room names (doc/ROOM_NAMES_SPEC.md §2-§6).
 *
 * Index rules only: a deterministic function of chain data. Nothing here
 * takes part in consensus. Pure functions: no I/O, no globals, no locks.
 */
namespace roomnames {

/** Rule parameters (spec §1). Supplied by the caller, never read from globals. */
struct Params {
    int nRoomNamesHeight{0};
    CAmount nRoomNameFee{0};
    CScript budgetScript;
    CScript adminScript;
    int nLease{0};       //!< nRoomNameLease
    int nRenewWindow{0}; //!< nRoomNameRenewWindow
    int nGrace{0};       //!< nRoomNameGrace
};

/** nRoomNamesHeight value meaning "names not active on this network". */
static constexpr int NOT_ACTIVE = std::numeric_limits<int>::max();

/**
 * Fail-closed configuration check. Outside regtest, names may be active only
 * when both the budget and the admin script are set: an empty script is a
 * placeholder. Returns false with a reason if the node must not start.
 */
bool CheckNetworkParams(const Params& params, bool is_regtest, std::string& error);

/**
 * What a node knows about its own sync state when asked to build a name
 * transaction (R, U or A). A node that is behind can show an owned name as
 * free, and the fee would be lost (spec §9.1).
 */
struct SyncState {
    bool initial_block_download{false};
    int tip_height{-1};                 //!< -1: no chain tip
    int best_header_height{-1};         //!< -1: no header
    bool best_header_more_work{false};  //!< the best header has more chain work than the tip
    size_t peers{0};
    int index_height{-1};               //!< the name index's applied height; -1: nothing applied
    bool index_block_is_tip{false};     //!< the name index's applied block is the chain tip itself
};

enum class SyncRefusal {
    NONE,
    INITIAL_BLOCK_DOWNLOAD,
    NO_TIP,
    HEADERS_AHEAD,
    INDEX_NOT_AT_TIP,
    NO_PEERS,
};

/**
 * Whether a name transaction may be built now. Checked in this order: initial
 * block download, a chain tip, no header with more work than the tip, the
 * name index at the tip's height, at least one peer. Returns NONE, or the
 * first refusal with a message for the user.
 *
 * The index is compared by height: callers first wait for the index to be on
 * the active chain (BlockUntilSyncedToCurrentChain), so equal heights mean the
 * same block. An index above the tip (a reorganisation still being processed)
 * is refused as well.
 */
SyncRefusal CheckSync(const SyncState& state, std::string& message);

// Heights alone miss a same-height swap (a reorganisation to another block at
// the tip's height): the index block is also compared with the tip itself.

/** Maximum raw name length in bytes (spec §2.1). */
static constexpr size_t MAX_NAME_BYTES = 64;

/**
 * Normalise a raw name (spec §2.2) and check eligibility (§2.3).
 * Returns the normalised name, or nullopt if the name is ineligible.
 */
std::optional<std::string> Normalise(const std::string& raw);

/**
 * The raw name of a room transaction (spec §2.1): the first push of the
 * single OP_RETURN output. nullopt if there is not exactly one OP_RETURN
 * output, if its first operation after OP_RETURN is not a data push, or if
 * the push is longer than MAX_NAME_BYTES.
 */
std::optional<std::string> ExtractRawName(const CTransaction& tx);

/** Lease state of a name at a height (spec §6). */
enum class State { FREE, OWNED, GRACE };

/** Ownership record for one normalised name. */
struct NameRecord {
    std::string display;               //!< name as written in the room_txid transaction
    uint256 room_txid;                 //!< the room that owns the name
    std::vector<uint8_t> owner_pubkey; //!< 33-byte compressed public key
    uint32_t flags{0};
    uint32_t retention_days{0};
    int32_t reg_height{0};             //!< height of room_txid (registration or admin override)
    int32_t expiry{0};                 //!< E

    SERIALIZE_METHODS(NameRecord, obj)
    {
        READWRITE(obj.display, obj.room_txid, obj.owner_pubkey, obj.flags,
                  obj.retention_days, obj.reg_height, obj.expiry);
    }

    friend bool operator==(const NameRecord& a, const NameRecord& b)
    {
        return a.display == b.display && a.room_txid == b.room_txid &&
               a.owner_pubkey == b.owner_pubkey && a.flags == b.flags &&
               a.retention_days == b.retention_days && a.reg_height == b.reg_height &&
               a.expiry == b.expiry;
    }
};

/** State of a name at height h. A missing record is FREE. */
State GetState(const NameRecord* rec, int h, const Params& params);

/** Classification of a type 8 transaction (spec §3-§5). */
enum class TxKind { PLAIN, REGISTER, UPDATE, ADMIN };

struct ApplyResult {
    TxKind kind{TxKind::PLAIN};
    bool renewed{false}; //!< UPDATE only: the lease was extended
};

/**
 * Normalised name a room transaction refers to, or nullopt if it has no
 * eligible name. Used by callers to load the current record before Apply.
 */
std::optional<std::string> NameOfTx(const CTransaction& tx);

/**
 * Apply one type 8 transaction at height h.
 *
 * @param tx      a transaction with nVersion 3 and nType TRANSACTION_SMSG_ROOM
 *                whose payload parses (the caller filters).
 * @param spent   the outputs spent by tx, spent[i] for tx.vin[i], read from
 *                block undo data (spec §4: never from scriptSig).
 * @param rec     in: the current record for NameOfTx(tx), or nullopt;
 *                out: the new record. Untouched for PLAIN.
 */
ApplyResult ApplyTx(const CTransaction& tx, const std::vector<CTxOut>& spent, int h,
                    const Params& params, std::optional<NameRecord>& rec);

/**
 * Whether a transaction waiting in the mempool, if mined first, would change
 * the outcome of a name transaction about to be built. Anybody can send a room
 * transaction with any name for a small network fee, so only those that take
 * effect under the index rules count.
 *
 * @param planned  what is about to be built: REGISTER, UPDATE or ADMIN.
 *                 REGISTER: a registration that meets every rule, or an override.
 *                 UPDATE: an override, or another update by the owner (nobody
 *                 else can send one): a second renewal would pay for nothing.
 *                 ADMIN: another override.
 * @param waiting  a type 8 transaction with the same normalised name.
 * @param spent    the outputs it spends, spent[i] for waiting.vin[i].
 * @param next     the height of the next block.
 * @param rec      the current record of the name, or nullopt.
 */
bool ChangesOutcome(TxKind planned, const CTransaction& waiting, const std::vector<CTxOut>& spent,
                    int next, const Params& params, std::optional<NameRecord> rec);

/** All name records, keyed by normalised name. */
using NameMap = std::map<std::string, NameRecord>;

/** Undo data for one block: the value of each touched name before the block. */
struct BlockUndo {
    /** (normalised name, had a record before, record before). Block order, first touch only. */
    std::vector<std::pair<std::string, std::pair<bool, NameRecord>>> prev;

    SERIALIZE_METHODS(BlockUndo, obj) { READWRITE(obj.prev); }
};

/** Normalised names touched by the type 8 transactions of a block. */
std::set<std::string> NamesInBlock(const std::vector<CTransactionRef>& vtx);

/**
 * Apply the type 8 transactions of a block in block order.
 *
 * @param spent   spent[i] holds the spent outputs of vtx[i] (empty for the coinbase).
 * @param names   must contain the current record of every name in NamesInBlock(vtx)
 *                that has one; updated in place.
 * @param undo    filled with what DisconnectBlock needs.
 * @return the kind of every transaction in vtx (PLAIN for non type 8).
 */
std::vector<ApplyResult> ConnectBlock(const std::vector<CTransactionRef>& vtx,
                                      const std::vector<std::vector<CTxOut>>& spent,
                                      int h, const Params& params, NameMap& names,
                                      BlockUndo& undo);

/** Restore the records ConnectBlock changed. */
void DisconnectBlock(const BlockUndo& undo, NameMap& names);

} // namespace roomnames

#endif // BITCOIN_SMSG_ROOMNAMES_H
