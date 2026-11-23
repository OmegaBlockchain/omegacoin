// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <chainparams.h>
#include <miner.h>
#include <primitives/block.h>
#include <util/time.h>

#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <vector>

// Block template timestamps must satisfy the header time rules enforced in
// ContextualCheckBlockHeader: later than median time past and, from
// nPowLWMAHeight, at least nPowTargetSpacing / 2 after the parent. Before this
// was enforced in the miner, CreateNewBlock failed TestBlockValidity with
// time-too-close for 30 s after every block, and for up to two hours after a
// block stamped near the future-time limit.

namespace {

constexpr int64_t BASE_TIME = 1'700'000'000;
constexpr int CHAIN_LEN = 60; // tip height 59, next block height 60

struct TimeChain {
    std::vector<CBlockIndex> blocks;
    explicit TimeChain(int64_t spacing, int64_t tip_offset = 0) : blocks(CHAIN_LEN)
    {
        for (int i = 0; i < CHAIN_LEN; ++i) {
            blocks[i].nHeight = i;
            blocks[i].nTime = BASE_TIME + i * spacing;
            blocks[i].pprev = i > 0 ? &blocks[i - 1] : nullptr;
            blocks[i].BuildSkip();
        }
        blocks.back().nTime += tip_offset;
    }
    const CBlockIndex* Tip() const { return &blocks.back(); }
};

Consensus::Params LwmaParams(int lwma_height)
{
    auto consensus = CreateChainParams(CBaseChainParams::MAIN)->GetConsensus();
    consensus.nPowLWMAHeight = lwma_height;
    return consensus;
}

int64_t TemplateTime(const CBlockIndex* tip, const Consensus::Params& consensus, int64_t now, uint32_t initial_time = 0)
{
    SetMockTime(now);
    CBlockHeader header;
    header.nTime = initial_time;
    UpdateTime(&header, consensus, tip);
    SetMockTime(0);
    return header.nTime;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(miner_time_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(minimum_time_lwma_active)
{
    const auto consensus = LwmaParams(50);
    BOOST_REQUIRE_EQUAL(consensus.nPowTargetSpacing, 60);
    const TimeChain chain(consensus.nPowTargetSpacing);
    const CBlockIndex* tip = chain.Tip();
    const int64_t parent = tip->GetBlockTime();

    // parent + 30 dominates median time past + 1
    BOOST_CHECK(tip->GetMedianTimePast() + 1 < parent + 30);
    BOOST_CHECK_EQUAL(GetMinimumBlockTime(tip, consensus), parent + 30);
}

BOOST_AUTO_TEST_CASE(minimum_time_lwma_inactive)
{
    // next block height 60 < 61: the minimum gap rule is not active
    const auto consensus = LwmaParams(61);
    const TimeChain chain(consensus.nPowTargetSpacing);
    const CBlockIndex* tip = chain.Tip();
    BOOST_CHECK_EQUAL(GetMinimumBlockTime(tip, consensus), tip->GetMedianTimePast() + 1);
    // unchanged behaviour: a template 5 s after the parent is allowed
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, tip->GetBlockTime() + 5), tip->GetBlockTime() + 5);
}

BOOST_AUTO_TEST_CASE(minimum_time_activation_boundary)
{
    const TimeChain chain(60);
    const CBlockIndex* tip = chain.Tip(); // next height 60
    BOOST_CHECK_EQUAL(GetMinimumBlockTime(tip, LwmaParams(60)), tip->GetBlockTime() + 30);
    BOOST_CHECK_EQUAL(GetMinimumBlockTime(tip, LwmaParams(61)), tip->GetMedianTimePast() + 1);
}

BOOST_AUTO_TEST_CASE(minimum_time_median_dominates)
{
    // Synthetic chain (not reachable under the gap rule, where the parent is
    // always the newest timestamp): the parent is stamped so far back that
    // MTP + 1 is the binding bound. The result must never be <= MTP.
    const auto consensus = LwmaParams(50);
    TimeChain chain(10);
    CBlockIndex& tip = chain.blocks.back();
    tip.nTime = chain.blocks[49].nTime;
    const int64_t mtp = tip.GetMedianTimePast();
    BOOST_REQUIRE(tip.GetBlockTime() + 30 < mtp + 1);
    BOOST_CHECK_EQUAL(GetMinimumBlockTime(&tip, consensus), mtp + 1);
}

BOOST_AUTO_TEST_CASE(update_time_respects_minimum_gap)
{
    const auto consensus = LwmaParams(50);
    const TimeChain chain(consensus.nPowTargetSpacing);
    const CBlockIndex* tip = chain.Tip();
    const int64_t parent = tip->GetBlockTime();

    // Regression: clock 5 s after the parent used to give parent + 5 (time-too-close)
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 5), parent + 30);
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent), parent + 30);
    // Exact boundary
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 29), parent + 30);
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 30), parent + 30);
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 31), parent + 31);
    // Normal case: wall clock well past the minimum
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 100), parent + 100);
}

BOOST_AUTO_TEST_CASE(update_time_never_lowers_time)
{
    const auto consensus = LwmaParams(50);
    const TimeChain chain(consensus.nPowTargetSpacing);
    const CBlockIndex* tip = chain.Tip();
    const int64_t parent = tip->GetBlockTime();
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, parent + 5, parent + 500), parent + 500);
}

BOOST_AUTO_TEST_CASE(update_time_after_future_dated_parent)
{
    // Parent stamped near the two-hour future limit relative to our clock.
    // Previously every template failed time-too-close until the clock caught
    // up (a two-hour mining halt); now the template follows the parent.
    const auto consensus = LwmaParams(50);
    constexpr int64_t FUTURE = 2 * 60 * 60 - 60;
    const TimeChain chain(consensus.nPowTargetSpacing, FUTURE);
    const CBlockIndex* tip = chain.Tip();
    const int64_t parent = tip->GetBlockTime();
    const int64_t now = parent - FUTURE;
    BOOST_CHECK_EQUAL(TemplateTime(tip, consensus, now), parent + 30);
    // still within the future limit from this node's view
    BOOST_CHECK(parent + 30 <= now + 2 * 60 * 60);
}

BOOST_AUTO_TEST_SUITE_END()
