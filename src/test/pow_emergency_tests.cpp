// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <miner.h>
#include <pow.h>
#include <primitives/block.h>
#include <util/time.h>

#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <vector>

// Stall-recovery fork ("emergency relief"): from nPowEmergencyHeight a block stamped more
// than nPowEmergencyDelay after its parent may use a target 2^(1 + (delta - delay) / step)
// times the LWMA target, capped at powLimit; validation accepts any canonical nBits between
// the LWMA value and the relief value; the future block time limit drops to 10 minutes.

namespace {

constexpr int64_t BASE_TIME = 1'700'000'000;
constexpr int CHAIN_LEN = 100; // tip height 99, next block height 100

struct BitsChain {
    std::vector<CBlockIndex> blocks;
    BitsChain(int64_t spacing, uint32_t bits) : blocks(CHAIN_LEN)
    {
        for (int i = 0; i < CHAIN_LEN; ++i) {
            blocks[i].nHeight = i;
            blocks[i].nTime = BASE_TIME + i * spacing;
            blocks[i].nBits = bits;
            blocks[i].pprev = i > 0 ? &blocks[i - 1] : nullptr;
            blocks[i].BuildSkip();
        }
    }
    const CBlockIndex* Tip() const { return &blocks.back(); }
};

// Mainnet rules with LWMA (corrected formula) from genesis and relief from fork_height.
Consensus::Params ReliefParams(int fork_height)
{
    auto consensus = CreateChainParams(CBaseChainParams::MAIN)->GetConsensus();
    consensus.nPowKGWHeight = 0;
    consensus.nPowDGWHeight = 0;
    consensus.nPowLWMAHeight = 0;
    consensus.nPowLWMAFixHeight = 1;
    consensus.nPowEmergencyHeight = fork_height;
    consensus.nPowEmergencyEnforcementHeight = 0;
    return consensus;
}

unsigned int BitsAt(const CBlockIndex* tip, const Consensus::Params& consensus, int64_t delta)
{
    CBlockHeader header;
    header.nTime = tip->GetBlockTime() + delta;
    return GetNextWorkRequired(tip, &header, consensus);
}

unsigned int Shifted(unsigned int bits, unsigned int steps, const Consensus::Params& consensus)
{
    const arith_uint256 pow_limit = UintToArith256(consensus.powLimit);
    arith_uint256 target;
    target.SetCompact(bits);
    for (unsigned int i = 0; i < steps; ++i) {
        target <<= 1;
        if (target > pow_limit) return pow_limit.GetCompact();
    }
    return target.GetCompact();
}

arith_uint256 Target(unsigned int bits)
{
    arith_uint256 target;
    target.SetCompact(bits);
    return target;
}

constexpr uint32_t HIGH_DIFF_BITS = 0x1b0404cbU; // far below powLimit, room for many doublings

} // namespace

BOOST_FIXTURE_TEST_SUITE(pow_emergency_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(mainnet_parameters)
{
    const auto main = CreateChainParams(CBaseChainParams::MAIN)->GetConsensus();
    BOOST_CHECK_EQUAL(main.nPowEmergencyHeight, 3580000);
    BOOST_CHECK_EQUAL(main.nPowEmergencyEnforcementHeight, 3578500);
    BOOST_CHECK_EQUAL(main.nPowEmergencyDelay, 1200);
    BOOST_CHECK_EQUAL(main.nPowEmergencyStep, 600);
    BOOST_CHECK_EQUAL(main.nMaxFutureBlockTimeEmergency, 600);
    BOOST_CHECK(main.nMaxFutureBlockTimeEmergency < main.nPowEmergencyDelay);
    BOOST_CHECK(main.nPowEmergencyHeight > main.nPowLWMAFixHeight);

    for (const auto& network : {CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        const auto other = CreateChainParams(network)->GetConsensus();
        BOOST_CHECK_EQUAL(other.nPowEmergencyHeight, 0);
        BOOST_CHECK_EQUAL(other.nPowEmergencyEnforcementHeight, 0);
    }
}

BOOST_AUTO_TEST_CASE(no_relief_before_fork_height)
{
    const BitsChain chain(60, HIGH_DIFF_BITS);
    const auto consensus = ReliefParams(CHAIN_LEN + 1); // next block is one below the fork
    BOOST_CHECK(!IsEmergencyReliefActive(chain.Tip(), consensus));

    const unsigned int lwma = BitsAt(chain.Tip(), consensus, 60);
    for (const int64_t delta : {int64_t{1201}, int64_t{3600}, int64_t{10 * 24 * 3600}}) {
        BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, delta), lwma);
        CBlockHeader header;
        header.nTime = chain.Tip()->GetBlockTime() + delta;
        unsigned int hard, easy;
        GetNextWorkRequiredRange(chain.Tip(), &header, consensus, hard, easy);
        BOOST_CHECK_EQUAL(hard, lwma);
        BOOST_CHECK_EQUAL(easy, lwma);
    }

    // Disabled (0) behaves the same.
    BOOST_CHECK(!IsEmergencyReliefActive(chain.Tip(), ReliefParams(0)));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), ReliefParams(0), 7200), lwma);
}

