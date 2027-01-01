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

using Clock = OrdinaryClock<AveragingEstimator>;
using Net = Network<Clock>;

/// Two clocks, of which the first is the better. How far the other is from it once both have settled.
auto follow_error(char const* const name, Impairments const& impairments) -> double
{
    Net net{impairments};
    auto& master = net.add(40, 500, false, EPOCH);
    auto& follower = net.add(-60, 25000);
    net.run(60);
    // two Announces lost in a row are enough to leave a master for a second, but not to lose its time
    bool const is_following = (follower.clock.state() == PortState::follower) || (impairments.loss > 0);
    EXPECT_TRUE((master.clock.state() == PortState::master) && is_following);
    double const error = net.worst(master, follower, 30);
    std::println("{:24} at most {:7.0f} ns away, delay {} ns", name, error, follower.clock.path_delay());
    EXPECT_TRUE((master.sent[1] == 0) && (follower.sent[1] > 40));
    EXPECT_TRUE(net.time_of(follower) > EPOCH);
    return error;
}

}  // namespace

//
// Time
//

TEST(ptp_clock, a_follower_has_the_masters_time)
{
    EXPECT_TRUE(follow_error("quiet", {}) < 100);
    EXPECT_TRUE(follow_error("one step", {.is_one_step = true}) < 100);
    EXPECT_TRUE(follow_error("Follow_Up before Sync", {.is_reordered = true}) < 800'000);  // half of what delays only the Sync
}

TEST(ptp_clock, a_follower_has_the_masters_time_on_a_poor_network)
{
    EXPECT_TRUE(follow_error("1 us of jitter", {.jitter_ns = 1000}) < 2000);
    EXPECT_TRUE(follow_error("transparent switch", {.residence_ns = 50000, .is_transparent = true}) < 200);
    EXPECT_TRUE(follow_error("the same, one step", {.residence_ns = 50000, .is_transparent = true, .is_one_step = true}) < 200);
    EXPECT_TRUE(follow_error("one in ten lost", {.loss = 0.1}) < 100);
}

TEST(ptp_clock, a_master_alone_has_time_once_it_has_settled)
{
    Net net;
    auto& node = net.add(10, 1000);
    net.run(7.5);
    EXPECT_TRUE(node.clock.state() == PortState::master);
    EXPECT_FALSE(net.is_valid(node));
    net.run(1);
    EXPECT_TRUE(net.worst(node, node, 100) == 0);
    EXPECT_TRUE(node.clock.grandmaster() == identity(1));
}

TEST(ptp_clock, lock_is_lost_when_the_master_announces_but_sends_no_sync)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 10, sources);
    EXPECT_TRUE(net.is_valid(node));
    sources[0].next_sync = NEVER;
    run(net, 9, sources);
    EXPECT_TRUE(net.is_valid(node));
    run(net, 2, sources);
    EXPECT_TRUE(follows(node, sources[0]) && (!net.is_valid(node)));
}

//
// Masters
//

TEST(ptp_clock, the_time_goes_on_when_masters_come_and_go)
{
    Net net;
    auto& best = net.add(10, 1000, false, EPOCH);
    auto& second = net.add(-20, 1000);
    auto& third = net.add(30, 1000, true);
    best.is_up = false;
    net.run(20);
    EXPECT_TRUE((second.clock.state() == PortState::master) && (third.clock.state() == PortState::follower));
    EXPECT_TRUE(net.is_valid(second) && (third.clock.grandmaster() == identity(2)));

    // a better one, with another time
    best.is_up = true;
    net.run(20);
    EXPECT_TRUE((best.clock.state() == PortState::master) && (second.clock.state() == PortState::follower));
    EXPECT_TRUE((net.worst(best, second, 5) < 1000) && (net.worst(best, third, 5) < 1000));

    // it goes: the second keeps its time and speed, and the third follows
    best.is_up = false;
    int64_t const before = net.time_of(second);
    double const at = net.now_ns();
    net.run(30);
    EXPECT_TRUE((second.clock.state() == PortState::master) && (third.clock.state() == PortState::follower));
    double const drift = static_cast<double>(net.time_of(second) - before) - ((net.now_ns() - at) * (1 + 10e-6));
    EXPECT_TRUE(std::abs(drift) < 5000);
    EXPECT_TRUE(net.worst(second, third, 5) < 1000);
}

