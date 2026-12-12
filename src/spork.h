// Copyright (c) 2014-2022 The Dash Core developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_SPORK_H
#define BITCOIN_SPORK_H

#include <hash.h>
#include <key.h>
#include <net.h>
#include <pubkey.h>
#include <saltedhasher.h>
#include <sync.h>
#include <uint256.h>

#include <array>
#include <deque>
#include <map>
#include <set>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

class CConnman;
class CNode;
class CDataStream;

class CSporkMessage;
class CSporkManager;

/*
    Don't ever reuse these IDs for other sporks
    - This would result in old clients getting confused about which spork is for what
*/
enum SporkId : int32_t {
    SPORK_2_INSTANTSEND_ENABLED                            = 10001,
    SPORK_3_INSTANTSEND_BLOCK_FILTERING                    = 10002,
    SPORK_9_SUPERBLOCKS_ENABLED                            = 10008,
    SPORK_17_QUORUM_DKG_ENABLED                            = 10016,
    SPORK_19_CHAINLOCKS_ENABLED                            = 10018,
    SPORK_21_QUORUM_ALL_CONNECTED                          = 10020,
    SPORK_23_QUORUM_POSE                                   = 10022,

    // Omega network kill switch, 1-of-n OR rule (killswitch.h). Range 10100..10199 is reserved.
    SPORK_OMEGA_KILL_SMSG_NET                              = 10100,
    SPORK_OMEGA_KILL_SMSG_LOCAL                            = 10101,
    SPORK_OMEGA_KILL_TROLLBOX                              = 10102,
    SPORK_OMEGA_KILL_ROOMS                                 = 10103,
    SPORK_OMEGA_KILL_ANCHOR                                = 10104,
    SPORK_OMEGA_KILL_P2P_SERVICES                          = 10105,
    SPORK_OMEGA_KILL_MEMPOOL_SPECIAL                       = 10106,
    SPORK_OMEGA_KILL_MEMPOOL_SCRIPT                        = 10107,
    SPORK_OMEGA_KILL_WALLET_RPC                            = 10108,
    SPORK_OMEGA_KILL_QT                                    = 10109,
    SPORK_OMEGA_KILL_GATEWAY                               = 10110,
    SPORK_OMEGA_KILL_APP                                   = 10111,
    // Veto: a key named by every other key has no kill effect (killswitch.h).
    SPORK_OMEGA_KILL_VETO                                  = 10199,

    SPORK_INVALID                                          = -1,
};
template<> struct is_serializable_enum<SporkId> : std::true_type {};

namespace std
{
    template<> struct hash<SporkId>
    {
        std::size_t operator()(SporkId const& id) const noexcept
        {
            return std::hash<int>{}(id);
        }
    };
}

using SporkValue = int64_t;
struct CSporkDef
{
    SporkId sporkId{SPORK_INVALID};
    SporkValue defaultValue{0};
    std::string_view name;
};

#define MAKE_SPORK_DEF(name, defaultValue) CSporkDef{name, defaultValue, #name}
[[maybe_unused]] static constexpr std::array<CSporkDef, 20> sporkDefs = {
    MAKE_SPORK_DEF(SPORK_2_INSTANTSEND_ENABLED,            4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_3_INSTANTSEND_BLOCK_FILTERING,    4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_9_SUPERBLOCKS_ENABLED,            4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_17_QUORUM_DKG_ENABLED,            4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_19_CHAINLOCKS_ENABLED,            4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_21_QUORUM_ALL_CONNECTED,          4070908800ULL), // OFF
    MAKE_SPORK_DEF(SPORK_23_QUORUM_POSE,                   4070908800ULL), // OFF
    // Kill sporks: value 0 = nothing killed. Never read them with IsSporkActive/GetSporkValue.
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_SMSG_NET,              0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_SMSG_LOCAL,            0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_TROLLBOX,              0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_ROOMS,                 0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_ANCHOR,                0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_P2P_SERVICES,          0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_MEMPOOL_SPECIAL,       0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_MEMPOOL_SCRIPT,        0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_WALLET_RPC,            0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_QT,                    0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_GATEWAY,               0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_APP,                   0),
    MAKE_SPORK_DEF(SPORK_OMEGA_KILL_VETO,                  0),
};
#undef MAKE_SPORK_DEF
extern std::unique_ptr<CSporkManager> sporkManager;

