// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <index/smsgnameindex.h>

#include <chain.h>
#include <chainparams.h>
#include <evo/smsgroomtx.h>
#include <evo/specialtx.h>
#include <primitives/block.h>
#include <tinyformat.h>
#include <undo.h>
#include <util/system.h>
#include <util/time.h>
#include <validation.h>

#include <algorithm>
#include <set>
#include <stdexcept>

// Keys. 'B' is BaseIndex's block locator.
constexpr char DB_VERSION = 'V';
constexpr char DB_FAILED = 'F';
constexpr char DB_APPLIED = 'A'; //!< (block hash, height) whose effects are in the state
constexpr char DB_NAME = 'N';    //!< normalised name -> roomnames::NameRecord
constexpr char DB_ROOMTX = 'T';  //!< txid -> RoomTxInfo
constexpr char DB_UNDO = 'U';    //!< block hash -> NameIndexUndo

// Format changes: migrate the stored data in place where possible. A version
// mismatch rebuilds from the start height, which needs every block from there:
// pruned nodes no longer have them and would need -reindex.
constexpr uint32_t CURRENT_VERSION = 1;

std::unique_ptr<SmsgNameIndex> g_smsgnameindex;

class SmsgNameIndex::DB : public BaseIndex::DB
{
public:
    explicit DB(size_t n_cache_size, bool f_memory = false, bool f_wipe = false)
        : BaseIndex::DB(GetDataDir() / "indexes" / "smsgnameindex", n_cache_size, f_memory, f_wipe)
    {}
};

namespace {

bool IsRoomTx(const CTransaction& tx)
{
    if (tx.nVersion != 3 || tx.nType != TRANSACTION_SMSG_ROOM) return false;
    CSmsgRoomTx payload;
    return GetTxPayload(tx.vExtraPayload, payload);
}

template <typename K>
void EraseRange(CDBWrapper& db, CDBBatch& batch, char prefix)
{
    std::unique_ptr<CDBIterator> it(db.NewIterator());
    std::pair<char, K> key;
    for (it->Seek(std::make_pair(prefix, K())); it->Valid(); it->Next()) {
        if (!it->GetKey(key) || key.first != prefix) break;
        batch.Erase(key);
    }
}

} // namespace

SmsgNameIndex::SmsgNameIndex(size_t n_cache_size, bool f_memory, bool f_wipe)
    : m_db(std::make_unique<SmsgNameIndex::DB>(n_cache_size, f_memory, f_wipe))
{}

SmsgNameIndex::~SmsgNameIndex()
{
    // Stop the sync thread first, so that no flush sets the lock again.
    Interrupt();
    Stop();
    ReleaseIndexPruneLock(GetName());
}

BaseIndex::DB& SmsgNameIndex::GetDB() const { return *m_db; }

int SmsgNameIndex::StartHeight()
{
    const CChainParams& params = Params();
    return std::max(1, std::min(params.SmsgRoomIndexFloor(), params.RoomNames().nRoomNamesHeight));
}

void SmsgNameIndex::Fail(const std::string& reason)
{
    // Stop the initial sync: a disabled index must not keep reading blocks,
    // which may be pruned (BaseIndex would then shut the node down).
    Interrupt();
    {
        LOCK(m_mutex);
        if (m_failed) return;
        m_failed = true;
        m_fail_reason = reason;
        ClearDirtyLocked();
    }
    // A disabled index holds no prune lock (it rebuilds from its start height
    // at the next start). m_failed is set first, under m_mutex, so no flush
    // sets the lock again.
    ReleaseIndexPruneLock(GetName());
    LogPrintf("%s: ERROR: %s. The name index is disabled and rebuilds on the next start.\n", GetName(), reason);
    try {
        m_db->Write(DB_FAILED, reason, true);
    } catch (const std::exception& e) {
        LogPrintf("%s: could not write the failure marker: %s\n", GetName(), e.what());
    }
}

void SmsgNameIndex::ClearDirtyLocked()
{
    m_dirty_names.clear();
    m_dirty_txs.clear();
    m_dirty_undo.clear();
}

