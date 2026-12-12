// Copyright (c) 2014-2022 The Dash Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <spork.h>

#include <chainparams.h>
#include <consensus/params.h>
#include <key_io.h>
#include <killswitch.h>
#include <logging.h>
#include <messagesigner.h>
#include <net.h>
#include <net_processing.h>
#include <netmessagemaker.h>
#include <primitives/block.h>
#include <protocol.h>
#include <script/standard.h>
#include <timedata.h>
#include <util/message.h> // for MESSAGE_MAGIC
#include <util/ranges.h>
#include <util/string.h>
#include <validation.h>
#include <version.h>

#include <algorithm>
#include <limits>
#include <set>
#include <string>

std::unique_ptr<CSporkManager> sporkManager;

std::optional<SporkValue> CSporkManager::SporkValueIfActive(SporkId nSporkID) const
{
    AssertLockHeld(cs);

    // Kill sporks use the 1-of-n OR rule in killswitch.cpp, never the majority value.
    if (killswitch::IsKillRangeSporkId(nSporkID)) return std::nullopt;

    if (!mapSporksActive.count(nSporkID)) return std::nullopt;

    {
        LOCK(cs_mapSporksCachedValues);
        if (auto it = mapSporksCachedValues.find(nSporkID); it != mapSporksCachedValues.end()) {
            return {it->second};
        }
    }

    // calc how many values we have and how many signers vote for every value
    std::unordered_map<SporkValue, int> mapValueCounts;
    for (const auto& [_, spork] : mapSporksActive.at(nSporkID)) {
        mapValueCounts[spork.nValue]++;
        if (mapValueCounts.at(spork.nValue) >= nMinSporkKeys) {
            // nMinSporkKeys is always more than the half of the max spork keys number,
            // so there is only one such value and we can stop here
            {
                LOCK(cs_mapSporksCachedValues);
                mapSporksCachedValues[nSporkID] = spork.nValue;
            }
            return {spork.nValue};
        }
    }

    return std::nullopt;
}

bool CSporkManager::IsKnownSporkId(SporkId nSporkID)
{
    if (killswitch::IsKillRangeSporkId(nSporkID)) return true;
    return std::any_of(sporkDefs.begin(), sporkDefs.end(), [nSporkID](const auto& def) { return def.sporkId == nSporkID; });
}

void CSporkManager::Clear()
{
    LOCK(cs);
    mapSporksActive.clear();
    mapSporksByHash.clear();
    mapPendingSporks.clear();
    mapSporkUpdateBudget.clear();
    setIgnoredSporkHashes.clear();
    dequeIgnoredSporkHashes.clear();
    // sporkPubKeyID and sporkPrivKey should be set in init.cpp,
    // we should not alter them here.
}

void CSporkManager::CheckAndRemove()
{
    LOCK(cs);
    assert(!setSporkPubKeyIDs.empty());

    for (auto itActive = mapSporksActive.begin(); itActive != mapSporksActive.end();) {
        // IDs no node uses are not kept (sporks.dat written by an older build).
        if (!IsKnownSporkId(itActive->first)) {
            mapSporksActive.erase(itActive++);
            continue;
        }
        auto itSignerPair = itActive->second.begin();
        while (itSignerPair != itActive->second.end()) {
            bool fHasValidSig = setSporkPubKeyIDs.find(itSignerPair->first) != setSporkPubKeyIDs.end() &&
                                itSignerPair->second.CheckSignature(itSignerPair->first);
            if (!fHasValidSig) {
                itActive->second.erase(itSignerPair++);
                continue;
            }
            ++itSignerPair;
        }
        if (itActive->second.empty()) {
            mapSporksActive.erase(itActive++);
            continue;
        }
        ++itActive;
    }

    // mapSporksByHash keeps exactly the messages in mapSporksActive: superseded
    // messages (kept by older builds) and invalid ones are dropped.
    std::set<uint256> setLive;
    for (const auto& [id, signers] : mapSporksActive) {
        for (const auto& [signer, spork] : signers) setLive.insert(spork.GetHash());
    }
    for (auto itByHash = mapSporksByHash.begin(); itByHash != mapSporksByHash.end();) {
        if (!setLive.count(itByHash->first)) {
            mapSporksByHash.erase(itByHash++);
            continue;
        }
        ++itByHash;
    }
}

