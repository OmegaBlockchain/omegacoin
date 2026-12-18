// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <index/smsgroomindex.h>

#include <chainparams.h>
#include <evo/smsgroomtx.h>
#include <evo/specialtx.h>
#include <primitives/transaction.h>
#include <util/system.h>
#include <validation.h>

#include <algorithm>

constexpr char DB_SMSGROOM = 'R';
constexpr char DB_VERSION = 'V';

std::unique_ptr<SmsgRoomIndex> g_smsgroomindex;

class SmsgRoomIndex::DB : public BaseIndex::DB
{
public:
    explicit DB(size_t n_cache_size, bool f_memory = false, bool f_wipe = false);

    bool WriteRoom(const uint256& txid, const SmsgRoomIndexEntry& entry);
    bool ReadRoom(const uint256& txid, SmsgRoomIndexEntry& entry) const;
    bool ListAllRooms(std::vector<std::pair<uint256, SmsgRoomIndexEntry>>& rooms);
    /// Erases every room, the saved position and writes CURRENT_VERSION, in
    /// one synced batch. Throws dbwrapper_error on failure.
    void ResetToCurrentVersion();
};

SmsgRoomIndex::DB::DB(size_t n_cache_size, bool f_memory, bool f_wipe) :
    BaseIndex::DB(GetDataDir() / "indexes" / "smsgroomindex", n_cache_size, f_memory, f_wipe)
{}

bool SmsgRoomIndex::DB::WriteRoom(const uint256& txid, const SmsgRoomIndexEntry& entry)
{
    return Write(std::make_pair(DB_SMSGROOM, txid), entry);
}

bool SmsgRoomIndex::DB::ReadRoom(const uint256& txid, SmsgRoomIndexEntry& entry) const
{
    return Read(std::make_pair(DB_SMSGROOM, txid), entry);
}

bool SmsgRoomIndex::DB::ListAllRooms(std::vector<std::pair<uint256, SmsgRoomIndexEntry>>& rooms)
{
    std::unique_ptr<CDBIterator> cursor(NewIterator());
    std::pair<char, uint256> key;
    cursor->Seek(std::make_pair(DB_SMSGROOM, uint256()));

    while (cursor->Valid()) {
        if (!cursor->GetKey(key) || key.first != DB_SMSGROOM) {
            break;
        }
        SmsgRoomIndexEntry entry;
        if (!cursor->GetValue(entry)) {
            return false;
        }
        rooms.emplace_back(key.second, entry);
        cursor->Next();
    }
    return true;
}

void SmsgRoomIndex::DB::ResetToCurrentVersion()
{
    CDBBatch batch(*this);
    std::unique_ptr<CDBIterator> cursor(NewIterator());
    std::pair<char, uint256> key;
    for (cursor->Seek(std::make_pair(DB_SMSGROOM, uint256())); cursor->Valid(); cursor->Next()) {
        if (!cursor->GetKey(key) || key.first != DB_SMSGROOM) break;
        batch.Erase(key);
    }
    WriteBestBlock(batch, CBlockLocator{});
    batch.Write(DB_VERSION, SmsgRoomIndex::CURRENT_VERSION);
    WriteBatch(batch, true);
}

bool SmsgRoomIndex::Init()
{
    uint32_t version = 0;
    if (!m_db->Read(DB_VERSION, version) || version != CURRENT_VERSION) {
        CBlockLocator saved;
        const bool has_data = m_db->ReadBestBlock(saved) && !saved.IsNull();
        bool blocks_available = true;
        if (has_data) {
            LOCK(cs_main);
            const CBlockIndex* tip = ::ChainActive().Tip();
            for (int h = std::max(0, SkipBelowHeight()); tip && h <= tip->nHeight; ++h) {
                if (!(::ChainActive()[h]->nStatus & BLOCK_HAVE_DATA)) {
                    blocks_available = false;
                    break;
                }
            }
        }
        if (!has_data || blocks_available) {
            if (has_data) {
                LogPrintf("%s: format version %u, current %u: rebuilding the index from height %d\n",
                          GetName(), version, CURRENT_VERSION, SkipBelowHeight());
            }
            m_db->ResetToCurrentVersion();
        } else {
            // Pruned: a rebuild would disable the index. Keep the old one, and
            // keep its version so that this check runs at every start.
            LogPrintf("%s: WARNING: format version %u, current %u, but blocks from height %d are pruned: "
                      "keeping the old index, which may lack some rooms. Restart with -reindex to rebuild it.\n",
                      GetName(), version, CURRENT_VERSION, SkipBelowHeight());
        }
    }
    return BaseIndex::Init();
}

