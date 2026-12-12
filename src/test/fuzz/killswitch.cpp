// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <killswitch.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>

#include <cassert>
#include <cstdint>
#include <limits>

// Kill switch value codecs: never crash, never overflow, and every accepted
// value round-trips through its encoder with the documented bounds.
FUZZ_TARGET(killswitch_values)
{
    FuzzedDataProvider fdp(buffer.data(), buffer.size());
    const int64_t value = fdp.ConsumeIntegral<int64_t>();
    const size_t n_keys = fdp.ConsumeIntegralInRange<size_t>(0, 64);
    const uint8_t epoch = fdp.ConsumeIntegral<uint8_t>();
    const int64_t time_signed = fdp.ConsumeIntegral<int64_t>();

    if (const auto kv = killswitch::DecodeValue(value)) {
        assert((kv->mask & ~killswitch::MASK_ALL) == 0);
        if (kv->mask == 0) {
            assert(value == 0);
        } else {
            assert(kv->ttl_hours >= 1 && kv->ttl_hours <= killswitch::MAX_TTL_HOURS);
            assert(killswitch::EncodeValue(kv->mask, kv->ttl_hours) == value);
            if (const auto expiry = killswitch::ExpiryTime(time_signed, kv->ttl_hours)) {
                assert(*expiry > time_signed);
                assert(*expiry - time_signed == int64_t{kv->ttl_hours} * 3600);
            }
        }
    } else {
        assert(value != 0);
    }

    if (const auto mask = killswitch::DecodeVeto(value, n_keys, epoch)) {
        assert((*mask & ~killswitch::MASK_ALL) == 0);
        if (n_keys < killswitch::MASK_BITS) assert((*mask >> n_keys) == 0);
        assert(killswitch::VetoEpoch(value) == epoch);
        assert(killswitch::EncodeVeto(*mask, n_keys, epoch) == value);
    }

    (void)killswitch::IsValidRangeValue(fdp.ConsumeIntegralInRange<int32_t>(killswitch::SPORK_ID_FIRST, killswitch::SPORK_ID_RANGE_LAST),
                                        value, n_keys, epoch);
}