void SmsgNameIndex::WipeAll()
{
    CDBBatch batch(*m_db);
    EraseRange<std::string>(*m_db, batch, DB_NAME);
    EraseRange<uint256>(*m_db, batch, DB_ROOMTX);
    EraseRange<uint256>(*m_db, batch, DB_UNDO);
    batch.Erase(DB_APPLIED);
    batch.Erase(DB_FAILED);
    batch.Write(DB_VERSION, CURRENT_VERSION);
    m_db->WriteBatch(batch, true);
}

std::optional<roomnames::NameRecord> SmsgNameIndex::GetNameLocked(const std::string& name) const
{
    AssertLockHeld(m_mutex);
    const auto it = m_dirty_names.find(name);
    if (it != m_dirty_names.end()) return it->second;
    roomnames::NameRecord rec;
    if (m_db->Read(std::make_pair(DB_NAME, name), rec)) return rec;
    return std::nullopt;
}

std::optional<RoomTxInfo> SmsgNameIndex::GetTxLocked(const uint256& txid) const
{
    AssertLockHeld(m_mutex);
    const auto it = m_dirty_txs.find(txid);
    if (it != m_dirty_txs.end()) return it->second;
    RoomTxInfo info;
    if (m_db->Read(std::make_pair(DB_ROOMTX, txid), info)) return info;
    return std::nullopt;
}

std::optional<NameIndexUndo> SmsgNameIndex::GetUndoLocked(const uint256& block_hash) const
{
    AssertLockHeld(m_mutex);
    const auto it = m_dirty_undo.find(block_hash);
    if (it != m_dirty_undo.end()) return it->second;
    NameIndexUndo undo;
    if (m_db->Read(std::make_pair(DB_UNDO, block_hash), undo)) return undo;
    return std::nullopt;
}

void SmsgNameIndex::WriteStateLocked(CDBBatch& batch)
{
    AssertLockHeld(cs_main);
    AssertLockHeld(m_mutex);
    for (const auto& [name, rec] : m_dirty_names) {
        if (rec) {
            batch.Write(std::make_pair(DB_NAME, name), *rec);
        } else {
            batch.Erase(std::make_pair(DB_NAME, name));
        }
    }
    for (const auto& [txid, info] : m_dirty_txs) {
        if (info) {
            batch.Write(std::make_pair(DB_ROOMTX, txid), *info);
        } else {
            batch.Erase(std::make_pair(DB_ROOMTX, txid));
        }
    }
    for (const auto& [hash, undo] : m_dirty_undo) {
        if (undo) {
            batch.Write(std::make_pair(DB_UNDO, hash), *undo);
        } else {
            batch.Erase(std::make_pair(DB_UNDO, hash));
        }
    }
    // BaseIndex resumes from its locator: keep it at the applied tip.
    if (m_applied) {
        batch.Write(DB_APPLIED, std::make_pair(m_applied->GetBlockHash(), int32_t{m_applied->nHeight}));
        m_db->WriteBestBlock(batch, ::ChainActive().GetLocator(m_applied));
    } else {
        batch.Erase(DB_APPLIED);
        m_db->WriteBestBlock(batch, CBlockLocator{});
    }
}

bool SmsgNameIndex::FlushLocked()
{
    AssertLockHeld(cs_main);
    AssertLockHeld(m_mutex);
    CDBBatch batch(*m_db);
    WriteStateLocked(batch);
    if (!m_db->WriteBatch(batch)) return false; // keep the dirty state; retried at the next commit
    ClearDirtyLocked();
    // The prune lock follows the position on disk, so a restart can resume.
    if (!m_failed) SetPruneLockAt(m_applied);
    return true;
}

bool SmsgNameIndex::CommitInternal(CDBBatch& batch)
{
    // Lock order everywhere: cs_main before m_mutex.
    LOCK2(cs_main, m_mutex);
    if (m_failed) {
        // Never advance the persisted state of a failed index; commit nothing.
        batch.Clear();
        return true;
    }
    // Write our own batch so that the state and the applied tip land together,
    // then hand BaseIndex an empty batch.
    if (!FlushLocked()) return false;
    batch.Clear();
    return true;
}

