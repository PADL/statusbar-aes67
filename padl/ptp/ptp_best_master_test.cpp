// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_best_master.hpp"

#include "padl/ptp/ptp_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>

using namespace padl::ptp;
using padl::ptp::test_support::Source;

namespace {

constexpr int64_t SECOND = NS_PER_SECOND;

/// Has the source announce; true if that qualifies it.
auto note(CandidateTable& table, Source& source, double const seconds) -> bool
{
    return table.note(parse_announce(source.announce()).value_or(AnnounceMessage{}), static_cast<int64_t>(seconds * 1e9)) !=
        nullptr;
}

}  // namespace

TEST(ptp_best_master, ranks_compare_in_the_order_of_the_data_set_comparison)
{
    MasterRank const base{
        .priority1 = 9,
        .clock_class = 9,
        .clock_accuracy = 9,
        .clock_variance = 9,
        .priority2 = 9,
        .grandmaster = ClockIdentity{uint64_t{9}},
        .steps_removed = 9};
    MasterRank worse_later = base;
    worse_later.clock_class = 200;
    worse_later.priority1 = 8;
    EXPECT_TRUE(worse_later < base);
    worse_later = base;
    worse_later.grandmaster = ClockIdentity{uint64_t{8}};
    worse_later.steps_removed = 200;
    EXPECT_TRUE(worse_later < base);
    worse_later = base;
    worse_later.steps_removed = 8;
    worse_later.sender = ClockIdentity{uint64_t{200}};
    EXPECT_TRUE(worse_later < base);
}

TEST(ptp_best_master, a_master_qualifies_with_its_second_announce_and_not_a_repeat)
{
    CandidateTable table;
    Source source{.id = 1, .priority = 1};
    EXPECT_FALSE(note(table, source, 0));
    --source.announce_sequence;
    EXPECT_FALSE(note(table, source, 0.1));
    EXPECT_TRUE(table.best(SECOND) == nullptr);
    EXPECT_TRUE(note(table, source, 1));
    EXPECT_TRUE(table.best(SECOND) != nullptr);
}

TEST(ptp_best_master, one_that_stops_is_first_passed_over_and_then_forgotten)
{
    CandidateTable table;
    Source source{.id = 1, .priority = 1, .log_interval = 1};
    (void)note(table, source, 0);
    (void)note(table, source, 2);
    EXPECT_TRUE(table.best(7 * SECOND) != nullptr);
    EXPECT_TRUE(table.best(8 * SECOND) == nullptr);  // three intervals
    table.expire(9 * SECOND);
    EXPECT_TRUE(table.longest_window() == 8 * SECOND);
    table.expire(10 * SECOND);  // four
    EXPECT_TRUE(table.longest_window() == 0);
}

TEST(ptp_best_master, a_full_table_keeps_the_best)
{
    CandidateTable table;
    for (uint8_t id = 1; id <= 8; ++id) {
        Source source{.id = id, .priority = static_cast<uint8_t>(100 - id)};
        (void)note(table, source, 0);
        EXPECT_TRUE(note(table, source, 1));
        EXPECT_TRUE(table.best(SECOND)->rank.priority1 == 100 - id);
    }
    Source worst{.id = 9, .priority = 200};
    (void)note(table, worst, 1);
    EXPECT_FALSE(note(table, worst, 1.1));
}

TEST(ptp_best_master, one_of_middling_rank_has_the_place_of_the_worst)
{
    CandidateTable table;
    for (uint8_t id = 1; id <= CandidateTable::CAPACITY; ++id) {
        Source source{.id = id, .priority = static_cast<uint8_t>(10 * id)};
        (void)note(table, source, 0);
        (void)note(table, source, 1);
    }
    Source middling{.id = 9, .priority = 25};
    (void)note(table, middling, 1);
    EXPECT_TRUE(note(table, middling, 1.1));
    for (uint8_t id = 1; id < CandidateTable::CAPACITY; ++id) {
        Source source{.id = id, .priority = static_cast<uint8_t>(10 * id), .announce_sequence = 2};
        EXPECT_TRUE(note(table, source, 1.2));
    }
    Source worst{.id = CandidateTable::CAPACITY, .priority = 50, .announce_sequence = 2};
    EXPECT_FALSE(note(table, worst, 1.2));
}

TEST(ptp_best_master, better_ones_that_announce_too_seldom_leave_a_place_for_one_that_does_not)
{
    CandidateTable table;
    std::array<Source, CandidateTable::CAPACITY> seldom{};
    for (size_t i = 0; i < seldom.size(); ++i) {
        seldom[i] = Source{.id = static_cast<uint8_t>(i + 1), .priority = static_cast<uint8_t>(i + 10)};
    }
    Source regular{.id = 9, .priority = 100};
    int qualified = 0;
    for (int second = 0; second < 60; ++second) {
        table.expire(second * SECOND);
        for (auto& source : seldom) {  // all together, which leaves no place for most of the time
            EXPECT_FALSE(((second % 5) == 0) && note(table, source, second));
        }
        qualified += note(table, regular, second + 0.5) ? 1 : 0;
    }
    EXPECT_TRUE(qualified > 10);
}

TEST(ptp_best_master, an_interval_out_of_reason_is_a_second)
{
    EXPECT_TRUE(interval_ns(-3) == SECOND / 8);
    EXPECT_TRUE(interval_ns(4) == 16 * SECOND);
    EXPECT_TRUE(interval_ns(6) == SECOND);
    EXPECT_TRUE(interval_ns(6, 6) == 64 * SECOND);
    EXPECT_TRUE(interval_ns(0x7f) == SECOND);
    EXPECT_TRUE(interval_ns(-128) == SECOND);
}

TEST_MAIN(padl_ptp, ptp_best_master_test)