BOOST_AUTO_TEST_CASE(relief_schedule)
{
    const BitsChain chain(60, HIGH_DIFF_BITS);
    const auto consensus = ReliefParams(CHAIN_LEN); // next block is the fork block
    BOOST_REQUIRE(IsEmergencyReliefActive(chain.Tip(), consensus));
    const unsigned int lwma = BitsAt(chain.Tip(), consensus, 30);
    BOOST_CHECK_EQUAL(lwma, BitsAt(chain.Tip(), ReliefParams(0), 30)); // plain LWMA

    // Up to and including the delay: plain LWMA.
    for (const int64_t delta : {int64_t{30}, int64_t{60}, int64_t{600}, int64_t{1199}, int64_t{1200}}) {
        BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, delta), lwma);
    }
    // One doubling just past the delay, a further doubling every 600 s.
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 1201), Shifted(lwma, 1, consensus));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 1799), Shifted(lwma, 1, consensus));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 1800), Shifted(lwma, 2, consensus));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 2399), Shifted(lwma, 2, consensus));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 2400), Shifted(lwma, 3, consensus));
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 1200 + 600 * 9), Shifted(lwma, 10, consensus));

    // Range: hard is LWMA, easy is the relief value; GetNextWorkRequired returns easy.
    CBlockHeader header;
    header.nTime = chain.Tip()->GetBlockTime() + 1800;
    unsigned int hard, easy;
    GetNextWorkRequiredRange(chain.Tip(), &header, consensus, hard, easy);
    BOOST_CHECK_EQUAL(hard, lwma);
    BOOST_CHECK_EQUAL(easy, Shifted(lwma, 2, consensus));
    BOOST_CHECK_EQUAL(GetNextWorkRequired(chain.Tip(), &header, consensus), easy);
}

BOOST_AUTO_TEST_CASE(relief_capped_at_pow_limit)
{
    auto consensus = ReliefParams(CHAIN_LEN);
    const unsigned int pow_limit_bits = UintToArith256(consensus.powLimit).GetCompact();
    const BitsChain chain(60, pow_limit_bits);
    const unsigned int lwma = BitsAt(chain.Tip(), consensus, 30);

    // Already at the limit: relief cannot go further.
    BOOST_CHECK_EQUAL(BitsAt(chain.Tip(), consensus, 1201), pow_limit_bits);
    BOOST_CHECK(Target(lwma) <= UintToArith256(consensus.powLimit));

    // Very long stalls and step counts beyond 256 saturate without undefined behaviour.
    const BitsChain hard_chain(60, HIGH_DIFF_BITS);
    BOOST_CHECK_EQUAL(BitsAt(hard_chain.Tip(), consensus, 10LL * 24 * 3600), pow_limit_bits);
    const int64_t max_delta = int64_t{std::numeric_limits<uint32_t>::max()} - hard_chain.Tip()->GetBlockTime();
    BOOST_CHECK_EQUAL(BitsAt(hard_chain.Tip(), consensus, max_delta), pow_limit_bits);
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, std::numeric_limits<int64_t>::max() / 2, consensus), pow_limit_bits);
    consensus.nPowEmergencyStep = 1;
    BOOST_CHECK_EQUAL(BitsAt(hard_chain.Tip(), consensus, 1200 + 1000), pow_limit_bits);
    consensus.nPowEmergencyStep = 0; // misconfiguration is treated as 1 s, never a division by zero
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, 1200 + 300, consensus), pow_limit_bits);
}