bool SmsgNameIndex::RewindLocked(const CBlockIndex* from, const CBlockIndex* to, std::string& error)
{
    AssertLockHeld(m_mutex);
    roomnames::NameMap names;
    std::set<std::string> touched;
    for (const CBlockIndex* pindex = from; pindex != to; pindex = pindex->pprev) {
        if (!pindex) {
            error = "rewind target is not an ancestor of the applied tip";
            return false;
        }
        const std::optional<NameIndexUndo> undo = GetUndoLocked(pindex->GetBlockHash());
        if (!undo) continue; // block without room transactions
        // Load the current value of every name this block touched.
        for (const auto& entry : undo->names.prev) {
            if (touched.insert(entry.first).second) {
                if (auto rec = GetNameLocked(entry.first)) {
                    names[entry.first] = *rec;
                } else {
                    names.erase(entry.first);
                }
            }
        }
        roomnames::DisconnectBlock(undo->names, names);
        for (const uint256& txid : undo->txids) m_dirty_txs[txid] = std::nullopt;
        m_dirty_undo[pindex->GetBlockHash()] = std::nullopt;
    }
    for (const std::string& name : touched) {
        const auto it = names.find(name);
        m_dirty_names[name] = (it == names.end()) ? std::nullopt : std::optional<roomnames::NameRecord>(it->second);
    }
    m_applied = to;
    return true;
}

bool SmsgNameIndex::PrepareState(std::string& error)
{
    // 1. Format version and failure marker: rebuild from scratch if needed.
    uint32_t version = 0;
    std::string reason;
    if (m_db->Read(DB_FAILED, reason)) {
        LogPrintf("%s: previous run failed (%s); rebuilding\n", GetName(), reason);
        WipeAll();
    } else if (!m_db->Read(DB_VERSION, version) || version != CURRENT_VERSION) {
        WipeAll();
    }

    const int start = StartHeight();
    const int names_height = Params().RoomNames().nRoomNamesHeight;

    LOCK2(cs_main, m_mutex);
    const CBlockIndex* tip = ::ChainActive().Tip();
    if (!tip) {
        // Fresh data directory, -reindex or -reindex-chainstate: the genesis
        // block is connected later (ThreadImport) and every block reaches the
        // index through BlockConnected. Start from an empty state.
        if (m_db->Exists(DB_APPLIED)) {
            LogPrintf("%s: no active chain yet; rebuilding\n", GetName());
            WipeAll();
        }
        m_applied = nullptr;
        if (!FlushLocked()) {
            error = "could not write the index state";
            return false;
        }
        return true;
    }

    // 2. Where the state is. A tip on a stale branch is rewound with the undo records.
    const CBlockIndex* anchor = nullptr;
    std::pair<uint256, int32_t> applied;
    if (m_db->Read(DB_APPLIED, applied)) {
        // The index can be on disk ahead of the node's block index and
        // chainstate (its own flushes; a crash before the node's flush). Resume
        // only from a position confirmed on the active chain; anything else is
        // rebuilt from the start height, so no block is ever applied twice.
        const CBlockIndex* pindex = LookupBlockIndex(applied.first);
        if (!pindex || pindex->nHeight != applied.second || !::ChainActive().Contains(pindex)) {
            LogPrintf("%s: applied block %s (height %d) is not on the active chain; rebuilding from height %d\n",
                      GetName(), applied.first.ToString(), applied.second, start);
            WipeAll();
        } else {
            m_applied = pindex;
            anchor = m_applied;
        }
    }
    // 3. Nothing below the start height affects the state: skip those blocks
    //    (they may be pruned).
    if (!anchor || anchor->nHeight < start - 1) {
        anchor = ::ChainActive()[std::min(tip->nHeight, start - 1)];
    }
    m_applied = anchor;

    // 4. Pruned nodes: every block still to index must be on disk.
    if (fPruneMode) {
        for (const CBlockIndex* pindex = tip; pindex && pindex != anchor; pindex = pindex->pprev) {
            if (!(pindex->nStatus & BLOCK_HAVE_DATA) ||
                (pindex->nHeight >= names_height && !(pindex->nStatus & BLOCK_HAVE_UNDO))) {
                error = strprintf("block data from height %d is pruned; the name index needs blocks from height %d. "
                                  "Restart with -reindex to rebuild it (this downloads the chain again)",
                                  pindex->nHeight, start);
                return false;
            }
        }
    }

    if (!FlushLocked()) {
        error = "could not write the index state";
        return false;
    }
    return true;
}

