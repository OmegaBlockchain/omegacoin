// Copyright (c) 2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <pow.h>
#include <primitives/block.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <test/fuzz/util.h>

#include <cassert>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

void initialize_pow()
{
    SelectParams(CBaseChainParams::MAIN);
}

FUZZ_TARGET_INIT(pow, initialize_pow)
{
    FuzzedDataProvider fuzzed_data_provider(buffer.data(), buffer.size());
    const Consensus::Params& consensus_params = Params().GetConsensus();
    std::vector<CBlockIndex> blocks;
    const uint32_t fixed_time = fuzzed_data_provider.ConsumeIntegral<uint32_t>();
    const uint32_t fixed_bits = fuzzed_data_provider.ConsumeIntegral<uint32_t>();
    while (fuzzed_data_provider.remaining_bytes() > 0) {
        const std::optional<CBlockHeader> block_header = ConsumeDeserializable<CBlockHeader>(fuzzed_data_provider);
        if (!block_header) {
            continue;
        }
        CBlockIndex current_block{*block_header};
        {
            CBlockIndex* previous_block = !blocks.empty() ? &blocks[fuzzed_data_provider.ConsumeIntegralInRange<size_t>(0, blocks.size() - 1)] : nullptr;
            const int current_height = (previous_block != nullptr && previous_block->nHeight != std::numeric_limits<int>::max()) ? previous_block->nHeight + 1 : 0;
            if (fuzzed_data_provider.ConsumeBool()) {
                current_block.pprev = previous_block;
            }
            if (fuzzed_data_provider.ConsumeBool()) {
                current_block.nHeight = current_height;
            }
            if (fuzzed_data_provider.ConsumeBool()) {
                current_block.nTime = fixed_time + current_height * consensus_params.nPowTargetSpacing;
            }
            if (fuzzed_data_provider.ConsumeBool()) {
                current_block.nBits = fixed_bits;
            }
            if (fuzzed_data_provider.ConsumeBool()) {
                current_block.nChainWork = previous_block != nullptr ? previous_block->nChainWork + GetBlockProof(*previous_block) : arith_uint256{0};
            } else {
                current_block.nChainWork = ConsumeArithUInt256(fuzzed_data_provider);
            }
            blocks.push_back(current_block);
        }
        {
            (void)GetBlockProof(current_block);
            (void)CalculateNextWorkRequired(&current_block, fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(0, std::numeric_limits<int64_t>::max()), consensus_params);
            if (current_block.nHeight != std::numeric_limits<int>::max() && current_block.nHeight - (consensus_params.DifficultyAdjustmentInterval() - 1) >= 0) {
                (void)GetNextWorkRequired(&current_block, &(*block_header), consensus_params);
            }
        }
        {
            const CBlockIndex* to = &blocks[fuzzed_data_provider.ConsumeIntegralInRange<size_t>(0, blocks.size() - 1)];
            const CBlockIndex* from = &blocks[fuzzed_data_provider.ConsumeIntegralInRange<size_t>(0, blocks.size() - 1)];
            const CBlockIndex* tip = &blocks[fuzzed_data_provider.ConsumeIntegralInRange<size_t>(0, blocks.size() - 1)];
            try {
                (void)GetBlockProofEquivalentTime(*to, *from, *tip, consensus_params);
            } catch (const uint_error&) {
            }
        }
        {
            const std::optional<uint256> hash = ConsumeDeserializable<uint256>(fuzzed_data_provider);
            if (hash) {
                (void)CheckProofOfWork(*hash, fuzzed_data_provider.ConsumeIntegral<unsigned int>(), consensus_params);
            }
        }
    }
}

FUZZ_TARGET_INIT(pow_emergency, initialize_pow)
{
    // Stall-recovery relief: invariants for any LWMA-like input and any block gap.
    FuzzedDataProvider fuzzed_data_provider(buffer.data(), buffer.size());
    Consensus::Params consensus_params = Params().GetConsensus();
    consensus_params.nPowEmergencyDelay = fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(0, 1 << 20);
    consensus_params.nPowEmergencyStep = fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(-10, 1 << 20);
    const arith_uint256 pow_limit = UintToArith256(consensus_params.powLimit);

    const unsigned int hard_in = fuzzed_data_provider.ConsumeIntegral<unsigned int>();
    bool negative = false, overflow = false;
    arith_uint256 hard_target;
    hard_target.SetCompact(hard_in, &negative, &overflow);
    if (negative || overflow || hard_target == 0 || hard_target > pow_limit) return;
    const unsigned int hard = hard_target.GetCompact();

    const int64_t delta = fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(-(int64_t{1} << 32), int64_t{1} << 32);
    const int64_t later = delta + fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(0, int64_t{1} << 32);
    const unsigned int easy = GetEmergencyBits(hard, delta, consensus_params);
    const unsigned int easier = GetEmergencyBits(hard, later, consensus_params);

    arith_uint256 easy_target, easier_target;
    easy_target.SetCompact(easy);
    easier_target.SetCompact(easier);
    assert(hard_target <= easy_target);
    assert(easy_target <= pow_limit);
    assert(easy_target <= easier_target);
    if (delta <= consensus_params.nPowEmergencyDelay) assert(easy == hard);
    assert(IsPermittedBits(hard, hard, easy));
    assert(IsPermittedBits(easy, hard, easy));

    // Any other nBits is permitted only if it is canonical and inside the range.
    const unsigned int candidate = fuzzed_data_provider.ConsumeIntegral<unsigned int>();
    if (IsPermittedBits(candidate, hard, easy)) {
        arith_uint256 t;
        bool n = false, o = false;
        t.SetCompact(candidate, &n, &o);
        assert(!n && !o && t != 0);
        assert(candidate == hard || candidate == easy || t.GetCompact() == candidate);
        assert(hard_target <= t && t <= easy_target);
    }
}