BOOST_AUTO_TEST_CASE(emergency_bits_direct)
{
    const auto consensus = ReliefParams(1);
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, -100000, consensus), HIGH_DIFF_BITS);
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, 0, consensus), HIGH_DIFF_BITS);
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, 1200, consensus), HIGH_DIFF_BITS);
    BOOST_CHECK_EQUAL(GetEmergencyBits(HIGH_DIFF_BITS, 1201, consensus), Shifted(HIGH_DIFF_BITS, 1, consensus));
    // Exact doubling of the decoded target, re-encoded once.
    BOOST_CHECK(Target(GetEmergencyBits(HIGH_DIFF_BITS, 1201, consensus)) == (Target(HIGH_DIFF_BITS) << 1));
}

BOOST_AUTO_TEST_CASE(permitted_bits)
{
    const auto consensus = ReliefParams(1);
    // Canonical compact whose mantissa ends in a zero byte, so the same value also has a
    // non-canonical encoding: 0x1b123400 == 0x1c001234.
    const unsigned int hard = 0x1b123400U;
    const unsigned int hard_non_canonical = 0x1c001234U;
    BOOST_REQUIRE(Target(hard).GetCompact() == hard);
    BOOST_REQUIRE(Target(hard_non_canonical) == Target(hard));
    const unsigned int easy = Shifted(hard, 2, consensus); // 4x easier
    const arith_uint256 hard_target = Target(hard);

    // Single-value range: strict equality, exactly the pre-fork rule.
    BOOST_CHECK(IsPermittedBits(hard, hard, hard));
    BOOST_CHECK(!IsPermittedBits(easy, hard, hard));
    BOOST_CHECK(!IsPermittedBits(Shifted(hard, 1, consensus), hard, hard));
    BOOST_CHECK(!IsPermittedBits(hard_non_canonical, hard, hard));

    // Bounds and values between them.
    BOOST_CHECK(IsPermittedBits(hard, hard, easy));
    BOOST_CHECK(IsPermittedBits(easy, hard, easy));
    const unsigned int mid = arith_uint256(hard_target * 3).GetCompact();
    BOOST_CHECK(IsPermittedBits(mid, hard, easy));
    BOOST_CHECK(IsPermittedBits(Shifted(hard, 1, consensus), hard, easy));

    // Outside the range.
    BOOST_CHECK(!IsPermittedBits(arith_uint256(hard_target / 2).GetCompact(), hard, easy));      // harder than LWMA
    BOOST_CHECK(!IsPermittedBits(arith_uint256(hard_target - 1).GetCompact(), hard, easy));      // harder by rounding
    BOOST_CHECK(!IsPermittedBits(Shifted(hard, 3, consensus), hard, easy));         // easier than relief
    BOOST_CHECK(!IsPermittedBits(arith_uint256(Target(easy) + Target(easy) / 64).GetCompact(), hard, easy));

    // Malformed encodings, even of in-range values.
    BOOST_CHECK(!IsPermittedBits(hard_non_canonical, hard, easy));                   // non-canonical
    BOOST_CHECK(!IsPermittedBits(0x00000000U, hard, easy));                          // zero
    BOOST_CHECK(!IsPermittedBits(mid | 0x00800000U, hard, easy));                    // negative
    BOOST_CHECK(!IsPermittedBits(0xff123456U, hard, easy));                          // overflow
}

BOOST_AUTO_TEST_CASE(future_block_time_limit)
{
    const auto consensus = ReliefParams(500);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(0, consensus), MAX_FUTURE_BLOCK_TIME);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(499, consensus), 2 * 60 * 60);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(500, consensus), 10 * 60);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(5'000'000, consensus), 10 * 60);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(5'000'000, ReliefParams(0)), MAX_FUTURE_BLOCK_TIME);

    const auto main = CreateChainParams(CBaseChainParams::MAIN)->GetConsensus();
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(3579999, main), 7200);
    BOOST_CHECK_EQUAL(GetMaxFutureBlockTime(3580000, main), 600);
}