bool SmsgNameIndex::HandleSyncReadFailure(const CBlockIndex* pindex)
{
    Fail(strprintf("block %s at height %d cannot be read from disk (pruned?). "
                   "Restart with -reindex to rebuild it (this downloads the chain again)",
                   pindex->GetBlockHash().ToString(), pindex->nHeight));
    return true;
}

bool SmsgNameIndex::Init()
{
    std::string error;
    bool ok = false;
    try {
        ok = PrepareState(error);
    } catch (const std::exception& e) {
        error = strprintf("exception at start-up: %s", e.what());
    }
    if (!ok) Fail(error);
    return BaseIndex::Init();
}

bool SmsgNameIndex::WriteBlockInner(const CBlock& block, const CBlockIndex* pindex, std::string& error)
{
    {
        LOCK(m_mutex);
        if (m_failed) return true;
        if (m_inject_failure) {
            m_inject_failure = false;
            throw std::runtime_error("injected failure");
        }
        // Genesis follows "nothing applied" (both null).
        if (pindex->pprev != m_applied) {
            error = strprintf("block %s at height %d does not follow the applied tip", pindex->GetBlockHash().ToString(), pindex->nHeight);
            return false;
        }
        if (pindex->nHeight < StartHeight()) {
            m_applied = pindex;
            return true;
        }
    }

    const roomnames::Params& params = Params().RoomNames();
    const int h = pindex->nHeight;
    const int64_t time_start = GetTimeMicros();

    std::vector<size_t> room_txs;
    for (size_t i = 0; i < block.vtx.size(); ++i) {
        if (IsRoomTx(*block.vtx[i])) room_txs.push_back(i);
    }

    // Spent outputs come from block undo data (spec §4), read without our lock.
    const bool apply_rules = h >= params.nRoomNamesHeight && !roomnames::NamesInBlock(block.vtx).empty();
    std::vector<std::vector<CTxOut>> spent;
    if (apply_rules) {
        CBlockUndo block_undo;
        if (!UndoReadFromDisk(block_undo, pindex)) {
            error = strprintf("no undo data for block %s", pindex->GetBlockHash().ToString());
            return false;
        }
        if (block_undo.vtxundo.size() + 1 != block.vtx.size()) {
            error = strprintf("undo data of block %s does not match the block", pindex->GetBlockHash().ToString());
            return false;
        }
        spent.resize(block.vtx.size());
        for (size_t i = 1; i < block.vtx.size(); ++i) {
            for (const Coin& coin : block_undo.vtxundo[i - 1].vprevout) spent[i].push_back(coin.out);
        }
    }
    const int64_t time_undo = GetTimeMicros();

    LOCK(m_mutex);
    if (m_failed) return true;

    NameIndexUndo undo;
    undo.prev_hash = pindex->pprev->GetBlockHash();
    undo.height = h;

    std::vector<roomnames::ApplyResult> results(block.vtx.size());
    if (apply_rules) {
        roomnames::NameMap names;
        for (const std::string& name : roomnames::NamesInBlock(block.vtx)) {
            if (auto rec = GetNameLocked(name)) names[name] = *rec;
        }
        results = roomnames::ConnectBlock(block.vtx, spent, h, params, names, undo.names);
        for (const auto& entry : undo.names.prev) m_dirty_names[entry.first] = names.at(entry.first);
    }

    for (const size_t i : room_txs) {
        const CTransaction& tx = *block.vtx[i];
        RoomTxInfo info;
        if (const std::optional<std::string> raw = roomnames::ExtractRawName(tx)) {
            info.has_raw_name = true;
            info.raw_name = *raw;
            info.normalised = roomnames::Normalise(*raw).value_or("");
        }
        switch (results[i].kind) {
        case roomnames::TxKind::UPDATE: info.kind = uint8_t(RoomTxKind::UPDATE); break;
        case roomnames::TxKind::ADMIN: info.kind = uint8_t(RoomTxKind::ADMIN); break;
        case roomnames::TxKind::REGISTER:
        case roomnames::TxKind::PLAIN: info.kind = uint8_t(RoomTxKind::ROOM); break;
        }
        info.height = h;
        m_dirty_txs[tx.GetHash()] = info;
        undo.txids.push_back(tx.GetHash());
    }
    if (!room_txs.empty()) {
        m_dirty_undo[pindex->GetBlockHash()] = undo;
        const int64_t time_end = GetTimeMicros();
        LogPrint(BCLog::BENCHMARK, "%s: block %d: %u room transactions, %u names: undo read %.3fms, rules and records %.3fms, total %.3fms\n",
                 GetName(), h, room_txs.size(), undo.names.prev.size(), (time_undo - time_start) * 0.001,
                 (time_end - time_undo) * 0.001, (time_end - time_start) * 0.001);
    }
    m_applied = pindex;
    return true;
}

