// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_clock.hpp"
#include "padl/ptp/ptp_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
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
        (void)estimator.on_sync(now, now);
        estimator.on_delay_request();
        estimator.on_delay(now + (37 * NS_PER_SECOND), now);
    }
    EXPECT_TRUE(estimator.last_error() == 0);
    EXPECT_TRUE(estimator.is_locked() && (estimator.path_delay() == 0));
    EXPECT_TRUE(std::abs(estimator.map().at(now) - now) < 1000);
}

TEST(ptp_earliest, a_rate_that_was_locked_outlasts_an_error_that_loses_lock)
{
    Net net;
    auto& node = net.add(100, 1000);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 120, sources);
    int64_t const rate = net.time_map_of(node).parts_per_billion();
    sources[0].next_sync = NEVER;
    for (int i = 0; i < 16; ++i) {
        run(net, 0.125, sources);
        net.deliver(sources[0].sync(net.now_ns() + 10e6));
    }
    EXPECT_FALSE(net.is_valid(node));
    net.run(20);
    EXPECT_TRUE((node.clock.state() == PortState::master) && net.is_valid(node));
    EXPECT_TRUE(std::abs(net.time_map_of(node).parts_per_billion() - rate) < 1000);
}

TEST(ptp_earliest, it_does_not_lock_without_the_path_delay_of_a_master_that_answers)
{
    for (uint32_t seed = 1; seed <= 60; ++seed) {
        Net net{{}, seed};
        for (uint32_t i = 0; i < (seed % 20); ++i) {
            net.add(0, 1000, true).is_up = false;  // for another identity, and so other request times
        }
        (void)net.add(0, 2'500'000, false, EPOCH);
        auto& follower = net.add(20, 2'500'000, true);
        while ((!net.is_valid(follower)) && (net.seconds() < 60)) {
            net.step();
        }
        EXPECT_TRUE(std::abs(follower.clock.path_delay() - 5'000'000) < 100'000);
    }
}

TEST(ptp_earliest, a_timescale_is_not_announced_before_the_time_is_of_it)
{
    Net net;
    auto& node = net.add(0, 1000);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 40, sources);
    Source better{.id = 10, .priority = 50, .flags = FLAG_PTP_TIMESCALE};
    net.deliver(better.announce());
    net.run(1);
    net.deliver(better.announce());
    for (int i = 0; i < 2; ++i) {
        net.run(0.2);
        net.deliver(better.sync(net.now_ns() + 1.79e18));
    }
    net.run(20);
    EXPECT_TRUE(node.clock.state() == PortState::master);
    std::optional<AnnounceMessage> announce;
    for (int64_t now = net.local(node); !announce; now += 1'000'000) {
        if (auto const message = node.clock.poll(now)) {
            announce = parse_announce(message->bytes());
        }
    }
    EXPECT_TRUE(announce && (announce->header.flags.get() == 0));
    EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 1e6);
}

namespace {

/// A master by whose time Syncs and answers come, each after the same delay.
struct Steady
{
    static constexpr int64_t DELAY = 2'500'000;
    static constexpr int64_t INTERVAL = NS_PER_SECOND / 8;

    EarliestEstimator estimator{TimeMap{}};
    int64_t now{NS_PER_SECOND};
    int64_t step{0};

    [[nodiscard]] auto ptp() const -> int64_t { return EPOCH + now + (now / 20'000) + step; }  // 50 ppm fast
    void run(int const syncs)
    {
        for (int i = 0; i < syncs; ++i, now += INTERVAL) {
            (void)estimator.on_sync(ptp() - DELAY, now);
            if ((i % 3) == 1) {
                estimator.on_delay_request();
                estimator.on_delay(ptp() + DELAY, now);
            }
        }
    }
    [[nodiscard]] auto rate_error() const -> int64_t { return std::abs(estimator.map().parts_per_billion() - 50'000); }
};

}  // namespace

TEST(ptp_earliest, a_step_of_the_master_does_not_spoil_the_path_delay)
{
    for (int64_t const step : {-15'000'000, -10'000'000, -3'000'000, 3'000'000, 10'000'000, 30'000'000}) {
        for (int phase = 0; phase < 8; ++phase) {
            Steady master;
            master.run(960 + phase);
            EXPECT_TRUE(master.estimator.is_locked());
            master.step = step;
            for (int i = 0; i < 40 * 8; ++i) {
                master.run(3);
                bool const is_near = std::abs(master.estimator.path_delay() - Steady::DELAY) < 500'000;
                EXPECT_TRUE(is_near || (!master.estimator.is_locked()));
            }
            EXPECT_TRUE(master.estimator.is_locked());
            EXPECT_TRUE(std::abs(master.estimator.map().at(master.now) - master.ptp()) < 500'000);
        }
    }
}

TEST(ptp_earliest, a_rate_that_a_step_disturbed_is_not_kept)
{
    for (int64_t const step : {-15'000'000, 3'000'000, 10'000'000, 19'000'000}) {
        Steady master;
        master.run(960);
        master.step = step;
        for (int i = 0; (i < 8 * 5) && master.estimator.is_locked(); ++i) {
            master.run(1);
        }
        EXPECT_FALSE(master.estimator.is_locked());
        while ((!master.estimator.is_locked()) && (master.now < 300 * NS_PER_SECOND)) {
            master.run(3);
        }
        EXPECT_TRUE(master.estimator.is_locked() && (master.rate_error() < 50'000));
        master.run(8 * 2);
        master.estimator.lose_lock();
        EXPECT_TRUE(master.rate_error() < 5000);
    }
}

TEST(ptp_earliest, a_sync_is_not_paired_with_the_follow_up_of_an_earlier_run_of_the_master)
{
    OrdinaryClock<EarliestEstimator> clock{{.identity = identity(1), .is_follower_only = true}, 0};
    Source source{.id = 100, .priority = 1};
    constexpr int64_t INTERVAL = NS_PER_SECOND / 8;
    int64_t now = 0;
    auto const send = [&](uint16_t const sequence, bool const has_follow_up) {
        clock.receive(source.two_step_sync(sequence), now);
        if (has_follow_up) {
            clock.receive(source.follow_up(EPOCH + now, sequence), now + 1'000'000);
        }
        if ((sequence % 8) == 0) {
            clock.receive(source.announce(), now);
        }
        while (clock.poll(now)) {
        }
        now += INTERVAL;
    };
    clock.receive(source.announce(), 0);
    for (int i = 0; i < 320; ++i) {
        send(static_cast<uint16_t>(i - 318), i != 319);  // ends with 0, and with 1, whose Follow_Up is lost
    }
    EXPECT_TRUE(clock.time(now).has_value());
    now += INTERVAL * 4;
    for (uint16_t i = 0; i < 40; ++i) {
        send(i, true);
        EXPECT_TRUE(clock.time(now).has_value());
    }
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
