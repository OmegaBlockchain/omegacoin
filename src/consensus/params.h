// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2015 The Bitcoin Core developers
// Copyright (c) 2014-2023 The Dash Core developers
// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_CONSENSUS_PARAMS_H
#define BITCOIN_CONSENSUS_PARAMS_H

#include <uint256.h>
#include <llmq/params.h>

#include <limits>
#include <map>

namespace Consensus {

enum DeploymentPos {
    DEPLOYMENT_TESTDUMMY,
    DEPLOYMENT_CSV,     // Deployment of BIP68, BIP112, and BIP113.
    DEPLOYMENT_DIP0001, // Deployment of DIP0001 and lower transaction fees.
    DEPLOYMENT_BIP147,  // Deployment of BIP147 (NULLDUMMY)
    DEPLOYMENT_DIP0003, // Deployment of DIP0002 and DIP0003 (txv3 and deterministic MN lists)
    DEPLOYMENT_DIP0008, // Deployment of ChainLock enforcement
    DEPLOYMENT_REALLOC, // Deployment of Block Reward Reallocation
    DEPLOYMENT_DIP0020, // Deployment of DIP0020, DIP0021 and LMQ_100_67 quorums
    DEPLOYMENT_DIP0024, // Deployment of DIP0024 (Quorum Rotation) and decreased governance proposal fee
    DEPLOYMENT_V19,     // Deployment of Basic BLS, AssetLocks, EHF
    // NOTE: Also add new deployments to VersionBitsDeploymentInfo in versionbits.cpp
    MAX_VERSION_BITS_DEPLOYMENTS
};

/**
 * Struct for each individual consensus rule change using BIP9.
 */
struct BIP9Deployment {
    /** Bit position to select the particular bit in nVersion. */
    int bit;
    /** Start MedianTime for version bits miner confirmation. Can be a date in the past */
    int64_t nStartTime;
    /** Timeout/expiry MedianTime for the deployment attempt. */
    int64_t nTimeout;
    /** The number of past blocks (including the block under consideration) to be taken into account for locking in a fork. */
    int64_t nWindowSize{0};
    /** A starting number of blocks, in the range of 1..nWindowSize, which must signal for a fork in order to lock it in. */
    int64_t nThresholdStart{0};
    /** A minimum number of blocks, in the range of 1..nWindowSize, which must signal for a fork in order to lock it in. */
    int64_t nThresholdMin{0};
    /** A coefficient which adjusts the speed a required number of signaling blocks is decreasing from nThresholdStart to nThresholdMin at with each period. */
    int64_t nFalloffCoeff{0};
};

/**
 * Parameters that influence chain consensus.
 */
struct Params {
    uint256 hashGenesisBlock;
    uint256 hashDevnetGenesisBlock;
    int nSubsidyHalvingInterval;
    int nMasternodePaymentsStartBlock;
    int nMasternodePaymentsIncreaseBlock;
    int nMasternodePaymentsIncreasePeriod; // in blocks
    int nInstantSendConfirmationsRequired; // in blocks
    int nInstantSendKeepLock; // in blocks
    int nBudgetPaymentsStartBlock;
    int nBudgetPaymentsCycleBlocks;
    int nBudgetPaymentsWindowBlocks;
    int nSuperblockStartBlock;
    uint256 nSuperblockStartHash;
    int nSuperblockCycle; // in blocks
    int nSuperblockMaturityWindow; // in blocks
    int nGovernanceMinQuorum; // Min absolute vote count to trigger an action
    int nGovernanceFilterElements;
    int nMasternodeMinimumConfirmations;
    /** Block height and hash at which BIP34 becomes active */
    int BIP34Height;
    uint256 BIP34Hash;
    /** Block height at which BIP65 becomes active */
    int BIP65Height;
    /** Block height at which BIP66 becomes active */
    int BIP66Height;
    /** Block height at which DIP0001 becomes active */
    int DIP0001Height;
    /** Block height at which DIP0003 becomes active */
    int DIP0003Height;
    /** Block height at which DIP0003 becomes enforced */
    int DIP0003EnforcementHeight;
    uint256 DIP0003EnforcementHash;
    /** Block height at which DIP0008 becomes active */
    int DIP0008Height;
    /** Block height at which BRR becomes active */
    int BRRHeight;
    /** Block height at which Schnorr signatures (BIP340) become active */
    int nSchnorrHeight;
    /** Block height at which extended script element size (4096 bytes) becomes active */
    int nLargeElementsHeight;
    /** First block height at which the extended script element size no longer applies: stack
     *  items are limited to 520 bytes again. CONSENSUS (soft fork). INT_MAX: never ends. */
    int nLargeElementsEndHeight{std::numeric_limits<int>::max()};
    /** True when a block at nHeight may use stack items of up to 4096 bytes. */
    bool LargeElementsActive(int nHeight) const
    {
        return nHeight >= nLargeElementsHeight && nHeight < nLargeElementsEndHeight;
    }
    /** Block height at which SMSG room transactions (type 8) become active */
    int nSmsgRoomHeight;
    /** Block height at which confidential SMSG funding becomes active */
    int nConfidentialSmsgHeight;
    /** Block height at which High Performance masternodes (10000 OMEGA, 10 votes) become active */
    int nHPMasternodeHeight;
    /** Block height of the one-time phantom-masternode purge (hard-coded proTxHash exclusion).
     *  0 disables the purge. See PHANTOM_MN_REMEDIATION_PLAN.md. */
    int nPhantomPurgeHeight;
    /** Masternode liveness ban (BuildNewListFromBlock): from nHPMasternodeHeight, every
     *  `period` blocks, a masternode with no successful DKG within `lookback` blocks is banned
     *  unless registered (or revived) within `grace` blocks (`grace_after_purge` from
     *  nPhantomPurgeHeight). From nMNLivenessLookbackHeight all four derive from
     *  nMNLivenessLookback (0: no liveness ban) with the first release's ratios; below it they
     *  derive from nSuperblockCycle, as first released. Bans decide who is paid, which every
     *  block is checked against: never change the rule below a height already on the chain. */
    int nMNLivenessLookback{0};
    int nMNLivenessLookbackHeight{std::numeric_limits<int>::max()};
    /** Bounds 2 * lookback well inside int. */
    static constexpr int MAX_MN_LIVENESS_LOOKBACK = 1000000;
    struct MNLivenessRule {
        int lookback;          //!< 0: no liveness ban
        int period;
        int grace;
        int grace_after_purge;
    };
    MNLivenessRule MNLiveness(int nHeight) const
    {
        if (nHeight >= nMNLivenessLookbackHeight) {
            const int l = nMNLivenessLookback;
            return {l, l / 2 > 0 ? l / 2 : 1, 2 * l, l / 4};
        }
        return {nSuperblockCycle / 2, nSuperblockCycle / 4, nSuperblockCycle, nSuperblockCycle / 8};
    }
    /** Block height at which peers below FORK_3300000_MIN_PROTO_VERSION are disconnected.
     *  Set below nPhantomPurgeHeight so pre-purge nodes fall off before the split. 0 disables. */
    int nPhantomForkEnforcementHeight;
    /** Block height at which peers below FORK_3200000_MIN_PROTO_VERSION are disconnected */
    int nForkEnforcementHeight;
    /** Don't warn about unknown BIP 9 activations below this height.
     * This prevents us from warning about the CSV and DIP activations. */
    int MinBIP9WarningHeight;
    /**
     * Minimum blocks including miner confirmation of the total of nMinerConfirmationWindow blocks in a retargeting period,
     * (nPowTargetTimespan / nPowTargetSpacing) which is also used for BIP9 deployments.
     * Default BIP9Deployment::nThresholdStart value for deployments where it's not specified and for unknown deployments.
     * Examples: 1916 for 95%, 1512 for testchains.
     */
    uint32_t nRuleChangeActivationThreshold;
    // Default BIP9Deployment::nWindowSize value for deployments where it's not specified and for unknown deployments.
    uint32_t nMinerConfirmationWindow;
    BIP9Deployment vDeployments[MAX_VERSION_BITS_DEPLOYMENTS];
    /** Proof of work parameters */
    uint256 powLimit;
    bool fPowAllowMinDifficultyBlocks;
    bool fPowNoRetargeting;
    int64_t nPowTargetSpacing;
    int64_t nPowTargetTimespan;
    int nPowKGWHeight;
    int nPowDGWHeight;
    int nPowLWMAHeight;
    int nPowLWMAFixHeight = 0; // 0 disables the correction; otherwise apply it starting at this height
    int nLWMAWindow;
    /** Stall recovery ("emergency relief"), see GetEmergencyTarget in pow.cpp.
     *  From nPowEmergencyHeight a block stamped more than nPowEmergencyDelay seconds after its
     *  parent may use a target up to 2^(1 + (delta - delay) / step) times the LWMA target (capped
     *  at powLimit), and the future block time limit is nMaxFutureBlockTimeEmergency.
     *  0 disables. Only meaningful together with LWMA (nPowLWMAHeight). */
    int nPowEmergencyHeight = 0;
    int64_t nPowEmergencyDelay = 20 * 60;
    int64_t nPowEmergencyStep = 10 * 60;
    int64_t nMaxFutureBlockTimeEmergency = 10 * 60;
    /** Block height at which peers below FORK_3580000_MIN_PROTO_VERSION are disconnected.
     *  Set below nPowEmergencyHeight so old nodes fall off before the rule can split them. 0 disables. */
    int nPowEmergencyEnforcementHeight = 0;
    /** Governance pause (0.21.0). Superblocks cannot pay from nGovernancePauseHeight until the
     *  first superblock height at least one nSuperblockCycle after nGovernanceResumeHeight,
     *  whatever SPORK_9 says. Governance P2P and RPC are off while the tip is below
     *  nGovernanceResumeHeight. Resuming changes block validity, so the release that sets a
     *  real resume height must be mandatory with peer enforcement before it.
     *  std::numeric_limits<int>::max() as pause height disables the pause (test networks). */
    int nGovernancePauseHeight = std::numeric_limits<int>::max();
    int nGovernanceResumeHeight = 0;
    /** True when superblocks may not pay at nHeight (governance pause). CONSENSUS. */
    bool IsSuperblockPaused(int nHeight) const
    {
        if (nGovernancePauseHeight == std::numeric_limits<int>::max() || nHeight < nGovernancePauseHeight) return false;
        // Superblocks resume one full cycle after the resume height (saturating).
        const int64_t resume = int64_t{nGovernanceResumeHeight} + nSuperblockCycle;
        return int64_t{nHeight} < resume;
    }
    /** True when governance P2P, sync and RPC are off (governance pause configured and not yet resumed). */
    bool IsGovernanceNetworkPaused(int nTipHeight) const
    {
        return nGovernancePauseHeight != std::numeric_limits<int>::max() && nTipHeight < nGovernanceResumeHeight;
    }
    int64_t DifficultyAdjustmentInterval() const { return nPowTargetTimespan / nPowTargetSpacing; }
    /** Time at which paid SMSG becomes active */
    int64_t nPaidSmsgTime = 0;
    uint256 nMinimumChainWork;
    uint256 defaultAssumeValid;

    /** these parameters are only used on devnet and can be configured from the outside */
    int nMinimumDifficultyBlocks{0};
    int nHighSubsidyBlocks{0};
    int nHighSubsidyFactor{1};

    std::vector<LLMQParams> llmqs;
    LLMQType llmqTypeChainLocks;
    LLMQType llmqTypeInstantSend{LLMQType::LLMQ_NONE};
    LLMQType llmqTypeDIP0024InstantSend{LLMQType::LLMQ_NONE};
    LLMQType llmqTypePlatform{LLMQType::LLMQ_NONE};
    LLMQType llmqTypeMnhf{LLMQType::LLMQ_NONE};
};
} // namespace Consensus

#endif // BITCOIN_CONSENSUS_PARAMS_H