TEST(ptp_clock, a_follower_only_clock_is_never_master)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    net.run(100);
    EXPECT_TRUE(node.clock.state() == PortState::listening);
    EXPECT_TRUE(std::ranges::all_of(node.sent, [](int const count) { return count == 0; }));
}

TEST(ptp_clock, a_master_is_kept_between_announces_and_missed_when_it_goes)
{
    for (int8_t log_interval = -3; log_interval <= 4; ++log_interval) {
        Net net;
        auto& node = net.add(50, 1000, true);
        std::array sources{Source{.id = 20, .priority = 100, .log_interval = log_interval, .next_announce = 0.1}};
        run(net, (2 * sources[0].interval) + 1, sources);
        bool has_left = false;
        for (double const end = net.seconds() + 70; net.seconds() < end;) {
            step(net, sources);
            has_left = has_left || (!follows(node, sources[0]));
        }
        EXPECT_FALSE(has_left);
        double const last = net.seconds();
        while ((node.clock.state() == PortState::follower) && (net.seconds() < (last + 100))) {
            net.step();
        }
        EXPECT_TRUE((net.seconds() - last) < ((3 * sources[0].interval) + 0.01));
    }
}

TEST(ptp_clock, a_single_announce_moves_nothing)
{
    Net net;
    std::array<Node<Clock>*, 2> const nodes{&net.add(20, 1000), &net.add(-20, 1000, true)};
    std::array sources{Source{.id = 20, .priority = 100}};
    Source stray{.id = 10, .priority = 1};
    net.deliver(stray.announce());
    net.run(2);
    EXPECT_TRUE((nodes[0]->clock.state() == PortState::listening) && (nodes[1]->clock.state() == PortState::listening));
    net.run(60);
    net.deliver(stray.announce());
    net.run(5);
    EXPECT_TRUE(nodes[0]->clock.state() == PortState::master);

    sources[0].next_announce = net.seconds();
    run(net, 20, sources);
    for (int i = 0; i < 12; ++i) {
        net.deliver(stray.announce());  // each is later than the window of the last
        run(net, 4.01, sources);
        for (auto const* const node : nodes) {
            EXPECT_TRUE(follows(*node, sources[0]) && net.is_valid(*node));
        }
    }
    net.deliver(stray.announce());
    run(net, 3.9, sources);
    net.deliver(stray.announce());
    EXPECT_TRUE(follows(*nodes[0], stray) && follows(*nodes[1], stray));
}

TEST(ptp_clock, it_locks_within_a_second_or_so_of_the_second_announce)
{
    for (int8_t log_interval = -3; log_interval <= 4; ++log_interval) {
        double const interval = std::exp2(log_interval);
        for (int phase = 0; phase < 8; ++phase) {
            Net net;
            auto& node = net.add(50, 1000, (phase % 2) != 0);
            std::array sources{
                Source{.id = 20, .priority = 100, .log_interval = log_interval, .next_announce = interval * (phase + 0.5) / 8}};
            bool was_master = false;
            while ((!(follows(node, sources[0]) && net.is_valid(node))) && (net.seconds() < 100)) {
                step(net, sources);
                was_master = was_master || (node.clock.state() == PortState::master);
            }
            EXPECT_TRUE(net.seconds() < ((2 * interval) + 1.2));
            EXPECT_TRUE((interval > 2) || (!was_master));
        }
    }
}