BOOST_AUTO_TEST_CASE(relief_inactive_on_fixed_difficulty_networks)
{
    const BitsChain chain(60, HIGH_DIFF_BITS);
    auto consensus = ReliefParams(1);
    consensus.fPowNoRetargeting = true;
    BOOST_CHECK(!IsEmergencyReliefActive(chain.Tip(), consensus));
    consensus.fPowNoRetargeting = false;
    consensus.fPowAllowMinDifficultyBlocks = true;
    BOOST_CHECK(!IsEmergencyReliefActive(chain.Tip(), consensus));
    consensus.fPowAllowMinDifficultyBlocks = false;
    consensus.nPowLWMAHeight = CHAIN_LEN + 1;
    BOOST_CHECK(!IsEmergencyReliefActive(chain.Tip(), consensus));
    consensus.nPowLWMAHeight = 0;
    BOOST_CHECK(IsEmergencyReliefActive(chain.Tip(), consensus));
}

BOOST_AUTO_TEST_CASE(update_time_takes_relief)
{
    const BitsChain chain(60, HIGH_DIFF_BITS);
    const int64_t parent = chain.Tip()->GetBlockTime();

    const auto active = ReliefParams(CHAIN_LEN);
    const unsigned int lwma = BitsAt(chain.Tip(), active, 30);
    CBlockHeader header;
    header.nTime = parent + 30;
    header.nBits = lwma;
    SetMockTime(parent + 1800);
    UpdateTime(&header, active, chain.Tip());
    BOOST_CHECK_EQUAL(header.nTime, parent + 1800);
    BOOST_CHECK_EQUAL(header.nBits, Shifted(lwma, 2, active));

    // Before the fork height UpdateTime leaves nBits alone (mainnet fPowAllowMinDifficultyBlocks is false).
    const auto inactive = ReliefParams(CHAIN_LEN + 1);
    CBlockHeader header2;
    header2.nTime = parent + 30;
    header2.nBits = lwma;
    UpdateTime(&header2, inactive, chain.Tip());
    BOOST_CHECK_EQUAL(header2.nTime, parent + 1800);
    BOOST_CHECK_EQUAL(header2.nBits, lwma);
    SetMockTime(0);
}

BOOST_AUTO_TEST_CASE(relief_properties_randomised)
{
    SeedInsecureRand(SeedRand::ZEROS);
    const auto consensus = ReliefParams(1);
    const arith_uint256 pow_limit = UintToArith256(consensus.powLimit);
    for (int i = 0; i < 20000; ++i) {
        // Random valid target at or below powLimit.
        arith_uint256 target = UintToArith256(InsecureRand256()) >> (InsecureRandRange(200) + 12);
        if (target == 0 || target > pow_limit) continue;
        const unsigned int hard = target.GetCompact();
        const int64_t delta = static_cast<int64_t>(InsecureRandRange(4'000'000)) - 100'000;
        const int64_t later = delta + static_cast<int64_t>(InsecureRandRange(100'000));
        const unsigned int easy = GetEmergencyBits(hard, delta, consensus);
        const unsigned int easier = GetEmergencyBits(hard, later, consensus);

        BOOST_CHECK(Target(hard) <= Target(easy));
        BOOST_CHECK(Target(easy) <= pow_limit);
        BOOST_CHECK(Target(easy) <= Target(easier)); // monotonic in delta
        if (delta <= consensus.nPowEmergencyDelay) BOOST_CHECK_EQUAL(easy, hard);
        BOOST_CHECK(IsPermittedBits(hard, hard, easy));
        BOOST_CHECK(IsPermittedBits(easy, hard, easy));
        // Determinism.
        BOOST_CHECK_EQUAL(GetEmergencyBits(hard, delta, consensus), easy);
    }
}

BOOST_AUTO_TEST_SUITE_END()