/**
 * Sporks are network parameters used primarily to prevent forking and turn
 * on/off certain features. They are a soft consensus mechanism.
 *
 * We use 2 main classes to manage the spork system.
 *
 * SporkMessages - low-level constructs which contain the sporkID, value,
 *                 signature and a signature timestamp
 * SporkManager  - a higher-level construct which manages the naming, use of
 *                 sporks, signatures and verification, and which sporks are active according
 *                 to this node
 */

/**
 * CSporkMessage is a low-level class used to encapsulate Spork messages and
 * serialize them for transmission to other peers. This includes the internal
 * spork ID, value, spork signature and timestamp for the signature.
 */
class CSporkMessage
{
private:
    std::vector<unsigned char> vchSig;

public:
    SporkId nSporkID{0};
    SporkValue nValue{0};
    int64_t nTimeSigned{0};

    CSporkMessage(SporkId nSporkID, SporkValue nValue, int64_t nTimeSigned) :
        nSporkID(nSporkID),
        nValue(nValue),
        nTimeSigned(nTimeSigned)
        {}

    CSporkMessage() = default;

    SERIALIZE_METHODS(CSporkMessage, obj)
    {
        READWRITE(obj.nSporkID, obj.nValue, obj.nTimeSigned, obj.vchSig);
    }

    /**
     * GetHash returns the double-sha256 hash of the serialized spork message.
     */
    uint256 GetHash() const;

    /**
     * GetSignatureHash returns the hash of the serialized spork message
     * without the signature included. The intent of this method is to get the
     * hash to be signed.
     */
    uint256 GetSignatureHash() const;

    /**
     * Sign will sign the spork message with the given key.
     */
    bool Sign(const CKey& key);

    /**
     * CheckSignature will ensure the spork signature matches the provided public
     * key hash.
     */
    bool CheckSignature(const CKeyID& pubKeyId) const;

    /**
     * GetSignerKeyID is used to recover the spork address of the key used to
     * sign this spork message.
     *
     * This method was introduced along with the multi-signer sporks feature,
     * in order to identify which spork key signed this message.
     */
    std::optional<CKeyID> GetSignerKeyID() const;

    /**
     * Signer under the legacy message scheme, whatever this network uses. Only
     * for recognising sporks of retired keys signed before a scheme change.
     */
    std::optional<CKeyID> GetLegacyMessageSignerKeyID() const;

    //! The compact signature (65 bytes when valid), read only.
    const std::vector<unsigned char>& GetSignature() const { return vchSig; }

    /**
     * Signature scheme, exposed so light clients can verify sporks themselves
     * (getkillswitch "proof"). Same rules as Sign/CheckSignature/GetSignerKeyID:
     * - IsHashSigned() (mainnet and testnet): compact signature over GetSignatureHash().
     * - otherwise (regtest, devnet): compact signature over
     *   SHA256d(ser(MESSAGE_MAGIC) || ser(GetSignedMessage())).
     */
    static bool IsHashSigned();
    //! Decimal nSporkID, nValue and nTimeSigned concatenated (message-signed networks).
    std::string GetSignedMessage() const;
    //! The 32-byte digest the compact signature covers on this network.
    uint256 GetSignedDigest() const;

    /**
     * Relay is used to send this spork message to other peers.
     */
    void Relay(CConnman& connman) const;
};

/**
 * CSporkManager is a higher-level class which manages the node's spork
 * messages, rules for which sporks should be considered active/inactive, and
 * processing for certain sporks (e.g. spork 12).
 */
class CSporkManager
{
private:
    static constexpr std::string_view SERIALIZATION_VERSION_STRING = "CSporkManager-Version-2";

    mutable Mutex cs_mapSporksCachedActive;
    mutable std::unordered_map<const SporkId, bool> mapSporksCachedActive GUARDED_BY(cs_mapSporksCachedActive);

    mutable Mutex cs_mapSporksCachedValues;
    mutable std::unordered_map<SporkId, SporkValue> mapSporksCachedValues GUARDED_BY(cs_mapSporksCachedValues);