TEST(ptp_clock, a_change_among_masters_that_keep_one_time_does_not_lose_lock)
{
    for (bool const is_follower_only : {false, true}) {
        Net net;
        auto& node = net.add(30, 1000, is_follower_only);
        std::array sources{
            Source{.id = 20, .priority = 100, .log_interval = 1, .next_announce = 0.1},
            Source{.id = 21, .priority = 110, .log_interval = 1, .next_announce = 0.7},
            Source{.id = 10, .priority = 50, .log_interval = 1, .next_announce = 31}};
        bool is_held = true;
        auto const run_held = [&](double const seconds, size_t const count) {
            for (double const end = net.seconds() + seconds; net.seconds() < end;) {
                step(net, std::span{sources}.first(count));
                is_held = is_held && net.is_valid(node);
            }
        };
        run(net, 30, std::span{sources}.first(2));
        EXPECT_TRUE(follows(node, sources[0]));
        run_held(5, 3);
        EXPECT_TRUE(follows(node, sources[2]));
        run_held(10, 2);  // it goes
        EXPECT_TRUE(follows(node, sources[0]));
        sources[0].priority = 120;  // and this is then the worse of two
        run_held(4.1, 2);
        EXPECT_TRUE(follows(node, sources[1]));
        sources[0].priority = 255;
        sources[1].priority = 254;  // both are worse than this clock
        run_held(8, 2);
        EXPECT_TRUE(is_follower_only ? follows(node, sources[1]) : (node.clock.state() == PortState::master));
        EXPECT_TRUE(is_held);
    }
}

TEST(ptp_clock, masters_that_announce_too_seldom_keep_neither_others_nor_this_out)
{
    // as NIST IR 8002 has them for test PWR.c.3.3 part B: the best of them never qualifies
    for (bool const is_follower_only : {false, true}) {
        constexpr std::array INTERVALS{0.8, 1.0, 1.3, 2.0, 4.001};
        Net net;
        auto& node = net.add(0, 1000, is_follower_only);
        std::vector<Source> sources;
        sources.reserve(INTERVALS.size());
        for (size_t i = 0; i < INTERVALS.size(); ++i) {
            sources.push_back(Source{
                .id = static_cast<uint8_t>(20 + i),
                .priority = static_cast<uint8_t>(100 - i),
                .interval = INTERVALS[i],
                .next_announce = 0.05 - (0.01 * static_cast<double>(i))});
        }
        run(net, 10, sources);
        EXPECT_TRUE(follows(node, sources[3]));
        run(net, 30, std::span{sources}.last(1));
        EXPECT_TRUE(node.clock.state() == (is_follower_only ? PortState::listening : PortState::master));
    }
}

TEST(ptp_clock, this_becomes_master_although_one_or_another_always_has_announced_once)
{
    Net net;
    auto& node = net.add(0, 1000);
    std::array sources{
        Source{.id = 20, .priority = 100, .interval = 5, .next_announce = 0.5},
        Source{.id = 21, .priority = 90, .interval = 5, .next_announce = 3}};
    run(net, 12, sources);
    EXPECT_TRUE(node.clock.state() == PortState::master);
}

TEST(ptp_clock, a_master_heard_once_before_the_last_one_went_needs_one_announce_more)
{
    for (int8_t const log_interval : {int8_t{3}, int8_t{4}}) {
        Net net;
        auto& node = net.add(0, 1000);
        std::array sources{
            Source{.id = 20, .priority = 100, .next_announce = 0.1},
            Source{.id = 10, .priority = 50, .log_interval = log_interval, .next_announce = 20.5, .next_sync = NEVER}};
        run(net, 21, sources);
        bool was_master = false;
        while (net.seconds() < (20.6 + sources[1].interval)) {
            step(net, std::span{sources}.last(1));
            was_master = was_master || (node.clock.state() == PortState::master);
        }
        EXPECT_TRUE(follows(node, sources[1]) && (!was_master));
    }
}

TEST(ptp_clock, the_best_of_more_masters_than_there_are_places_is_found)
{
    Net net;
    auto& node = net.add(0, 1000);
    std::vector<Source> sources;
    sources.reserve(8);
    for (uint8_t i = 0; i < 8; ++i) {
        sources.push_back(
            Source{.id = static_cast<uint8_t>(20 + i), .priority = static_cast<uint8_t>(100 - i), .next_announce = 0.1 * (i + 1)});
    }
    for (size_t count = sources.size(); count > 0; --count) {
        run(net, 6, std::span{sources}.first(count));
        EXPECT_TRUE(follows(node, sources[count - 1]));
    }
}