void CSporkManager::ProcessMessage(CNode& peer, CConnman& connman, std::string_view msg_type, CDataStream& vRecv)
{
    if (msg_type == NetMsgType::SPORK) {
        ProcessSpork(peer, connman, vRecv);
    } else if (msg_type == NetMsgType::GETSPORKS) {
        ProcessGetSporks(peer, connman);
    }
}

bool CSporkManager::IsRetiredSigner(const CSporkMessage& spork, const std::optional<CKeyID>& opt_keyIDSigner) const
{
    AssertLockHeld(cs);
    if (setRetiredSporkPubKeyIDs.empty()) return false;
    if (opt_keyIDSigner && setRetiredSporkPubKeyIDs.count(*opt_keyIDSigner)) return true;
    // Retired keys signed under the legacy message scheme (0.20.x mainnet), which
    // older peers still relay after this network moved to the hash scheme.
    if (CSporkMessage::IsHashSigned()) {
        if (const auto legacy = spork.GetLegacyMessageSignerKeyID(); legacy && setRetiredSporkPubKeyIDs.count(*legacy)) return true;
    }
    return false;
}

bool CSporkManager::IsNewerThanStored(const CSporkMessage& spork, const CKeyID& keyIDSigner) const
{
    AssertLockHeld(cs);
    const auto it_id = mapSporksActive.find(spork.nSporkID);
    if (it_id == mapSporksActive.end()) return true;
    const auto it_signer = it_id->second.find(keyIDSigner);
    return it_signer == it_id->second.end() || it_signer->second.nTimeSigned < spork.nTimeSigned;
}

bool CSporkManager::TakeUpdateToken(const std::pair<SporkId, CKeyID>& key, int64_t nNow)
{
    AssertLockHeld(cs);
    auto [it, inserted] = mapSporkUpdateBudget.try_emplace(key, SPORK_UPDATE_BURST, nNow);
    auto& [tokens, last] = it->second;
    if (!inserted) {
        if (nNow < last) {
            last = nNow; // clock moved back: restart the refill from here
        } else if (tokens < SPORK_UPDATE_BURST) {
            const int64_t refill = (nNow - last) / SPORK_UPDATE_INTERVAL_SECONDS;
            if (refill > 0) {
                tokens = static_cast<int>(std::min<int64_t>(SPORK_UPDATE_BURST, tokens + refill));
                last = tokens >= SPORK_UPDATE_BURST ? nNow : last + refill * SPORK_UPDATE_INTERVAL_SECONDS;
            }
        } else {
            last = nNow;
        }
    }
    if (tokens <= 0) return false;
    --tokens;
    return true;
}

void CSporkManager::HoldPending(const CSporkMessage& spork, const CKeyID& keyIDSigner, const uint256& hash)
{
    AssertLockHeld(cs);
    RememberIgnoredSporkHash(hash);
    const auto key = std::make_pair(spork.nSporkID, keyIDSigner);
    const auto it = mapPendingSporks.find(key);
    if (it == mapPendingSporks.end() || it->second.nTimeSigned < spork.nTimeSigned) {
        mapPendingSporks[key] = spork;
    }
}