bool SmsgNameIndex::WriteBlock(const CBlock& block, const CBlockIndex* pindex)
{
    std::string error;
    bool ok = false;
    try {
        ok = WriteBlockInner(block, pindex, error);
    } catch (const std::exception& e) {
        error = strprintf("exception at block %s: %s", pindex->GetBlockHash().ToString(), e.what());
    }
    if (!ok) {
        Fail(error);
    } else {
        try {
            MaybeFlush();
        } catch (const std::exception& e) {
            Fail(strprintf("exception while flushing at block %s: %s", pindex->GetBlockHash().ToString(), e.what()));
        }
    }
    // Never report failure to BaseIndex: it would stop the node (FatalError).
    return true;
}

size_t SmsgNameIndex::DirtyEntriesLocked() const
{
    AssertLockHeld(m_mutex);
    return m_dirty_names.size() + m_dirty_txs.size() + m_dirty_undo.size();
}

void SmsgNameIndex::MaybeFlush()
{
    {
        LOCK(m_mutex);
        if (m_failed || DirtyEntriesLocked() < m_flush_threshold) return;
    }
    // Lock order everywhere: cs_main before m_mutex. WriteBlock never runs with cs_main held.
    LOCK2(cs_main, m_mutex);
    if (m_failed) return;
    const size_t entries = DirtyEntriesLocked();
    if (entries < m_flush_threshold) return;
    const int64_t time_start = GetTimeMicros();
    if (!FlushLocked()) return; // dirty state kept; retried after the next block or commit
    LogPrint(BCLog::BENCHMARK, "%s: flushed %u changes at height %d in %.3fms\n", GetName(), entries,
             m_applied ? m_applied->nHeight : -1, (GetTimeMicros() - time_start) * 0.001);
}

bool SmsgNameIndex::Rewind(const CBlockIndex* current_tip, const CBlockIndex* new_tip)
{
    std::string error;
    bool ok = false;
    try {
        LOCK(m_mutex);
        if (m_failed) return true;
        if (current_tip != m_applied) {
            error = strprintf("rewind from %s, but the applied tip is %s", current_tip->GetBlockHash().ToString(),
                              m_applied ? m_applied->GetBlockHash().ToString() : "none");
        } else {
            ok = RewindLocked(current_tip, new_tip, error);
        }
    } catch (const std::exception& e) {
        error = strprintf("exception in rewind: %s", e.what());
    }
    if (!ok) Fail(error);
    // The rewound state is committed with its applied tip at the next commit,
    // and a stale applied tip is rewound again at start-up, so BaseIndex::Rewind
    // (which commits a locator only) is not needed.
    return true;
}

bool SmsgNameIndex::IsFailed(std::string* reason) const
{
    LOCK(m_mutex);
    if (reason) *reason = m_fail_reason;
    return m_failed;
}