    mutable Mutex cs;

    std::unordered_map<uint256, CSporkMessage, StaticSaltedHasher> mapSporksByHash GUARDED_BY(cs);
    std::unordered_map<SporkId, std::map<CKeyID, CSporkMessage> > mapSporksActive GUARDED_BY(cs);

    std::set<CKeyID> setSporkPubKeyIDs GUARDED_BY(cs);
    //! Same keys in configured order; the kill switch veto names keys by this index.
    std::vector<CKeyID> vSporkPubKeyIDsOrdered GUARDED_BY(cs);
    std::set<CKeyID> setRetiredSporkPubKeyIDs GUARDED_BY(cs);
    int nMinSporkKeys GUARDED_BY(cs) {std::numeric_limits<int>::max()};
    CKey sporkPrivKey GUARDED_BY(cs);

    /**
     * Verified sporks from an active key, held instead of stored: signed more
     * than killswitch::MAX_FUTURE_SIGNED_SECONDS ahead of adjusted time (up to
     * SPORK_MAX_FUTURE_SECONDS), or arriving faster than the per-key pace
     * (SPORK_UPDATE_BURST, then one per SPORK_UPDATE_INTERVAL_SECONDS).
     * Accepted by ProcessPendingSporks. Newest per (spork, key) only: bounded
     * by the known spork IDs times the number of keys.
     */
    std::map<std::pair<SporkId, CKeyID>, CSporkMessage> mapPendingSporks GUARDED_BY(cs);
    /** Per (spork, key) update budget: tokens left and time of the last refill (GetTime). */
    std::map<std::pair<SporkId, CKeyID>, std::pair<int, int64_t>> mapSporkUpdateBudget GUARDED_BY(cs);
    //! Key-set epoch named by veto values (killswitch.h); bumped by a key rotation.
    uint8_t nSporkKeyEpoch GUARDED_BY(cs){0};
    /**
     * Hashes of sporks held as pending or dropped without storing (retired
     * signer). Inv announcements of them are not requested again and pushed
     * copies are skipped before the signature recovery. FIFO, bounded.
     */
    std::set<uint256> setIgnoredSporkHashes GUARDED_BY(cs);
    std::deque<uint256> dequeIgnoredSporkHashes GUARDED_BY(cs);
    static constexpr size_t MAX_IGNORED_SPORK_HASHES = 1000;

public:
    //! Sporks signed further ahead of adjusted time than this are ignored (never stored or held, no ban).
    static constexpr int64_t SPORK_MAX_FUTURE_SECONDS = 2 * 60 * 60;
    //! Per (spork, key): this many updates at once, then one per SPORK_UPDATE_INTERVAL_SECONDS; the rest are held.
    static constexpr int SPORK_UPDATE_BURST = 3;
    static constexpr int64_t SPORK_UPDATE_INTERVAL_SECONDS = 60;

private:
    void RememberIgnoredSporkHash(const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(cs);

    //! True when keyIDSigner has no stored message for this spork signed at the same time or later.
    bool IsNewerThanStored(const CSporkMessage& spork, const CKeyID& keyIDSigner) const EXCLUSIVE_LOCKS_REQUIRED(cs);
    /**
     * Stores a verified spork that IsNewerThanStored. The message it replaces
     * is dropped from mapSporksByHash and remembered as ignored, so storage
     * stays at one message per (spork, key).
     */
    void StoreLocked(const CSporkMessage& spork, const CKeyID& keyIDSigner, const std::string& strLogMsg) EXCLUSIVE_LOCKS_REQUIRED(cs);
    //! Consume one update for (spork, key) at nNow; false when its pace is used up.
    bool TakeUpdateToken(const std::pair<SporkId, CKeyID>& key, int64_t nNow) EXCLUSIVE_LOCKS_REQUIRED(cs);
    //! Hold a verified spork for ProcessPendingSporks (newest per (spork, key)).
    void HoldPending(const CSporkMessage& spork, const CKeyID& keyIDSigner, const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(cs);
    //! Signed by a retired key, under this network's scheme or the legacy message scheme.
    bool IsRetiredSigner(const CSporkMessage& spork, const std::optional<CKeyID>& opt_keyIDSigner) const EXCLUSIVE_LOCKS_REQUIRED(cs);

    /**
     * SporkValueIfActive is used to get the value agreed upon by the majority
     * of signed spork messages for a given Spork ID.
     */
    std::optional<SporkValue> SporkValueIfActive(SporkId nSporkID) const EXCLUSIVE_LOCKS_REQUIRED(cs);

public:

    CSporkManager() = default;

    template<typename Stream>
    void Serialize(Stream &s) const LOCKS_EXCLUDED(cs)
    {
        // We don't serialize pubkey ids because pubkeys should be
        // hardcoded or be set with cmdline or options, should
        // not reuse pubkeys from previous omegad run.
        // We don't serialize private key to prevent its leakage.
        LOCK(cs);
        s << SERIALIZATION_VERSION_STRING << mapSporksByHash << mapSporksActive;
    }

    template<typename Stream>
    void Unserialize(Stream &s) LOCKS_EXCLUDED(cs)
    {
        LOCK(cs);
        std::string strVersion;
        s >> strVersion;
        if (strVersion != SERIALIZATION_VERSION_STRING) {
            return;
        }
        s >> mapSporksByHash >> mapSporksActive;
    }

    /**
     * Clear is used to clear all in-memory active spork messages. Since spork
     * public and private keys are set in init.cpp, we do not clear them here.
     *
     * This method was introduced along with the spork cache.
     */
    void Clear() LOCKS_EXCLUDED(cs);

    /**
     * CheckAndRemove is defined to fulfill an interface as part of the on-disk
     * cache used to cache sporks between runs. If sporks that are restored
     * from cache do not have valid signatures when compared against the
     * current spork private keys, they are removed from in-memory storage.
     *
     * This method was introduced along with the spork cache.
     */
    void CheckAndRemove() LOCKS_EXCLUDED(cs);

    /**
     * ProcessMessage is used to call ProcessSpork and ProcessGetSporks. See below
     */
    void ProcessMessage(CNode& peer, CConnman& connman, std::string_view msg_type, CDataStream& vRecv);

    /**
     * ProcessSpork is used to handle the 'spork' p2p message.
     *
     * For 'spork', it validates the spork and adds it to the internal spork storage and
     * performs any necessary processing.
     */
    void ProcessSpork(const CNode& peer, CConnman& connman, CDataStream& vRecv) LOCKS_EXCLUDED(cs);


    /**
     * ProcessGetSporks is used to handle the 'getsporks' p2p message.
     *
     * For 'getsporks', it sends active sporks to the requesting peer.
     */
    void ProcessGetSporks(CNode& peer, CConnman& connman) LOCKS_EXCLUDED(cs);

    /**
     * SignSpork signs a new value with the key from SetPrivKey and stores it
     * here, without relaying it (offline signing: sporksign RPC). Signed at
     * max(now, this key's latest stored or held message + 1). std::nullopt and
     * strError on failure.
     */
    std::optional<CSporkMessage> SignSpork(SporkId nSporkID, SporkValue nValue, std::string& strError) LOCKS_EXCLUDED(cs);

    /**
     * RelaySignedSpork checks a spork signed elsewhere (sporkrelay RPC) with
     * the rules peers apply, stores it and relays it. No pace limit: local
     * operator action. Returns an error text, empty on success.
     */
    std::string RelaySignedSpork(const CSporkMessage& spork, CConnman& connman) LOCKS_EXCLUDED(cs);

    /**
     * UpdateSpork is used by the spork RPC command to set a new spork value, sign
     * and broadcast the spork message. On failure the reason goes to strErrorRet
     * when given.
     */
    bool UpdateSpork(SporkId nSporkID, SporkValue nValue, CConnman& connman, std::string* strErrorRet = nullptr) LOCKS_EXCLUDED(cs);

    /**
     * IsSporkActive returns a bool for time-based sporks, and should be used
     * to determine whether the spork can be considered active or not.
     * For value-based sporks such as SPORK_5_INSTANTSEND_MAX_VALUE, the spork
     * value should not be considered a timestamp, but an integer value
     * instead, and therefore this method doesn't make sense and should not be
     * used.
     */
    bool IsSporkActive(SporkId nSporkID) const;

    /**
     * GetSporkValue returns the spork value given a Spork ID. If no active spork
     * message has yet been received by the node, it returns the default value.
     */
    SporkValue GetSporkValue(SporkId nSporkID) const LOCKS_EXCLUDED(cs);

    /**
     * GetSporkIDByName returns the internal Spork ID given the spork name.
     */
    static SporkId GetSporkIDByName(std::string_view strName);

    /**
     * GetSporkByHash returns a spork message given a hash of the spork message.
     *
     * This is used when a requesting peer sends a MSG_SPORK inventory message with
     * the hash, to quickly lookup and return the full spork message. We maintain a
     * hash-based index of sporks for this reason, and this function is the access
     * point into that index.
     */
    std::optional<CSporkMessage> GetSporkByHash(const uint256& hash) const LOCKS_EXCLUDED(cs);

    /**
     * HaveSporkHash is true for a spork that is stored, held as pending or was
     * dropped on purpose: no need to request it from peers (AlreadyHave).
     */
    bool HaveSporkHash(const uint256& hash) const LOCKS_EXCLUDED(cs);

    /**
     * ProcessPendingSporks accepts held sporks that are now inside the time
     * window and within their key's pace (same rules as ProcessSpork),
     * refreshes the kill switch and relays them. Run periodically.
     */
    void ProcessPendingSporks(CConnman& connman) LOCKS_EXCLUDED(cs);

    //! Number of held sporks (tests).
    size_t PendingSporkCount() const LOCKS_EXCLUDED(cs);

    //! True for an ID in sporkDefs or in the kill switch range 10100..10199. Others are never stored.
    static bool IsKnownSporkId(SporkId nSporkID);

    /**
     * SetSporkAddress is used to set a public key ID which will be used to
     * verify spork signatures.
     *
     * This can be called multiple times to add multiple keys to the set of
     * valid spork signers.
     */
    bool SetSporkAddress(const std::string& strAddress) LOCKS_EXCLUDED(cs);

    /**
     * SetMinSporkKeys is used to set the required spork signer threshold, for
     * a spork to be considered active.
     *
     * This value must be at least a majority of the total number of spork
     * keys, and for obvious reasons cannot be larger than that number.
     */
    bool SetMinSporkKeys(int minSporkKeys) LOCKS_EXCLUDED(cs);

    /**
     * SetRetiredSporkAddress adds a former spork address. Sporks signed by it are
     * dropped silently (no ban), so peers still relaying them during a key
     * rotation are not disconnected. Fails if the address is an active spork address.
     */
    bool SetRetiredSporkAddress(const std::string& strAddress) LOCKS_EXCLUDED(cs);

    /**
     * GetSporkMessagesInRange returns, for every spork ID in [first, last] that
     * has stored messages, each signer's latest message. Read only; used by the
     * kill switch, which applies its own 1-of-n rule per signer.
     */
    std::map<int32_t, std::vector<std::pair<CKeyID, CSporkMessage>>> GetSporkMessagesInRange(int32_t first, int32_t last) const LOCKS_EXCLUDED(cs);

    /**
     * GetSporkKeyIDs returns the active spork keys in the order they were
     * configured (vSporkAddresses or -sporkaddr). Kill switch veto indices refer
     * to this order.
     */
    std::vector<CKeyID> GetSporkKeyIDs() const LOCKS_EXCLUDED(cs);

    //! Key-set epoch (CChainParams::SporkKeyEpoch) that veto values must name.
    void SetSporkKeyEpoch(uint8_t nEpoch) LOCKS_EXCLUDED(cs);
    uint8_t GetSporkKeyEpoch() const LOCKS_EXCLUDED(cs);

    /**
     * SetPrivKey is used to set a spork key to enable setting / signing of
     * spork values.
     *
     * This will return false if the private key does not match any spork
     * address in the set of valid spork signers (see SetSporkAddress).
     */
    bool SetPrivKey(const std::string& strPrivKey) LOCKS_EXCLUDED(cs);

    /**
     * ToString returns the string representation of the SporkManager.
     */
    std::string ToString() const LOCKS_EXCLUDED(cs);
};

#endif // BITCOIN_SPORK_H