void CSporkManager::ProcessSpork(const CNode& peer, CConnman& connman, CDataStream& vRecv)
{
    CSporkMessage spork;
    vRecv >> spork;

    uint256 hash = spork.GetHash();

    std::string strLogMsg;
    {
        LOCK(cs_main);
        EraseObjectRequest(peer.GetId(), CInv(MSG_SPORK, hash));
        if (!::ChainActive().Tip()) return;
        strLogMsg = strprintf("SPORK -- hash: %s id: %d value: %10d bestHeight: %d peer=%d", hash.ToString(), spork.nSporkID, spork.nValue, ::ChainActive().Height(), peer.GetId());
    }

    // Held as pending or dropped on purpose before: nothing new, skip the
    // signature recovery. (Never a ban: these were not punished the first time.)
    if (WITH_LOCK(cs, return setIgnoredSporkHashes.count(hash) > 0)) return;

    auto opt_keyIDSigner = spork.GetSignerKeyID();

    if (WITH_LOCK(cs, return (opt_keyIDSigner == std::nullopt || !setSporkPubKeyIDs.count(*opt_keyIDSigner)) &&
                             IsRetiredSigner(spork, opt_keyIDSigner))) {
        // Signed by a retired key: older peers still relay these during a key rotation.
        // Drop without a ban so they are not disconnected before the enforcement height.
        LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- spork %d signed by a retired key ignored, peer=%d\n", spork.nSporkID, peer.GetId());
        WITH_LOCK(cs, RememberIgnoredSporkHash(hash));
        return;
    }

    if (opt_keyIDSigner == std::nullopt || WITH_LOCK(cs, return !setSporkPubKeyIDs.count(*opt_keyIDSigner))) {
        LOCK(cs_main);
        LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- ERROR: invalid signature\n");
        Misbehaving(peer.GetId(), 100);
        return;
    }

    // Signed by an active key from here on: nothing below is punished.

    // An ID no node uses: dropped (a later release may define it). Bounds what
    // a spork key can make every node store and relay.
    if (!IsKnownSporkId(spork.nSporkID)) {
        LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- unknown spork id %d ignored, peer=%d\n", spork.nSporkID, peer.GetId());
        WITH_LOCK(cs, RememberIgnoredSporkHash(hash));
        return;
    }

    // Too far ahead to hold: dropped. Clocks differ between nodes, so a ban
    // here would let a spork signed near the limit make honest peers ban each
    // other. Not remembered: a later announcement is fetched again and may
    // then be inside the window.
    if (spork.nTimeSigned > GetAdjustedTime() + SPORK_MAX_FUTURE_SECONDS) {
        LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- spork %d signed %d s ahead ignored, peer=%d\n",
                 spork.nSporkID, spork.nTimeSigned - GetAdjustedTime(), peer.GetId());
        return;
    }

    auto keyIDSigner = *opt_keyIDSigner;

    {
        LOCK(cs); // make sure to not lock this together with cs_main
        if (!IsNewerThanStored(spork, keyIDSigner)) {
            LogPrint(BCLog::SPORK, "%s seen\n", strLogMsg);
            return;
        }
        // Held, not stored, when dated ahead of the window or when this key
        // updates this spork faster than the pace allows. Only the newest held
        // message per (spork, key) is kept; ProcessPendingSporks accepts it
        // later. Never a ban: the relaying peer may have accepted it under a
        // different clock or before its own pace ran out.
        const int64_t nAhead = spork.nTimeSigned - GetAdjustedTime();
        if (nAhead > killswitch::MAX_FUTURE_SIGNED_SECONDS) {
            LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- spork %d signed %d s ahead held until inside the window, peer=%d\n",
                     spork.nSporkID, nAhead, peer.GetId());
            HoldPending(spork, keyIDSigner, hash);
            return;
        }
        if (!TakeUpdateToken(std::make_pair(spork.nSporkID, keyIDSigner), GetTime())) {
            LogPrint(BCLog::SPORK, "CSporkManager::ProcessSpork -- spork %d updated too often by one key, held, peer=%d\n",
                     spork.nSporkID, peer.GetId());
            HoldPending(spork, keyIDSigner, hash);
            return;
        }
        StoreLocked(spork, keyIDSigner, strLogMsg);
    }
    // Outside cs: Refresh takes cs again through GetSporkMessagesInRange.
    if (killswitch::IsKillRangeSporkId(spork.nSporkID)) killswitch::Refresh();
    spork.Relay(connman);
}

