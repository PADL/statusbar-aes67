// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_clock.hpp"
#include "padl/ptp/ptp_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <print>
#include <utility>
#include <vector>

using namespace padl::ptp;
using namespace padl::ptp::test_support;

namespace {

using Clock = OrdinaryClock<EarliestEstimator>;
using Net = Network<Clock>;

/// A Sync, and the Follow_Up that has its time.
[[nodiscard]] auto two_step(Source& source, double const now_ns) -> std::pair<std::vector<uint8_t>, std::vector<uint8_t>>
{
    auto follow_up = source.sync(now_ns);
    auto sync = follow_up;
    sync[6] = FLAG_TWO_STEP >> 8;
    std::fill_n(sync.begin() + MessageHeader::LENGTH, Timestamp::LENGTH, uint8_t{0});
    follow_up[0] = static_cast<uint8_t>(MessageType::follow_up);
    return {sync, follow_up};
}

}  // namespace

TEST(ptp_earliest, it_follows_to_a_small_part_of_the_jitter)
{
    for (double const jitter_ns : {0.0, 200e3, 2e6}) {
        for (double const ppm : {-100.0, 0.0, 50.0}) {
            for (bool const is_one_step : {false, true}) {
                Net net{{.jitter_ns = jitter_ns, .is_one_step = is_one_step}};
                auto& master = net.add(0, 50'000, false, EPOCH);
                auto& follower = net.add(ppm, 50'000, true);
                net.run(70);
                double const error = net.worst(master, follower, 60);
                if (!is_one_step) {
                    std::println(
                        "{:4.1f} ms of jitter at {:4.0f} ppm: at most {:6.1f} us away, delay {:.1f} us of 100",
                        jitter_ns / 1e6,
                        ppm,
                        error / 1e3,
                        static_cast<double>(follower.clock.path_delay()) / 1e3);
                }
                EXPECT_TRUE(error < std::max(10e3, jitter_ns / 4));
            }
        }
    }
}

TEST(ptp_earliest, syncs_held_up_together_are_still_paired_and_do_not_move_the_time)
{
    Net net;
    auto& node = net.add(20, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 40, sources);
    sources[0].next_sync = NEVER;
    // For longer than lock lasts without one, Wi-Fi holds up 0.6 s of two-step Syncs, and then all of their Follow_Ups
    for (int batch = 0; batch < 20; ++batch) {
        std::vector<std::vector<uint8_t>> syncs;
        std::vector<std::vector<uint8_t>> follow_ups;
        for (int i = 0; i < 5; ++i) {
            auto const [sync, follow_up] = two_step(sources[0], net.now_ns());
            syncs.push_back(sync);
            follow_ups.push_back(follow_up);
            run(net, (i < 4) ? 0.12 : 0, sources);
        }
        for (auto const& packet : syncs) {
            net.deliver(packet);
        }
        for (auto const& packet : follow_ups) {
            net.deliver(packet);
        }
        run(net, 0.12, sources);
        EXPECT_TRUE(net.is_valid(node));
        EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 20'000);
    }
}

TEST(ptp_earliest, it_locks_without_a_path_delay_if_requests_are_not_answered)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 5, sources);
    EXPECT_FALSE(net.is_valid(node));
    run(net, 15, sources);
    EXPECT_TRUE(net.is_valid(node) && (node.clock.path_delay() == 0));
}

TEST(ptp_earliest, it_locks_if_the_caller_never_knows_when_messages_left)
{
    Clock clock{ClockConfig{.identity = identity(1), .is_follower_only = true}, 0};
    Source source{.id = 20, .priority = 100};
    for (int64_t now = 0; now < (25 * NS_PER_SECOND); now += NS_PER_SECOND / 8) {
        clock.receive(source.announce(), now);
        clock.receive(source.sync(static_cast<double>(now)), now);
        (void)clock.poll(now);
    }
    EXPECT_TRUE(clock.time(25 * NS_PER_SECOND).has_value());
}

TEST(ptp_earliest, a_second_in_which_every_sync_is_late_does_not_lose_lock)
{
    Net net;
    auto& node = net.add(20, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 40, sources);
    sources[0].next_sync = NEVER;
    for (int i = 0; i < 30; ++i) {
        double const late = ((i % 10) < 2) ? 50e6 : 0;  // two in ten seconds
        net.deliver(sources[0].sync(net.now_ns() - late));
        run(net, 1, sources);
        EXPECT_TRUE(net.is_valid(node));
        EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 20'000);
    }
}

TEST(ptp_earliest, a_master_that_steps_its_time_back_is_followed)
{
    Net net;
    auto& node = net.add(20, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 40, sources);
    sources[0].next_sync = NEVER;
    for (int i = 0; i < (30 * 8); ++i) {
        net.deliver(sources[0].sync(net.now_ns() - 15e9));
        run(net, 0.125, sources);
    }
    EXPECT_TRUE(net.is_valid(node));
    EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - (net.now_ns() - 15e9)) < 20'000);
}

TEST(ptp_earliest, a_round_trip_out_of_reason_is_ignored)
{
    EarliestEstimator estimator{TimeMap{}};
    int64_t now = 0;
    for (int i = 0; i < 160; ++i, now += NS_PER_SECOND / 8) {
        estimator.on_sync(now, now);
        estimator.on_delay_request();
        estimator.on_delay(now + (37 * NS_PER_SECOND), now);
    }
    EXPECT_TRUE(estimator.last_error() == 0);
    EXPECT_TRUE(estimator.is_locked() && (estimator.path_delay() == 0));
    EXPECT_TRUE(std::abs(estimator.map().at(now) - now) < 1000);
}

TEST(ptp_earliest, a_master_with_another_time_is_followed_afresh)
{
    Net net;
    auto& best = net.add(20, 1000, false, EPOCH);
    auto& second = net.add(0, 1000);
    auto& follower = net.add(-30, 1000, true);
    best.is_up = false;
    net.run(30);
    EXPECT_TRUE((follower.clock.grandmaster() == identity(2)) && (net.worst(second, follower, 5) < 50'000));
    best.is_up = true;
    net.run(6);
    EXPECT_TRUE((follower.clock.grandmaster() == identity(1)) && (!net.is_valid(follower)));
    net.run(12);  // its speed is not learnt from the jump
    EXPECT_TRUE(net.worst(best, follower, 5) < 20'000);
}

TEST_MAIN(padl_ptp, ptp_earliest_test)