TEST(ptp_clock, an_alternate_master_is_not_followed)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{
        Source{.id = 10, .priority = 50, .next_announce = 0.2, .flags = FLAG_ALTERNATE_MASTER},
        Source{.id = 20, .priority = 100, .next_announce = 20}};
    run(net, 19, std::span{sources}.first(1));
    EXPECT_TRUE(node.clock.state() == PortState::listening);
    run(net, 10, sources);
    EXPECT_TRUE(follows(node, sources[1]));
    sources[0].flags = 0;
    sources[1].flags = FLAG_ALTERNATE_MASTER;  // they change places
    run(net, 3, sources);
    EXPECT_TRUE(follows(node, sources[0]));
    sources[0].flags = FLAG_ALTERNATE_MASTER;  // both stand by
    run(net, 5, sources);
    EXPECT_TRUE((node.clock.state() == PortState::listening) && net.is_valid(node));
}

TEST(ptp_clock, of_two_ways_to_one_grandmaster_the_shorter_is_followed)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    Source far{.id = 20, .priority = 100, .steps_removed = 3};
    Source near{.id = 30, .priority = 100, .steps_removed = 1};
    auto const announce_near = [&near] {
        auto packet = near.announce();
        std::ranges::copy(identity(20).span(), packet.begin() + offsetof(AnnounceMessage, grandmaster));
        return packet;
    };
    for (int i = 0; i < 3; ++i) {
        net.deliver(far.announce());
        net.run(0.5);
    }
    EXPECT_TRUE(follows(node, far));
    for (int i = 0; i < 2; ++i) {
        net.deliver(announce_near());
        net.run(0.5);
    }
    EXPECT_TRUE(follows(node, near) && (node.clock.grandmaster() == identity(20)));
}

//
// Several followers, and time of its own
//

TEST(ptp_clock, requests_that_come_together_are_all_answered)
{
    Net net;
    auto& master = net.add(0, 1000);
    net.run(10);
    int answered = 0;
    for (uint8_t id = 20; id < 24; ++id) {
        master.clock.receive(to_bytes(Source{.id = id, .priority = 200}.delay_req()), net.local(master));
    }
    while (auto const message = master.clock.poll(net.local(master))) {
        auto const response = parse_delay_resp(message->bytes());
        answered += (response && (response->requester.clock == identity(static_cast<uint8_t>(23 - answered)))) ? 1 : 0;
    }
    EXPECT_EQ(answered, 4);
}

TEST(ptp_clock, followers_do_not_go_on_asking_together)
{
    Net net;
    auto& a = net.add(0, 1000, true);
    auto& b = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    int together = 0;
    for (int ms = 0; ms < 60'000; ++ms) {
        int const before_a = a.sent[1];
        int const before_b = b.sent[1];
        step(net, sources);
        together += ((a.sent[1] != before_a) && (b.sent[1] != before_b)) ? 1 : 0;
    }
    EXPECT_TRUE((a.sent[1] > 40) && (a.sent[1] < 85) && (together < 5));
}

TEST(ptp_clock, a_long_path_neither_loses_lock_nor_moves_the_time_when_masters_change)
{
    Net net;
    auto& best = net.add(0, 3'000'000, false, EPOCH);
    auto& second = net.add(0, 3'000'000);
    auto& follower = net.add(0, 1000, true);
    net.run(30);
    EXPECT_TRUE(net.worst(second, follower, 1) < 1000);
    best.is_up = false;
    EXPECT_TRUE(net.worst(second, follower, 20) < 2000);
    EXPECT_TRUE(follower.clock.grandmaster() == identity(2));
}

TEST(ptp_clock, a_long_path_delay_measured_after_lock_does_not_lose_it)
{
    constexpr int64_t DELAY = 3'000'000;
    AveragingEstimator estimator{TimeMap{}};
    int64_t now = 0;
    for (int i = 0; i < 16; ++i, now += NS_PER_SECOND / 8) {
        (void)estimator.on_sync(now - DELAY, now);
    }
    EXPECT_TRUE(estimator.is_locked());
    estimator.on_delay(now + DELAY, now);
    (void)estimator.on_sync(now - DELAY, now);
    EXPECT_TRUE(estimator.is_locked() && (estimator.path_delay() == DELAY) && (estimator.map().at(now) == now));
}