void CSporkManager::StoreLocked(const CSporkMessage& spork, const CKeyID& keyIDSigner, const std::string& strLogMsg)
{
    AssertLockHeld(cs);
    auto& signers = mapSporksActive[spork.nSporkID];
    const auto it_signer = signers.find(keyIDSigner);
    if (it_signer != signers.end()) {
        // The replaced message is no longer served and not fetched again:
        // storage stays at one message per (spork, key).
        const uint256 old_hash = it_signer->second.GetHash();
        mapSporksByHash.erase(old_hash);
        RememberIgnoredSporkHash(old_hash);
        LogPrintf("%s updated\n", strLogMsg);
    } else {
        LogPrintf("%s %s\n", strLogMsg, signers.empty() ? "new" : "new signer");
    }

    mapSporksByHash[spork.GetHash()] = spork;
    signers[keyIDSigner] = spork;
    // Clear cached values on new spork being processed
    WITH_LOCK(cs_mapSporksCachedActive, mapSporksCachedActive.erase(spork.nSporkID));
    WITH_LOCK(cs_mapSporksCachedValues, mapSporksCachedValues.erase(spork.nSporkID));
}

void CSporkManager::RememberIgnoredSporkHash(const uint256& hash)
{
    AssertLockHeld(cs);
    if (!setIgnoredSporkHashes.insert(hash).second) return;
    dequeIgnoredSporkHashes.push_back(hash);
    while (dequeIgnoredSporkHashes.size() > MAX_IGNORED_SPORK_HASHES) {
        setIgnoredSporkHashes.erase(dequeIgnoredSporkHashes.front());
        dequeIgnoredSporkHashes.pop_front();
    }
}

void CSporkManager::ProcessPendingSporks(CConnman& connman)
{
    std::vector<CSporkMessage> stored;
    {
        LOCK(cs);
        const int64_t nLimit = GetAdjustedTime() + killswitch::MAX_FUTURE_SIGNED_SECONDS;
        const int64_t nNow = GetTime();
        for (auto it = mapPendingSporks.begin(); it != mapPendingSporks.end();) {
            const CSporkMessage& spork = it->second;
            const CKeyID& signer = it->first.second;
            if (!IsNewerThanStored(spork, signer)) {
                it = mapPendingSporks.erase(it); // overtaken by a newer stored message
                continue;
            }
            if (spork.nTimeSigned > nLimit || !TakeUpdateToken(it->first, nNow)) {
                ++it;
                continue;
            }
            const std::string strLogMsg = strprintf("SPORK -- hash: %s id: %d value: %10d (held, now accepted)",
                                                    spork.GetHash().ToString(), spork.nSporkID, spork.nValue);
            StoreLocked(spork, signer, strLogMsg);
            stored.push_back(spork);
            it = mapPendingSporks.erase(it);
        }
    }
    if (stored.empty()) return;
    killswitch::Refresh();
    for (const auto& spork : stored) spork.Relay(connman);
}

size_t CSporkManager::PendingSporkCount() const
{
    LOCK(cs);
    return mapPendingSporks.size();
}

void CSporkManager::ProcessGetSporks(CNode& peer, CConnman& connman)
{
    // Peers on the old spork key set would ban us for sporks signed by the new keys.
    if (peer.nVersion < Params().SporkMinPeerProtoVersion()) return;

    LOCK(cs); // make sure to not lock this together with cs_main
    for (const auto& pair : mapSporksActive) {
        for (const auto& signerSporkPair : pair.second) {
            connman.PushMessage(&peer, CNetMsgMaker(peer.GetSendVersion()).Make(NetMsgType::SPORK, signerSporkPair.second));
        }
    }
}