int SmsgNameIndex::AppliedHeight() const
{
    LOCK(m_mutex);
    return m_applied ? m_applied->nHeight : -1;
}

const CBlockIndex* SmsgNameIndex::AppliedBlock() const
{
    LOCK(m_mutex);
    return m_applied;
}

bool SmsgNameIndex::CheckReady(std::string& error)
{
    std::string reason;
    // Disabled first: an index that failed during its initial sync is not
    // "still syncing", and a disabled index is never waited for.
    if (IsFailed(&reason)) {
        error = "Room name index is disabled until the next restart: " + reason;
        return false;
    }
    if (!BlockUntilSyncedToCurrentChain()) { // returns at once while not synced
        error = "Room name index is still syncing.";
        return false;
    }
    if (IsFailed(&reason)) { // failed while catching up
        error = "Room name index is disabled until the next restart: " + reason;
        return false;
    }
    return true;
}

std::optional<roomnames::NameRecord> SmsgNameIndex::FindName(const std::string& normalised, int& applied_height) const
{
    LOCK(m_mutex);
    applied_height = m_applied ? m_applied->nHeight : -1;
    if (m_failed) return std::nullopt;
    return GetNameLocked(normalised);
}

std::optional<RoomTxInfo> SmsgNameIndex::FindRoomTx(const uint256& txid) const
{
    LOCK(m_mutex);
    if (m_failed) return std::nullopt;
    return GetTxLocked(txid);
}

void SmsgNameIndex::DumpState(roomnames::NameMap& names, std::map<uint256, RoomTxInfo>& txs) const
{
    names.clear();
    txs.clear();
    LOCK(m_mutex);
    {
        std::unique_ptr<CDBIterator> it(m_db->NewIterator());
        std::pair<char, std::string> key;
        for (it->Seek(std::make_pair(DB_NAME, std::string())); it->Valid(); it->Next()) {
            if (!it->GetKey(key) || key.first != DB_NAME) break;
            roomnames::NameRecord rec;
            if (it->GetValue(rec)) names[key.second] = rec;
        }
    }
    {
        std::unique_ptr<CDBIterator> it(m_db->NewIterator());
        std::pair<char, uint256> key;
        for (it->Seek(std::make_pair(DB_ROOMTX, uint256())); it->Valid(); it->Next()) {
            if (!it->GetKey(key) || key.first != DB_ROOMTX) break;
            RoomTxInfo info;
            if (it->GetValue(info)) txs[key.second] = info;
        }
    }
    for (const auto& [name, rec] : m_dirty_names) {
        if (rec) {
            names[name] = *rec;
        } else {
            names.erase(name);
        }
    }
    for (const auto& [txid, info] : m_dirty_txs) {
        if (info) {
            txs[txid] = *info;
        } else {
            txs.erase(txid);
        }
    }
}

bool SmsgNameIndex::ListNames(roomnames::NameMap& names, int& applied_height) const
{
    names.clear();
    LOCK(m_mutex);
    applied_height = m_applied ? m_applied->nHeight : -1;
    if (m_failed) return false;
    std::unique_ptr<CDBIterator> it(m_db->NewIterator());
    std::pair<char, std::string> key;
    for (it->Seek(std::make_pair(DB_NAME, std::string())); it->Valid(); it->Next()) {
        if (!it->GetKey(key) || key.first != DB_NAME) break;
        roomnames::NameRecord rec;
        if (it->GetValue(rec)) names[key.second] = rec;
    }
    for (const auto& [name, rec] : m_dirty_names) {
        if (rec) {
            names[name] = *rec;
        } else {
            names.erase(name);
        }
    }
    return true;
}

void SmsgNameIndex::SetFlushThresholdForTesting(size_t threshold)
{
    LOCK(m_mutex);
    m_flush_threshold = threshold;
}

size_t SmsgNameIndex::DirtyEntriesForTesting() const
{
    LOCK(m_mutex);
    return DirtyEntriesLocked();
}

void SmsgNameIndex::InjectFailureForTesting()
{
    LOCK(m_mutex);
    m_inject_failure = true;
}
