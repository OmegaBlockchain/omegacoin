// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <amount.h>
#include <validation.h>

#include <test/util/setup_common.h>

#include <limits>

#include <boost/test/unit_test.hpp>

// Pins GetMasternodePayment (src/validation.cpp) as it is: 80 % of the block value,
// 50 % above height 33000, 30 % above 66000, computed as CAmount * double and truncated.
// The masternode payment is consensus (bad-cb-payee), so any change to these outputs is a
// fork. A rewrite in integer arithmetic must keep every value below, including the last one.
BOOST_FIXTURE_TEST_SUITE(masternode_payment_tests, BasicTestingSetup)

namespace {
struct PaymentCase {
    int height;
    CAmount block_value;
    CAmount expected;
};

constexpr int INT_MAX_HEIGHT = std::numeric_limits<int>::max();

const PaymentCase CASES[] = {
    // Tier boundaries: the rate changes after 33000 and after 66000, not at them.
    {0, 10 * COIN, 8 * COIN},
    {33000, 123456789, 98765431},
    {33001, 123456789, 61728394},
    {66000, 123456789, 61728394},
    {66001, 123456789, 37037036},
    {INT_MAX_HEIGHT, 10 * COIN, 3 * COIN},
    // Regtest values seen in tests: block 1 premine, feature_dip3 (height 174), BRR test.
    {1, 580000 * COIN, 464000 * COIN},
    {174, 10 * COIN, 8 * COIN},
    {2500, 4185584, 3348467},
    // Small amounts truncate toward zero.
    {100, 0, 0},
    {100, 1, 0},
    {100, 2, 1},
    {100, 3, 2},
    {100, 7, 5},
    {40000, 1, 0},
    {40000, 3, 1},
    {40000, 7, 3},
    {70000, 1, 0},
    {70000, 3, 0},
    {70000, 7, 2},
    // MAX_MONEY in each tier.
    {100, MAX_MONEY, 1680000000000000},
    {40000, MAX_MONEY, 1050000000000000},
    {70000, MAX_MONEY, 630000000000000},
    // Double rounding: exact 4/5 of this value is 1375761250007652.8, truncated ...652, but
    // value * 0.80 rounds to ...653.0 in double, so the function returns one satoshi more.
    {100, 1719701562509566, 1375761250007653},
};
} // namespace

BOOST_AUTO_TEST_CASE(payment_by_height)
{
    for (const PaymentCase& c : CASES) {
        BOOST_CHECK_MESSAGE(GetMasternodePayment(c.height, c.block_value) == c.expected,
                            "height " << c.height << " value " << c.block_value << ": got "
                                      << GetMasternodePayment(c.height, c.block_value) << ", expected " << c.expected);
    }
}

BOOST_AUTO_TEST_CASE(realloc_height_ignored)
{
    // Block reward reallocation has no effect in Omega: the third argument is unused.
    for (const PaymentCase& c : CASES) {
        for (const int realloc_height : {0, 1, 2500, c.height, INT_MAX_HEIGHT}) {
            BOOST_CHECK_MESSAGE(GetMasternodePayment(c.height, c.block_value, realloc_height) == c.expected,
                                "height " << c.height << " value " << c.block_value << " realloc " << realloc_height);
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