SmsgRoomIndex::SmsgRoomIndex(size_t n_cache_size, bool f_memory, bool f_wipe)
    : m_db(std::make_unique<SmsgRoomIndex::DB>(n_cache_size, f_memory, f_wipe))
{}

SmsgRoomIndex::~SmsgRoomIndex()
{
    // Stop the sync thread first, so that no commit sets the lock again.
    Interrupt();
    Stop();
    ReleaseIndexPruneLock(GetName());
}

int SmsgRoomIndex::SkipBelowHeight() const
{
    return Params().SmsgRoomIndexFloor();
}

bool SmsgRoomIndex::HandleSyncReadFailure(const CBlockIndex* pindex)
{
    const std::string reason = strprintf(
        "block %s at height %d cannot be read from disk (pruned?); the room index needs blocks from height %d. "
        "Restart with -reindex to rebuild it (this downloads the chain again)",
        pindex->GetBlockHash().ToString(), pindex->nHeight, SkipBelowHeight());
    {
        LOCK(m_fail_mutex);
        m_fail_reason = reason;
    }
    m_failed = true;
    LogPrintf("%s: ERROR: %s. The room index is disabled; the node keeps running.\n", GetName(), reason);
    ReleaseIndexPruneLock(GetName());
    return true; // the sync stops; no commit follows
}

bool SmsgRoomIndex::IsFailed(std::string* reason) const
{
    if (!m_failed) return false;
    if (reason) {
        LOCK(m_fail_mutex);
        *reason = m_fail_reason;
    }
    return true;
}

bool SmsgRoomIndex::WriteBlock(const CBlock& block, const CBlockIndex* pindex)
{
    for (const auto& tx : block.vtx) {
        if (tx->nVersion != 3 || tx->nType != TRANSACTION_SMSG_ROOM) {
            continue;
        }

        CSmsgRoomTx roomTx;
        if (!GetTxPayload(*tx, roomTx)) {
            continue;
        }

        SmsgRoomIndexEntry entry;
        entry.nVersion = roomTx.nVersion;
        entry.nFlags = roomTx.nFlags;
        entry.vchRoomPubKey = roomTx.vchRoomPubKey;
        entry.nRetentionDays = roomTx.nRetentionDays;
        entry.nMaxMembers = roomTx.nMaxMembers;
        entry.nHeight = pindex->nHeight;

        if (!m_db->WriteRoom(tx->GetHash(), entry)) {
            return false;
        }
    }
    return true;
}

bool SmsgRoomIndex::Rewind(const CBlockIndex* current_tip, const CBlockIndex* new_tip)
{
    assert(current_tip->GetAncestor(new_tip->nHeight) == new_tip);

    CDBBatch batch(*m_db);
    const auto& consensus = Params().GetConsensus();

    for (const CBlockIndex* pindex = current_tip; pindex && pindex != new_tip; pindex = pindex->pprev) {
        CBlock block;
        if (!ReadBlockFromDisk(block, pindex, consensus)) {
            return error("%s: Failed to read block %s from disk", __func__,
                         pindex->GetBlockHash().ToString());
        }

        for (const auto& tx : block.vtx) {
            if (tx->nVersion != 3 || tx->nType != TRANSACTION_SMSG_ROOM) {
                continue;
            }
            batch.Erase(std::make_pair(DB_SMSGROOM, tx->GetHash()));
        }
    }

    if (!m_db->WriteBatch(batch)) {
        return false;
    }

    return BaseIndex::Rewind(current_tip, new_tip);
}

BaseIndex::DB& SmsgRoomIndex::GetDB() const { return *m_db; }

bool SmsgRoomIndex::FindRoom(const uint256& txid, SmsgRoomIndexEntry& entry) const
{
    return m_db->ReadRoom(txid, entry);
}

bool SmsgRoomIndex::ListRooms(std::vector<std::pair<uint256, SmsgRoomIndexEntry>>& rooms)
{
    return m_db->ListAllRooms(rooms);
}
