// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_time_map.hpp"

#include "statusbar/test/test.hpp"

#include <cmath>
#include <cstdint>

using padl::ptp::TimeMap;

namespace {

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t EPOCH = 1'798'761'600 * SECOND;

[[nodiscard]] auto map_of(double const ppm) -> TimeMap
{
    return TimeMap{
        .local = 5 * SECOND, .ptp = EPOCH, .rate = static_cast<int32_t>(std::lround(ppm * 1e-6 * std::exp2(TimeMap::RATE_BITS)))};
}

[[nodiscard]] constexpr auto apart(int64_t const a, int64_t const b) -> int64_t
{
    return (a < b) ? (b - a) : (a - b);
}

}  // namespace

TEST(ptp_time_map, the_rate_counts_both_before_and_after_the_reference)
{
    auto const map = map_of(100);
    EXPECT_TRUE(map.at(5 * SECOND) == EPOCH);
    EXPECT_TRUE(apart(map.at(15 * SECOND), EPOCH + (10 * SECOND) + 1'000'000) <= 1);
    EXPECT_TRUE(apart(map.at(-5 * SECOND), EPOCH - (10 * SECOND) - 1'000'000) <= 1);
}

TEST(ptp_time_map, it_neither_overflows_nor_loses_precision_over_a_year)
{
    constexpr int64_t YEAR = int64_t{365} * 86400 * SECOND;
    for (double const ppm : {-1900.0, -50.0, 0.0, 50.0, 1900.0}) {
        auto const map = map_of(ppm);
        auto const gained = static_cast<int64_t>(static_cast<long double>(YEAR) * map.rate / std::exp2l(TimeMap::RATE_BITS));
        EXPECT_TRUE(apart(map.at(map.local + YEAR), EPOCH + YEAR + gained) <= 2);
    }
}

TEST(ptp_time_map, local_at_is_the_reverse_of_at)
{
    for (double const ppm : {-500.0, -3.0, 0.0, 200.0}) {
        auto const map = map_of(ppm);
        for (int64_t const elapsed : {int64_t{-3}, SECOND, 86400 * SECOND, -86400 * SECOND}) {
            int64_t const local = map.local + elapsed;
            EXPECT_TRUE(apart(map.local_at(map.at(local)), local) <= 2);
        }
    }
}

TEST(ptp_time_map, the_rate_is_given_in_parts_per_billion)
{
    EXPECT_TRUE(apart(map_of(25).parts_per_billion(), 25'000) <= 1);
    EXPECT_TRUE(apart(map_of(-25).parts_per_billion(), -25'000) <= 1);
}

TEST_MAIN(padl_ptp, ptp_time_map_test)