std::optional<CSporkMessage> CSporkManager::SignSpork(SporkId nSporkID, SporkValue nValue, std::string& strError)
{
    if (!IsKnownSporkId(nSporkID)) {
        strError = strprintf("unknown spork id %d", nSporkID);
        return std::nullopt;
    }
    if (killswitch::IsKillRangeSporkId(nSporkID) &&
        !killswitch::IsValidRangeValue(nSporkID, nValue, WITH_LOCK(cs, return vSporkPubKeyIDsOrdered.size()), GetSporkKeyEpoch())) {
        strError = strprintf("invalid kill switch value %d for spork %d", nValue, nSporkID);
        return std::nullopt;
    }

    CSporkMessage spork(nSporkID, nValue, GetAdjustedTime());

    {
        LOCK(cs);

        if (!spork.Sign(sporkPrivKey)) {
            strError = strprintf("signing failed for spork %d (is -sporkkey set?)", nSporkID);
            return std::nullopt;
        }

        auto opt_keyIDSigner = spork.GetSignerKeyID();
        if (opt_keyIDSigner == std::nullopt || !setSporkPubKeyIDs.count(*opt_keyIDSigner)) {
            strError = "failed to find keyid for private key";
            return std::nullopt;
        }

        // Peers keep a signer's message only if it is strictly newer than the
        // one they hold. Sign after this key's stored message, so a lift is
        // never dropped as "seen" when that message was signed in the same
        // second or by a fast clock.
        // A held future-dated message from this key counts too: it is
        // accepted later and would then replace an earlier-dated message.
        std::optional<int64_t> nOwnTime;
        if (const auto it_id = mapSporksActive.find(nSporkID); it_id != mapSporksActive.end()) {
            if (const auto it_own = it_id->second.find(*opt_keyIDSigner); it_own != it_id->second.end()) {
                nOwnTime = it_own->second.nTimeSigned;
            }
        }
        if (const auto it_pend = mapPendingSporks.find(std::make_pair(nSporkID, *opt_keyIDSigner)); it_pend != mapPendingSporks.end()) {
            nOwnTime = std::max(nOwnTime.value_or(std::numeric_limits<int64_t>::min()), it_pend->second.nTimeSigned);
        }
        if (nOwnTime && *nOwnTime >= spork.nTimeSigned) {
            if (*nOwnTime == std::numeric_limits<int64_t>::max()) {
                strError = strprintf("stored time of spork %d cannot be exceeded", nSporkID);
                return std::nullopt;
            }
            const int64_t nBumped = *nOwnTime + 1;
            if (nBumped > GetAdjustedTime() + killswitch::MAX_FUTURE_SIGNED_SECONDS) {
                // Peers would hold it; refuse so the operator sees it.
                strError = strprintf("spork %d would be signed %d s ahead (stored message is future-dated), retry later",
                                     nSporkID, nBumped - GetAdjustedTime());
                return std::nullopt;
            }
            spork = CSporkMessage(nSporkID, nValue, nBumped);
            if (!spork.Sign(sporkPrivKey)) {
                strError = strprintf("signing failed for spork %d", nSporkID);
                return std::nullopt;
            }
        }

        LogPrintf("CSporkManager::%s -- signed %d %s\n", __func__, nSporkID, spork.GetHash().ToString());
        StoreLocked(spork, *opt_keyIDSigner, strprintf("SPORK -- hash: %s id: %d value: %10d (signed here)",
                                                       spork.GetHash().ToString(), nSporkID, nValue));
    }

    if (killswitch::IsKillRangeSporkId(nSporkID)) killswitch::Refresh();
    return spork;
}

bool CSporkManager::UpdateSpork(SporkId nSporkID, SporkValue nValue, CConnman& connman, std::string* strErrorRet)
{
    std::string strError;
    const auto spork = SignSpork(nSporkID, nValue, strError);
    if (!spork) {
        LogPrintf("CSporkManager::%s -- ERROR: %s\n", __func__, strError);
        if (strErrorRet) *strErrorRet = strError;
        return false;
    }
    spork->Relay(connman);
    return true;
}