TEST(ptp_clock, a_repeated_sync_moves_nothing)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 10, sources);
    sources[0].next_sync = NEVER;
    auto const sync = sources[0].sync(net.now_ns());
    net.deliver(sync);
    int64_t const before = net.time_of(node);
    net.run(0.5);
    net.deliver(sync);
    EXPECT_TRUE(net.is_valid(node));
    EXPECT_TRUE(std::abs(net.time_of(node) - before - 500'000'000) < 1000);
}

TEST(ptp_clock, a_late_sync_or_two_neither_lose_lock_nor_move_the_time_but_a_step_is_followed)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 10, sources);
    sources[0].next_sync = NEVER;
    for (int i = 0; i < 2; ++i) {
        net.run(0.125);
        net.deliver(sources[0].sync(net.now_ns() - 5e6));
        EXPECT_TRUE(net.is_valid(node));
        EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 1000);
    }
    for (int i = 0; i < 16; ++i) {
        net.run(0.125);
        net.deliver(sources[0].sync(net.now_ns() + 7e9));
        EXPECT_TRUE((i != 2) || (!net.is_valid(node)));
    }
    EXPECT_TRUE(net.is_valid(node));
    EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - (net.now_ns() + 7e9)) < 1000);
}

TEST(ptp_clock, a_step_of_the_master_does_not_spoil_the_path_delay)
{
    constexpr int64_t DELAY = 20'000;
    constexpr int64_t STEP = 150'000'000;
    constexpr int64_t INTERVAL = NS_PER_SECOND / 8;
    for (int answered_at = 0; answered_at < 4; ++answered_at) {  // that many Syncs after the step
        AveragingEstimator estimator{TimeMap{}};
        int64_t now = 0;
        for (int i = 0; i < 16; ++i, now += INTERVAL) {
            (void)estimator.on_sync(now - DELAY, now);
            estimator.on_delay(now + DELAY, now);
        }
        EXPECT_TRUE(estimator.is_locked() && (estimator.path_delay() == DELAY));
        for (int i = 0; i < 16; ++i, now += INTERVAL) {
            if (i == answered_at) {
                estimator.on_delay(now - (INTERVAL / 2) + STEP + DELAY, now - (INTERVAL / 2));
            }
            (void)estimator.on_sync(now + STEP - DELAY, now);
            EXPECT_TRUE(std::abs(estimator.path_delay() - DELAY) < 100);
        }
        EXPECT_TRUE(estimator.is_locked() && (std::abs(estimator.map().at(now) - now - STEP) < 100));
    }
}

