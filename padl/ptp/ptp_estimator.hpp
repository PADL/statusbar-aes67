#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Ways to work out PTP time from a master's Syncs, for OrdinaryClock. Which to use depends on how
/// the local timestamps are made. Both use integer arithmetic only, and neither allocates.

#include "padl/ptp/ptp_time_map.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace padl::ptp {

/// What OrdinaryClock needs of an estimator. All times are in nanoseconds.
template <typename E>
concept TimeEstimator = std::constructible_from<E, TimeMap> && requires(E estimator, E const& view, int64_t time) {
    { E::PENDING_SYNCS } -> std::convertible_to<size_t>;  // how many may be waiting for their Follow_Up
    estimator.change_master();                            // the next Sync is another master's; coasts until then
    estimator.lose_lock();
    // the master's time, with corrections, and when it arrived here; whether the map is now of that time
    { estimator.on_sync(time, time) } -> std::same_as<bool>;
    estimator.on_delay_request();  // one was sent, whether or not it is answered
    // when the master received one, less corrections, and when it left here; ignored unless can_measure()
    estimator.on_delay(time, time);
    { view.can_measure() } -> std::same_as<bool>;  // it has enough from this master to use a delay
    { view.is_locked() } -> std::same_as<bool>;
    { view.map() } -> std::same_as<TimeMap>;
    { view.path_delay() } -> std::same_as<int64_t>;
    { view.last_error() } -> std::same_as<int64_t>;
};

/// For timestamps made by hardware, or close to it. Follows every Sync and averages the rate, so it
/// locks within a second, or a few Syncs if they are seldom, and is exact to about the jitter of the timestamps.
class AveragingEstimator
{
  public:
    static constexpr size_t PENDING_SYNCS = 2;  // a Follow_Up may come after the next Sync

    explicit AveragingEstimator(TimeMap const& start) noexcept
        : map_{start}
    {}

    void change_master() noexcept;
    void lose_lock() noexcept;
    [[nodiscard]] auto on_sync(int64_t origin, int64_t arrival) noexcept -> bool;
    void on_delay_request() noexcept {}
    void on_delay(int64_t received, int64_t sent) noexcept;

    [[nodiscard]] auto can_measure() const noexcept -> bool { return has_previous_ && has_rate_; }
    [[nodiscard]] auto is_locked() const noexcept -> bool { return is_locked_; }
    [[nodiscard]] auto map() const noexcept -> TimeMap { return map_; }
    [[nodiscard]] auto path_delay() const noexcept -> int64_t { return delay_; }
    /// How far ahead of the map the master was when it was last compared.
    [[nodiscard]] auto last_error() const noexcept -> int64_t { return last_error_; }

  private:
    [[nodiscard]] auto is_stray() noexcept -> bool;
    void update_rate(int64_t origin, int64_t arrival) noexcept;
    void compare(int64_t elapsed, int64_t gained) noexcept;
    void update_delay() noexcept;
    void move_map(int64_t origin, int64_t arrival) noexcept;
    void average_rate(int32_t rate, int64_t elapsed) noexcept;
    void forget_rate() noexcept;
    void count_stable(int64_t elapsed) noexcept;
    void count_unstable() noexcept;
    [[nodiscard]] auto median_delay(int64_t measured) noexcept -> int64_t;

    TimeMap map_;             ///< whose reference is the last Sync
    int32_t locked_rate_{0};  ///< the last that was good, to go on at if the next never is
    int64_t last_error_{0};
    bool has_previous_{false};
    bool has_rate_{false};
    bool is_locked_{false};
    int stable_count_{0};
    int64_t stable_time_{0};  ///< that those were over
    int unstable_count_{0};
    int step_count_{0};
    int64_t delay_{0};                       ///< which the map includes
    size_t delay_count_{0};                  ///< measured from this master
    std::array<int32_t, 9> delays_{};        ///< the last of them
    std::optional<int64_t> measured_delay_;  ///< to use with the next Sync
};

