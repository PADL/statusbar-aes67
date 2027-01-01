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
    estimator.on_sync(time, time);                  // the master's time, with corrections, and when it arrived here
    estimator.on_delay_request();                   // one was sent, whether or not it is answered
    estimator.on_delay(time, time);                 // when the master received one, less corrections, and when it left here
    { view.has_sync() } -> std::same_as<bool>;      // from this master
    { view.is_on_master() } -> std::same_as<bool>;  // the map is of this master's time, not the last one's
    { view.is_locked() } -> std::same_as<bool>;
    { view.map() } -> std::same_as<TimeMap>;
    { view.path_delay() } -> std::same_as<int64_t>;
    { view.last_error() } -> std::same_as<int64_t>;
};

/// For timestamps made by hardware, or close to it. Follows every Sync and averages the rate, so it
/// locks within a second and is exact to about the jitter of the timestamps.
class AveragingEstimator
{
  public:
    static constexpr size_t PENDING_SYNCS = 1;

    explicit AveragingEstimator(TimeMap const& start) noexcept
        : map_{start}
    {}

    void change_master() noexcept;
    void lose_lock() noexcept;
    void on_sync(int64_t origin, int64_t arrival) noexcept;
    void on_delay_request() noexcept {}
    void on_delay(int64_t received, int64_t sent) noexcept;

    [[nodiscard]] auto has_sync() const noexcept -> bool { return has_previous_; }
    [[nodiscard]] auto is_on_master() const noexcept -> bool { return is_on_master_; }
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
    void average_rate(int32_t rate) noexcept;
    void count_stable(bool is_stable) noexcept;

    TimeMap map_;
    int32_t locked_rate_{0};  ///< the last that was good, to go on at if the next never is
    int64_t last_error_{0};
    bool has_previous_{false};
    bool has_rate_{false};
    bool has_delay_{false};
    bool is_on_master_{false};
    bool is_locked_{false};
    int stable_count_{0};
    int unstable_count_{0};
    int step_count_{0};
    int64_t previous_origin_{0};
    int64_t previous_arrival_{0};
    int64_t delay_{0};
    std::optional<int64_t> measured_delay_;  ///< to use with the next Sync
    int64_t map_delay_{0};                   ///< what the map includes of the delay
};

/// For timestamps made by software, on networks such as Wi-Fi that can delay every packet for tenths of
/// a second. That can only make a Sync late, so this follows the least delayed in each second. It locks in
/// about ten seconds.
class EarliestEstimator
{
  public:
    static constexpr size_t PENDING_SYNCS = 32;

    explicit EarliestEstimator(TimeMap const& start) noexcept
        : map_{start}
    {}

    void change_master() noexcept;
    void lose_lock() noexcept;
    void on_sync(int64_t origin, int64_t arrival) noexcept;
    void on_delay_request() noexcept { ++request_count_; }
    void on_delay(int64_t received, int64_t sent) noexcept;

    [[nodiscard]] auto has_sync() const noexcept -> bool { return has_window_; }
    [[nodiscard]] auto is_on_master() const noexcept -> bool { return is_on_master_; }
    [[nodiscard]] auto is_locked() const noexcept -> bool { return is_locked_; }
    [[nodiscard]] auto map() const noexcept -> TimeMap;
    /// Half the shortest of the last 16 round trips.
    [[nodiscard]] auto path_delay() const noexcept -> int64_t { return delay_; }
    /// How far ahead of the map the master was when it was last compared.
    [[nodiscard]] auto last_error() const noexcept -> int64_t { return last_error_; }

  private:
    void begin(int64_t origin, int64_t arrival) noexcept;
    void open_window(int64_t arrival) noexcept;
    [[nodiscard]] auto is_settled() const noexcept -> bool;
    [[nodiscard]] auto is_late(int64_t error) noexcept -> bool;
    void end_window(int64_t arrival) noexcept;
    void follow(int64_t arrival, int64_t error) noexcept;
    void add_trip(int64_t trip) noexcept;
    void steer(int64_t arrival, int64_t error) noexcept;

    TimeMap map_;             ///< behind by the path delay
    int32_t locked_rate_{0};  ///< the last that was good, to go on at if the next never is
    int64_t last_error_{0};
    bool has_window_{false};
    bool is_on_master_{false};
    bool is_locked_{false};
    int64_t window_start_{0};
    int64_t earliest_{0};  ///< how far the master's time is ahead of the map's, by the window's least delayed Sync
    int update_count_{0};
    int late_count_{0};  ///< windows in a row in which every Sync was late
    int request_count_{0};
    size_t trip_count_{0};
    std::array<int64_t, 16> trips_{};
    int64_t delay_{0};
};

static_assert(TimeEstimator<AveragingEstimator>);
static_assert(TimeEstimator<EarliestEstimator>);

}  // namespace padl::ptp