TEST(ptp_clock, the_path_delay_is_not_measured_before_the_rate)
{
    AveragingEstimator estimator{TimeMap{}};
    (void)estimator.on_sync(NS_PER_SECOND, 0);
    estimator.on_delay((2 * NS_PER_SECOND) + 100'000, NS_PER_SECOND);  // 100 ppm in a second, not a delay
    (void)estimator.on_sync((2 * NS_PER_SECOND) + 100'000, NS_PER_SECOND);
    EXPECT_TRUE(estimator.path_delay() == 0);
}

TEST(ptp_clock, the_path_delay_is_known_soon_although_requests_may_be_seldom)
{
    constexpr int64_t DELAY = 50'000;
    for (uint8_t id = 1; id < 100; ++id) {  // whose requests are at other times
        OrdinaryClock<AveragingEstimator> clock{{.identity = identity(id), .is_follower_only = true}, 0};
        Source source{.id = 100, .priority = 1};
        clock.receive(source.announce(), 0);
        clock.receive(source.announce(), NS_PER_SECOND);
        for (int64_t now = NS_PER_SECOND; now < 4 * NS_PER_SECOND; now += NS_PER_SECOND / 1000) {
            if ((now % NS_PER_SECOND) == 0) {
                clock.receive(source.announce(), now);
            }
            if ((now % (NS_PER_SECOND / 8)) == 0) {
                clock.receive(source.sync(static_cast<double>(now + EPOCH - DELAY)), now);
            }
            if (auto const request = clock.poll(now)) {
                clock.sent(now);
                auto const header = parse_header(request->bytes()).value_or(MessageHeader{});
                clock.receive(source.delay_resp(now + EPOCH + DELAY, header.source, 5, header.sequence.get()), now);
            }
        }
        EXPECT_TRUE(clock.time(4 * NS_PER_SECOND).has_value());
        EXPECT_TRUE(std::abs(clock.path_delay() - DELAY) < 100);
    }
}

TEST(ptp_clock, a_rate_that_loses_lock_is_not_kept)
{
    AveragingEstimator estimator{TimeMap{}};
    int64_t now = NS_PER_SECOND;
    int64_t origin = NS_PER_SECOND;
    for (int i = 0; i < 40; ++i) {
        bool const is_slewing = i >= 30;
        (void)estimator.on_sync(origin, now);
        now += NS_PER_SECOND / 8;
        origin += (NS_PER_SECOND / 8) + (is_slewing ? 187'500 : 0);  // 1500 ppm
        if ((i >= 30) && (!estimator.is_locked())) {
            break;
        }
    }
    EXPECT_FALSE(estimator.is_locked());
    estimator.change_master();
    EXPECT_TRUE(std::abs(estimator.map().parts_per_billion()) < 1000);
}

TEST(ptp_clock, follow_ups_that_come_after_the_next_sync_are_used)
{
    OrdinaryClock<AveragingEstimator> clock{{.identity = identity(1), .is_follower_only = true}, 0};
    Source source{.id = 100, .priority = 1};
    clock.receive(source.announce(), 0);
    clock.receive(source.announce(), 1);
    constexpr int64_t INTERVAL = NS_PER_SECOND / 8;
    for (uint16_t i = 0; i < 40; ++i) {
        int64_t const now = i * INTERVAL;
        clock.receive(source.two_step_sync(i), now);
        if (i > 0) {
            clock.receive(source.follow_up(EPOCH + now - INTERVAL, static_cast<uint16_t>(i - 1)), now + 1'000'000);
        }
        if ((i % 8) == 0) {
            clock.receive(source.announce(), now);
        }
    }
    EXPECT_TRUE(clock.time(40 * INTERVAL).has_value());
    EXPECT_TRUE(std::abs(clock.time(40 * INTERVAL).value_or(TimeMap{}).at(40 * INTERVAL) - EPOCH - (40 * INTERVAL)) < 100);
}

TEST(ptp_clock, a_master_that_begins_another_timescale_and_goes_leaves_the_last_ones)
{
    Net net;
    auto& node = net.add(0, 1000);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 20, sources);
    sources[0].flags = FLAG_PTP_TIMESCALE;
    sources[0].next_sync = NEVER;
    net.deliver(sources[0].announce());
    net.deliver(sources[0].sync(net.now_ns() + 1.79e18));
    sources[0].next_announce = NEVER;
    net.run(20);
    EXPECT_TRUE(node.clock.state() == PortState::master);
    EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 1e6);
    EXPECT_TRUE(flags_announced_by(net, node) == 0);
}

TEST(ptp_clock, it_locks_in_few_syncs_when_they_are_far_apart)
{
    constexpr std::array<std::pair<int64_t, int>, 4> CASES{
        {{NS_PER_SECOND / 8, 8}, {NS_PER_SECOND / 4, 5}, {NS_PER_SECOND, 4}, {2 * NS_PER_SECOND, 4}}};
    for (auto const& [interval, most] : CASES) {
        AveragingEstimator estimator{TimeMap{}};
        int count = 0;
        for (int64_t now = NS_PER_SECOND; !estimator.is_locked() && (count < 20); now += interval, ++count) {
            (void)estimator.on_sync(EPOCH + now + (now / 20'000), now);  // 50 ppm fast
        }
        EXPECT_TRUE((count > 3) && (count <= most));
    }
}

TEST(ptp_clock, an_answer_that_a_queue_held_up_does_not_spoil_the_path_delay)
{
    constexpr int64_t DELAY = 20'000;
    constexpr int64_t HELD = 200'000;
    for (int const every : {1000, 20, 5}) {  // of the requests, of which the first is held up
        AveragingEstimator estimator{TimeMap{}};
        int64_t now = NS_PER_SECOND;
        for (int i = 0; i < 100; ++i, now += NS_PER_SECOND) {
            (void)estimator.on_sync(EPOCH + now - DELAY, now);
            estimator.on_delay(EPOCH + now + DELAY + (((i % every) == 1) ? HELD : 0), now);
            EXPECT_TRUE((i < 5) || (std::abs(estimator.path_delay() - DELAY) < 1000));
        }
    }
}

TEST(ptp_clock, a_path_that_becomes_longer_or_shorter_is_followed)
{
    AveragingEstimator estimator{TimeMap{}};
    int64_t now = NS_PER_SECOND;
    for (int64_t const delay : {20'000, 60'000, 10'000}) {
        for (int i = 0; i < 300; ++i, now += NS_PER_SECOND) {
            (void)estimator.on_sync(EPOCH + now - delay, now);
            estimator.on_delay(EPOCH + now + delay, now);
        }
        EXPECT_TRUE(std::abs(estimator.path_delay() - delay) < 200);
    }
}

TEST(ptp_clock, every_master_has_to_be_stable_by_itself)
{
    AveragingEstimator estimator{TimeMap{}};
    int64_t now = NS_PER_SECOND;
    auto const sync = [&](int const count) {
        for (int i = 0; i < count; ++i, now += NS_PER_SECOND / 8) {
            (void)estimator.on_sync(now, now);
        }
    };
    sync(7);
    estimator.change_master();
    sync(7);
    EXPECT_FALSE(estimator.is_locked());
    sync(1);
    EXPECT_TRUE(estimator.is_locked());
}

TEST(ptp_clock, its_own_time_does_not_stand_in_for_that_of_a_master_without_syncs)
{
    Net net;
    auto& node = net.add(0, 1000);
    net.run(20);
    std::array sources{Source{.id = 20, .priority = 100, .next_announce = 20, .next_sync = NEVER}};
    run(net, 8, sources);
    EXPECT_TRUE(follows(node, sources[0]) && net.is_valid(node));
    run(net, 5, sources);
    EXPECT_TRUE(follows(node, sources[0]) && (!net.is_valid(node)));
}

TEST(ptp_clock, one_announce_of_a_long_interval_does_not_keep_this_from_being_master)
{
    for (int8_t const log_interval : {int8_t{4}, int8_t{6}}) {
        Net net;
        auto& node = net.add(0, 1000);
        net.deliver(Source{.id = 20, .priority = 100, .log_interval = log_interval}.announce());
        net.run(20.1);
        EXPECT_TRUE(node.clock.state() == PortState::master);
    }
}

TEST(ptp_clock, a_flood_of_requests_does_not_stop_announce_and_sync)
{
    Net net;
    auto& node = net.add(0, 1000);
    net.run(10);
    auto const before = node.sent;
    auto const request = to_bytes(Source{.id = 20, .priority = 200}.delay_req());
    for (int ms = 0; ms < 10'000; ++ms) {
        net.deliver(request);
        net.deliver(request);
        net.step();
    }
    EXPECT_TRUE((node.sent[0] - before[0] >= 79) && (node.sent[11] - before[11] >= 9));
    EXPECT_TRUE(node.sent[9] > 9000);
}

TEST(ptp_clock, the_last_sync_and_its_error_can_be_read)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    run(net, 10, sources);
    sources[0].next_sync = NEVER;
    net.run(0.5);
    net.deliver(sources[0].sync(net.now_ns() + 50'000));
    EXPECT_TRUE(std::abs(node.clock.last_error() - 50'000) < 100);
    EXPECT_TRUE(node.clock.last_sync() == net.local(node));
}

TEST(ptp_clock, a_rate_that_never_locked_is_not_kept)
{
    Net net;
    auto& node = net.add(0, 1000);
    std::array sources{Source{.id = 20, .priority = 100, .next_sync = NEVER}};
    run(net, 1.1, sources);
    net.deliver(sources[0].sync(net.now_ns()));
    net.run(0.125);
    net.deliver(sources[0].sync(net.now_ns() + 100'000));  // 800 ppm
    net.run(20);
    EXPECT_TRUE((node.clock.state() == PortState::master) && net.is_valid(node));
    EXPECT_TRUE(node.clock.time(net.local(node)).value_or(TimeMap{.rate = 1}).rate == 0);
}

TEST(ptp_clock, a_clock_keeps_its_own_time_through_a_restart)
{
    Net net;
    auto& node = net.add(0, 1000);
    net.run(20);
    int64_t const before = net.time_of(node);
    node.clock.restart(net.local(node));
    EXPECT_TRUE(net.worst(node, node, 10) == 0);
    node.clock.configure(0, true, net.local(node));
    EXPECT_TRUE(net.worst(node, node, 10) == 0);
    EXPECT_TRUE(std::abs(net.time_of(node) - before - (20 * NS_PER_SECOND)) < 1000);
    node.clock.configure(1, true, net.local(node));
    EXPECT_FALSE(net.is_valid(node));
}

TEST(ptp_clock, the_timescale_is_announced_as_it_was_configured_or_heard)
{
    auto const flags_of = [](bool const is_configured, uint16_t const heard) {
        Clock clock{ClockConfig{.identity = identity(1), .is_ptp_timescale = is_configured}, 0};
        Source source{.id = 20, .priority = 100, .flags = heard};
        int64_t now = 0;
        for (int i = 0; (i < 20) && (heard != 0); ++i, now += NS_PER_SECOND / 8) {
            clock.receive(source.announce(), now);
            clock.receive(source.sync(static_cast<double>(now)), now);
        }
        for (;; now += 1'000'000) {
            auto const message = clock.poll(now);
            if (auto const announce = message ? parse_announce(message->bytes()) : std::nullopt) {
                return announce->header.flags.get();
            }
        }
    };
    EXPECT_EQ(flags_of(false, 0), 0);
    EXPECT_EQ(flags_of(true, 0), FLAG_PTP_TIMESCALE);
    EXPECT_EQ(flags_of(false, FLAG_PTP_TIMESCALE), FLAG_PTP_TIMESCALE);
}

//
// Settings
//

TEST(ptp_clock, only_a_change_of_domain_loses_lock)
{
    Net net;
    auto& node = net.add(20, 1000);
    std::array sources{
        Source{.id = 20, .priority = 100, .next_announce = 0.1},
        Source{.id = 21, .priority = 100, .next_announce = 0.3, .domain = 127}};
    auto const configure = [&](uint8_t const domain, bool const is_follower_only) {
        node.clock.configure(domain, is_follower_only, net.local(node));
    };
    run(net, 10, sources);
    EXPECT_TRUE(follows(node, sources[0]) && net.is_valid(node));
    configure(0, false);  // as it is
    EXPECT_TRUE(follows(node, sources[0]));

    configure(127, false);
    EXPECT_TRUE((node.clock.state() == PortState::listening) && (!net.is_valid(node)));
    run(net, 4, sources);
    EXPECT_TRUE(follows(node, sources[1]) && net.is_valid(node));
    configure(127, true);
    EXPECT_TRUE(net.is_valid(node));
    run(net, 4, sources);
    EXPECT_TRUE(follows(node, sources[1]) && net.is_valid(node));

    net.run(20);
    EXPECT_TRUE(node.clock.state() == PortState::listening);
    configure(127, false);
    net.run(4);
    EXPECT_TRUE(node.clock.state() == PortState::master);
}

TEST(ptp_clock, clocks_of_different_domains_do_not_meet)
{
    Net net;
    auto& a = net.add(20, 1000);
    auto& b = net.add(-20, 1000);
    b.clock.configure(127, false, net.local(b));
    net.run(20);
    EXPECT_TRUE((a.clock.state() == PortState::master) && (b.clock.state() == PortState::master));
    a.clock.configure(127, false, net.local(a));
    net.run(20);
    EXPECT_TRUE((a.clock.state() == PortState::master) && (b.clock.state() == PortState::follower));
}

TEST(ptp_clock, a_sync_of_another_than_the_master_is_ignored)
{
    Net net;
    auto& node = net.add(0, 1000, true);
    std::array sources{Source{.id = 20, .priority = 100}};
    Source other{.id = 30, .priority = 200};
    run(net, 10, sources);
    for (int i = 0; i < 80; ++i) {
        net.deliver(other.sync(5e15));
        run(net, 0.05, sources);
    }
    EXPECT_TRUE(net.is_valid(node));
    EXPECT_TRUE(std::abs(static_cast<double>(net.time_of(node)) - net.now_ns()) < 1000);
}

TEST_MAIN(padl_ptp, ptp_clock_test)