/// For timestamps made by software, on networks such as Wi-Fi that can delay every packet for tenths of
/// a second. That can only make a Sync late, so this follows the least delayed in each second. It locks in
/// about five seconds on a quiet network, and seven or more on another.
class EarliestEstimator
{
  public:
    static constexpr size_t PENDING_SYNCS = 32;

    explicit EarliestEstimator(TimeMap const& start) noexcept
        : map_{start}
    {}

    void change_master() noexcept;
    void lose_lock() noexcept;
    [[nodiscard]] auto on_sync(int64_t origin, int64_t arrival) noexcept -> bool;
    void on_delay_request() noexcept { ++request_count_; }
    void on_delay(int64_t received, int64_t sent) noexcept;

    [[nodiscard]] auto can_measure() const noexcept -> bool { return has_window_; }
    [[nodiscard]] auto is_locked() const noexcept -> bool { return is_locked_; }
    [[nodiscard]] auto map() const noexcept -> TimeMap;
    /// Half the shortest round trip of the last 16 windows that had one.
    [[nodiscard]] auto path_delay() const noexcept -> int64_t { return delay_; }
    /// How far ahead of the map the master was when it was last compared.
    [[nodiscard]] auto last_error() const noexcept -> int64_t { return last_error_; }

  private:
    /// The round trips measured in one window.
    struct Trips
    {
        int64_t received{0};  ///< of the shortest
        int64_t sent{0};
        int count{0};
    };

    [[nodiscard]] auto begin(int64_t origin, int64_t arrival) noexcept -> bool;
    void open_window(int64_t arrival) noexcept;
    [[nodiscard]] auto is_settled() const noexcept -> bool;
    /// Whether the map is still set by one Sync. If that was late, the error is no sign of the rate.
    [[nodiscard]] auto is_first_window() const noexcept -> bool { return update_count_ == 1; }
    void count(int64_t arrival, int64_t error) noexcept;
    void count_quiet() noexcept;
    [[nodiscard]] auto is_step(int64_t error) const noexcept -> bool;
    [[nodiscard]] auto is_late(int64_t error) noexcept -> bool;
    [[nodiscard]] auto end_window(int64_t arrival) noexcept -> bool;
    void keep_rate() noexcept;
    void drop_trips() noexcept;
    void use_trips() noexcept;
    void follow(int64_t arrival, int64_t error) noexcept;
    void add_trip(int32_t trip) noexcept;
    [[nodiscard]] auto rate_gain(int64_t ms) const noexcept -> int64_t;
    void steer(int64_t arrival, int64_t error) noexcept;

    TimeMap map_;             ///< behind by the path delay
    int32_t locked_rate_{0};  ///< the last that was good, to go on at if the next never is
    int64_t last_error_{0};
    bool has_window_{false};
    bool is_locked_{false};
    int64_t trips_start_{0};  ///< an answer to a request from before this is ignored
    int64_t window_start_{0};
    int64_t earliest_{0};  ///< how far the master's time is ahead of the map's, by the window's least delayed Sync
    int64_t furthest_{0};  ///< the greatest error of a Sync in the window, either way
    int sync_count_{0};    ///< in the window
    int update_count_{0};
    int quiet_count_{0};  ///< windows in a row with little jitter
    int good_count_{0};
    int bad_count_{0};
    int late_count_{0};  ///< windows in a row in which every Sync was late
    int request_count_{0};
    int answer_count_{0};  ///< that gave the delay, up to those needed
    size_t trip_count_{0};
    std::array<int32_t, 16> trips_{};
    Trips new_trips_{};   ///< of this window
    Trips held_trips_{};  ///< and of the last, to use if this one agrees with the map too
    int64_t delay_{0};
};

static_assert(TimeEstimator<AveragingEstimator>);
static_assert(TimeEstimator<EarliestEstimator>);

}  // namespace padl::ptp