std::string CSporkManager::RelaySignedSpork(const CSporkMessage& spork, CConnman& connman)
{
    if (!IsKnownSporkId(spork.nSporkID)) return strprintf("unknown spork id %d", spork.nSporkID);
    if (killswitch::IsKillRangeSporkId(spork.nSporkID) &&
        !killswitch::IsValidRangeValue(spork.nSporkID, spork.nValue, WITH_LOCK(cs, return vSporkPubKeyIDsOrdered.size()), GetSporkKeyEpoch())) {
        return strprintf("invalid kill switch value %d for spork %d", spork.nValue, spork.nSporkID);
    }
    const int64_t nNow = GetAdjustedTime();
    if (spork.nTimeSigned > nNow + killswitch::MAX_FUTURE_SIGNED_SECONDS) {
        return strprintf("signed %d s ahead of this node's time: peers would hold it; check the signer's clock", spork.nTimeSigned - nNow);
    }
    if (killswitch::IsKillRangeSporkId(spork.nSporkID) && spork.nSporkID != killswitch::SPORK_ID_VETO) {
        if (const auto kv = killswitch::DecodeValue(spork.nValue); kv && kv->mask != 0) {
            const auto expiry = killswitch::ExpiryTime(spork.nTimeSigned, kv->ttl_hours);
            if (!expiry || *expiry <= nNow) return "kill already expired: check the signer's clock";
        }
    }
    const auto opt_keyIDSigner = spork.GetSignerKeyID();
    {
        LOCK(cs);
        if (!opt_keyIDSigner || !setSporkPubKeyIDs.count(*opt_keyIDSigner)) {
            return "not signed by a spork key of this network";
        }
        if (!mapSporksByHash.count(spork.GetHash())) {
            if (!IsNewerThanStored(spork, *opt_keyIDSigner)) {
                return strprintf("this key already has a message for spork %d signed at or after %d: sign again with a later time",
                                 spork.nSporkID, spork.nTimeSigned);
            }
            StoreLocked(spork, *opt_keyIDSigner, strprintf("SPORK -- hash: %s id: %d value: %10d (relayed by RPC)",
                                                           spork.GetHash().ToString(), spork.nSporkID, spork.nValue));
        }
    }
    if (killswitch::IsKillRangeSporkId(spork.nSporkID)) killswitch::Refresh();
    spork.Relay(connman);
    return {};
}

bool CSporkManager::IsSporkActive(SporkId nSporkID) const
{
    // A kill value of 0 would read as "active" (0 < now). Kill sporks are read
    // through killswitch::IsKilled only.
    if (killswitch::IsKillRangeSporkId(nSporkID)) return false;

    // If nSporkID is cached, and the cached value is true, then return early true
    {
        LOCK(cs_mapSporksCachedActive);
        if (auto it = mapSporksCachedActive.find(nSporkID); it != mapSporksCachedActive.end() && it->second) {
            return true;
        }
    }

    SporkValue nSporkValue = GetSporkValue(nSporkID);
    // Get time is somewhat costly it looks like
    bool ret = nSporkValue < GetAdjustedTime();
    // Only cache true values
    if (ret) {
        LOCK(cs_mapSporksCachedActive);
        mapSporksCachedActive[nSporkID] = ret;
    }
    return ret;
}

SporkValue CSporkManager::GetSporkValue(SporkId nSporkID) const
{
    LOCK(cs);

    if (auto opt_sporkValue = SporkValueIfActive(nSporkID)) {
        return *opt_sporkValue;
    }


    if (auto optSpork = ranges::find_if_opt(sporkDefs,
                                            [&nSporkID](const auto& sporkDef){return sporkDef.sporkId == nSporkID;})) {
        return optSpork->defaultValue;
    } else {
        LogPrint(BCLog::SPORK, "CSporkManager::GetSporkValue -- Unknown Spork ID %d\n", nSporkID);
        return -1;
    }
}

SporkId CSporkManager::GetSporkIDByName(std::string_view strName)
{
    if (auto optSpork = ranges::find_if_opt(sporkDefs,
                                            [&strName](const auto& sporkDef){return sporkDef.name == strName;})) {
        return optSpork->sporkId;
    }

    LogPrint(BCLog::SPORK, "CSporkManager::GetSporkIDByName -- Unknown Spork name '%s'\n", strName);
    return SPORK_INVALID;
}

bool CSporkManager::HaveSporkHash(const uint256& hash) const
{
    LOCK(cs);
    return mapSporksByHash.count(hash) > 0 || setIgnoredSporkHashes.count(hash) > 0;
}

std::optional<CSporkMessage> CSporkManager::GetSporkByHash(const uint256& hash) const
{
    LOCK(cs);

    if (const auto it = mapSporksByHash.find(hash); it != mapSporksByHash.end())
        return {it->second};

    return std::nullopt;
}

bool CSporkManager::SetSporkAddress(const std::string& strAddress)
{
    LOCK(cs);
    CTxDestination dest = DecodeDestination(strAddress);
    const PKHash* pkhash = std::get_if<PKHash>(&dest);
    if (!pkhash) {
        LogPrintf("CSporkManager::SetSporkAddress -- Failed to parse spork address\n");
        return false;
    }
    if (setSporkPubKeyIDs.insert(CKeyID(*pkhash)).second) {
        vSporkPubKeyIDsOrdered.emplace_back(*pkhash);
    }
    return true;
}

