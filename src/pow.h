// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2015 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_POW_H
#define BITCOIN_POW_H

#include <consensus/params.h>

#include <stdint.h>

class CBlockHeader;
class CBlockIndex;
class uint256;

unsigned int GetNextWorkRequired(const CBlockIndex* pindexLast, const CBlockHeader *pblock, const Consensus::Params&);
unsigned int CalculateNextWorkRequired(const CBlockIndex* pindexLast, int64_t nFirstBlockTime, const Consensus::Params&);

/** True if stall recovery ("emergency relief") applies to the block built on pindexLast:
 *  nPowEmergencyHeight reached and the LWMA path in GetNextWorkRequired is the one in use. */
bool IsEmergencyReliefActive(const CBlockIndex* pindexLast, const Consensus::Params&);

/** Relief for a block stamped nDelta seconds after its parent: nBitsLwma unchanged up to
 *  nPowEmergencyDelay, then the target doubles once and again every nPowEmergencyStep,
 *  capped at powLimit. Pure function of its inputs. */
unsigned int GetEmergencyBits(unsigned int nBitsLwma, int64_t nDelta, const Consensus::Params&);

/** Range of nBits a block built on pindexLast may carry: nBitsHard is the LWMA value, nBitsEasy
 *  the relief value for pblock's timestamp. Both equal GetNextWorkRequired when relief is not
 *  active. GetNextWorkRequired returns nBitsEasy. */
void GetNextWorkRequiredRange(const CBlockIndex* pindexLast, const CBlockHeader* pblock, const Consensus::Params&,
                              unsigned int& nBitsHard, unsigned int& nBitsEasy);

/** True if nBits is permitted for the range: exactly nBitsHard when the range is a single value
 *  (the pre-fork equality rule); otherwise a canonical, positive, non-overflowing compact whose
 *  target lies between the hard and easy targets (inclusive). */
bool IsPermittedBits(unsigned int nBits, unsigned int nBitsHard, unsigned int nBitsEasy);

/** Future block time limit for a block at nHeight (MAX_FUTURE_BLOCK_TIME before the stall-recovery fork). */
int64_t GetMaxFutureBlockTime(int nHeight, const Consensus::Params&);


/** Check whether a block hash satisfies the proof-of-work requirement specified by nBits */
bool CheckProofOfWork(uint256 hash, unsigned int nBits, const Consensus::Params&);

#endif // BITCOIN_POW_H
