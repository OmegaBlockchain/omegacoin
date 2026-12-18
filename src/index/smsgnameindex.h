// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_INDEX_SMSGNAMEINDEX_H
#define BITCOIN_INDEX_SMSGNAMEINDEX_H

#include <index/base.h>
#include <serialize.h>
#include <smsg/roomnames.h>
#include <sync.h>
#include <uint256.h>

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class CBlockIndex;

/** What a room transaction is (doc/TASK_room_names_daemon.md RD-05). */
enum class RoomTxKind : uint8_t {
    ROOM = 0,   //!< a room: registration, or a plain room (duplicate, ineligible, pre-activation)
    UPDATE = 1, //!< an owner update of a name; not a new room
    ADMIN = 2,  //!< an admin override; the name moves to this room
};

/** Per room transaction record. */
struct RoomTxInfo {
    bool has_raw_name{false};
    std::string raw_name;   //!< first push of the OP_RETURN as written (<= 64 bytes, any bytes)
    std::string normalised; //!< N(raw_name), empty if ineligible
    uint8_t kind{0};        //!< RoomTxKind
    int32_t height{0};

    SERIALIZE_METHODS(RoomTxInfo, obj)
    {
        READWRITE(obj.has_raw_name, obj.raw_name, obj.normalised, obj.kind, obj.height);
    }

    friend bool operator==(const RoomTxInfo& a, const RoomTxInfo& b)
    {
        return a.has_raw_name == b.has_raw_name && a.raw_name == b.raw_name &&
               a.normalised == b.normalised && a.kind == b.kind && a.height == b.height;
    }
};

/** Undo record for one block that holds room transactions. */
struct NameIndexUndo {
    uint256 prev_hash;
    int32_t height{0};
    roomnames::BlockUndo names;
    std::vector<uint256> txids; //!< room transactions recorded by the block

    SERIALIZE_METHODS(NameIndexUndo, obj) { READWRITE(obj.prev_hash, obj.height, obj.names, obj.txids); }
};

/**
 * SmsgNameIndex keeps room name ownership (doc/ROOM_NAMES_SPEC.md §2-§6) and
 * a record per room transaction, keyed by normalised name and by txid.
 *
 * Sibling of SmsgRoomIndex, which it does not touch. The name rules are not
 * idempotent (a renewal must count once), so this index commits its state and
 * its own applied tip in one batch, and rewinds with per-block undo records.
 * On any error it disables itself and rebuilds on the next start; it never
 * stops the node.
 */
class SmsgNameIndex final : public BaseIndex
{
protected:
    class DB;

private:
    const std::unique_ptr<DB> m_db;

    mutable Mutex m_mutex;
    bool m_failed GUARDED_BY(m_mutex){false};
    std::string m_fail_reason GUARDED_BY(m_mutex);
    bool m_inject_failure GUARDED_BY(m_mutex){false};
    //! Last block whose effects are in the state (committed or not).
    const CBlockIndex* m_applied GUARDED_BY(m_mutex){nullptr};
    //! Changes not yet committed. nullopt means erase.
    std::map<std::string, std::optional<roomnames::NameRecord>> m_dirty_names GUARDED_BY(m_mutex);
    std::map<uint256, std::optional<RoomTxInfo>> m_dirty_txs GUARDED_BY(m_mutex);
    std::map<uint256, std::optional<NameIndexUndo>> m_dirty_undo GUARDED_BY(m_mutex);
    //! Flush after a block once this many changes are pending (bounds memory between commits).
    size_t m_flush_threshold GUARDED_BY(m_mutex){DEFAULT_FLUSH_THRESHOLD};

    size_t DirtyEntriesLocked() const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    /** Flush if the pending changes reached m_flush_threshold. Takes cs_main, then m_mutex. */
    void MaybeFlush() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    void Fail(const std::string& reason) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    bool PrepareState(std::string& error) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    bool WriteBlockInner(const CBlock& block, const CBlockIndex* pindex, std::string& error) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    bool RewindLocked(const CBlockIndex* from, const CBlockIndex* to, std::string& error) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    bool FlushLocked() EXCLUSIVE_LOCKS_REQUIRED(m_mutex); // and cs_main
    void WriteStateLocked(CDBBatch& batch) EXCLUSIVE_LOCKS_REQUIRED(m_mutex); // and cs_main
    void ClearDirtyLocked() EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    void WipeAll();
    std::optional<roomnames::NameRecord> GetNameLocked(const std::string& name) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    std::optional<RoomTxInfo> GetTxLocked(const uint256& txid) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    std::optional<NameIndexUndo> GetUndoLocked(const uint256& block_hash) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);

protected:
    bool Init() override;
    bool WriteBlock(const CBlock& block, const CBlockIndex* pindex) override;
    bool Rewind(const CBlockIndex* current_tip, const CBlockIndex* new_tip) override;
    bool HandleSyncReadFailure(const CBlockIndex* pindex) override;
    bool CommitInternal(CDBBatch& batch) override;

    BaseIndex::DB& GetDB() const override;

    const char* GetName() const override { return "smsgnameindex"; }

public:
    explicit SmsgNameIndex(size_t n_cache_size, bool f_memory = false, bool f_wipe = false);
    virtual ~SmsgNameIndex() override;

    /** First height whose blocks the index reads: min(room index floor, nRoomNamesHeight), at least 1. */
    static int StartHeight();

    /** True if the index has disabled itself. */
    bool IsFailed(std::string* reason = nullptr) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Height of the last applied block, -1 if none. */
    int AppliedHeight() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** The last applied block, nullptr if none. */
    const CBlockIndex* AppliedBlock() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /**
     * Ready to answer queries: not disabled, and in step with the active chain.
     * Never waits for a disabled or still-syncing index: either returns false
     * at once with a reason. An index in sync waits at most for block
     * notifications already queued (bounded: validation limits the queue).
     */
    bool CheckReady(std::string& error) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Record for a normalised name, and the applied height it is valid at. */
    std::optional<roomnames::NameRecord> FindName(const std::string& normalised, int& applied_height) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Record for a room transaction. */
    std::optional<RoomTxInfo> FindRoomTx(const uint256& txid) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Every name and room transaction record, committed or not. */
    void DumpState(roomnames::NameMap& names, std::map<uint256, RoomTxInfo>& txs) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /**
     * Every name record, keyed by normalised name, as of applied_height (one
     * consistent snapshot). Returns false if the index has failed.
     */
    bool ListNames(roomnames::NameMap& names, int& applied_height) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Tests only: the next block written throws, as a rules bug would. */
    void InjectFailureForTesting() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    void SetFlushThresholdForTesting(size_t threshold) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);
    size_t DirtyEntriesForTesting() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    static constexpr size_t DEFAULT_FLUSH_THRESHOLD = 10000;
};

/// The global SMSG name index. May be null.
extern std::unique_ptr<SmsgNameIndex> g_smsgnameindex;

#endif // BITCOIN_INDEX_SMSGNAMEINDEX_H