bool CSporkManager::SetRetiredSporkAddress(const std::string& strAddress)
{
    LOCK(cs);
    CTxDestination dest = DecodeDestination(strAddress);
    const PKHash* pkhash = std::get_if<PKHash>(&dest);
    if (!pkhash) {
        LogPrintf("CSporkManager::SetRetiredSporkAddress -- Failed to parse retired spork address\n");
        return false;
    }
    const CKeyID keyid(*pkhash);
    if (setSporkPubKeyIDs.count(keyid)) {
        LogPrintf("CSporkManager::SetRetiredSporkAddress -- Retired spork address is also an active one\n");
        return false;
    }
    setRetiredSporkPubKeyIDs.insert(keyid);
    return true;
}

std::map<int32_t, std::vector<std::pair<CKeyID, CSporkMessage>>> CSporkManager::GetSporkMessagesInRange(int32_t first, int32_t last) const
{
    std::map<int32_t, std::vector<std::pair<CKeyID, CSporkMessage>>> ret;
    LOCK(cs);
    for (const auto& [id, signers] : mapSporksActive) {
        if (id < first || id > last) continue;
        auto& v = ret[id];
        for (const auto& [keyid, spork] : signers) {
            v.emplace_back(keyid, spork);
        }
    }
    return ret;
}

std::vector<CKeyID> CSporkManager::GetSporkKeyIDs() const
{
    LOCK(cs);
    return vSporkPubKeyIDsOrdered;
}

void CSporkManager::SetSporkKeyEpoch(uint8_t nEpoch)
{
    LOCK(cs);
    nSporkKeyEpoch = nEpoch;
}

uint8_t CSporkManager::GetSporkKeyEpoch() const
{
    LOCK(cs);
    return nSporkKeyEpoch;
}

bool CSporkManager::SetMinSporkKeys(int minSporkKeys)
{
    LOCK(cs);
    if (int maxKeysNumber = setSporkPubKeyIDs.size(); (minSporkKeys <= maxKeysNumber / 2) || (minSporkKeys > maxKeysNumber)) {
        LogPrintf("CSporkManager::SetMinSporkKeys -- Invalid min spork signers number: %d\n", minSporkKeys);
        return false;
    }
    nMinSporkKeys = minSporkKeys;
    return true;
}

bool CSporkManager::SetPrivKey(const std::string& strPrivKey)
{
    CKey key;
    CPubKey pubKey;
    if (!CMessageSigner::GetKeysFromSecret(strPrivKey, key, pubKey)) {
        LogPrintf("CSporkManager::SetPrivKey -- Failed to parse private key\n");
        return false;
    }

    LOCK(cs);
    if (setSporkPubKeyIDs.find(pubKey.GetID()) == setSporkPubKeyIDs.end()) {
        LogPrintf("CSporkManager::SetPrivKey -- New private key does not belong to spork addresses\n");
        return false;
    }

    if (!CSporkMessage().Sign(key)) {
        LogPrintf("CSporkManager::SetPrivKey -- Test signing failed\n");
        return false;
    }

    // Test signing successful, proceed
    LogPrintf("CSporkManager::SetPrivKey -- Successfully initialized as spork signer\n");
    sporkPrivKey = key;
    return true;
}

std::string CSporkManager::ToString() const
{
    LOCK(cs);
    return strprintf("Sporks: %llu", mapSporksActive.size());
}

uint256 CSporkMessage::GetHash() const
{
    return SerializeHash(*this);
}

uint256 CSporkMessage::GetSignatureHash() const
{
    CHashWriter s(SER_GETHASH, 0);
    s << nSporkID;
    s << nValue;
    s << nTimeSigned;
    return s.GetHash();
}

bool CSporkMessage::Sign(const CKey& key)
{
    if (!key.IsValid()) {
        LogPrintf("CSporkMessage::Sign -- signing key is not valid\n");
        return false;
    }

    CKeyID pubKeyId = key.GetPubKey().GetID();

    // Hash scheme on mainnet and testnet (IsHashSigned), legacy message scheme elsewhere
    if (std::string strError; IsHashSigned()) {
        uint256 hash = GetSignatureHash();

        if (!CHashSigner::SignHash(hash, key, vchSig)) {
            LogPrintf("CSporkMessage::Sign -- SignHash() failed\n");
            return false;
        }

        if (!CHashSigner::VerifyHash(hash, pubKeyId, vchSig, strError)) {
            LogPrintf("CSporkMessage::Sign -- VerifyHash() failed, error: %s\n", strError);
            return false;
        }
    } else {
        std::string strMessage = ToString(nSporkID) + ToString(nValue) + ToString(nTimeSigned);

        if (!CMessageSigner::SignMessage(strMessage, vchSig, key)) {
            LogPrintf("CSporkMessage::Sign -- SignMessage() failed\n");
            return false;
        }

        if (!CMessageSigner::VerifyMessage(pubKeyId, vchSig, strMessage, strError)) {
            LogPrintf("CSporkMessage::Sign -- VerifyMessage() failed, error: %s\n", strError);
            return false;
        }
    }

    return true;
}

bool CSporkMessage::CheckSignature(const CKeyID& pubKeyId) const
{
    // Hash scheme on mainnet and testnet (IsHashSigned), legacy message scheme elsewhere
    if (std::string strError; IsHashSigned()) {
        uint256 hash = GetSignatureHash();

        if (!CHashSigner::VerifyHash(hash, pubKeyId, vchSig, strError)) {
            LogPrint(BCLog::SPORK, "CSporkMessage::CheckSignature -- VerifyHash() failed, error: %s\n", strError);
            return false;
        }
    } else {
        std::string strMessage = ToString(nSporkID) + ToString(nValue) + ToString(nTimeSigned);

        if (!CMessageSigner::VerifyMessage(pubKeyId, vchSig, strMessage, strError)) {
            LogPrint(BCLog::SPORK, "CSporkMessage::CheckSignature -- VerifyMessage() failed, error: %s\n", strError);
            return false;
        }
    }

    return true;
}

bool CSporkMessage::IsHashSigned()
{
    // Mainnet moved to the hash scheme in 0.21.0 with its new key set: the
    // message scheme signs the same bytes as the signmessage RPC, and its
    // undelimited decimal text can be split into id, value and time more
    // than one way. Regtest and devnet keep the message scheme.
    const std::string& network = Params().NetworkIDString();
    return network == CBaseChainParams::MAIN || network == CBaseChainParams::TESTNET;
}

std::string CSporkMessage::GetSignedMessage() const
{
    return ToString(nSporkID) + ToString(nValue) + ToString(nTimeSigned);
}

uint256 CSporkMessage::GetSignedDigest() const
{
    if (IsHashSigned()) return GetSignatureHash();
    CHashWriter ss(SER_GETHASH, 0);
    ss << MESSAGE_MAGIC;
    ss << GetSignedMessage();
    return ss.GetHash();
}

std::optional<CKeyID> CSporkMessage::GetSignerKeyID() const
{
    CPubKey pubkeyFromSig;
    if (!pubkeyFromSig.RecoverCompact(GetSignedDigest(), vchSig)) {
        return std::nullopt;
    }
    return {pubkeyFromSig.GetID()};
}

std::optional<CKeyID> CSporkMessage::GetLegacyMessageSignerKeyID() const
{
    CHashWriter ss(SER_GETHASH, 0);
    ss << MESSAGE_MAGIC;
    ss << GetSignedMessage();
    CPubKey pubkeyFromSig;
    if (!pubkeyFromSig.RecoverCompact(ss.GetHash(), vchSig)) {
        return std::nullopt;
    }
    return {pubkeyFromSig.GetID()};
}

void CSporkMessage::Relay(CConnman& connman) const
{
    CInv inv(MSG_SPORK, GetHash());
    // Peers on the old spork key set would ban us for sporks signed by the new keys.
    connman.RelayInv(inv, std::max(MIN_PEER_PROTO_VERSION, Params().SporkMinPeerProtoVersion()));
}
