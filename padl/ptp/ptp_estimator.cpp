// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_estimator.hpp"

#include <algorithm>
#include <limits>
#include <span>
#include <utility>

namespace padl::ptp {

namespace {

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MAX_GAP = 16 * SECOND;  // of Syncs from which a rate is worked out
constexpr int64_t MAX_DELAY = 100'000'000;
constexpr int64_t NOT_SEEN = std::numeric_limits<int64_t>::min();

[[nodiscard]] constexpr auto magnitude(int64_t const value) noexcept -> int64_t
{
    return (value < 0) ? -value : value;
}

}  // namespace

//
// AveragingEstimator
//

namespace {

constexpr int64_t STEP = 1'000'000;  // a master whose time differs by more is on another timescale
constexpr int STEP_COUNT = 3;        // Syncs in a row that do, once locked to it; one may just be late
constexpr int RATE_WEIGHT = 32;
constexpr int DELAY_WEIGHT = 32;
constexpr int32_t STABLE_RATE = int32_t{1} << (TimeMap::RATE_BITS - 10);  // between Syncs, 977 ppm
constexpr int STABLE_COUNT = 6;                                           // Syncs to gain lock, or to lose it
constexpr int MIN_STABLE_COUNT = 2;                                       // are enough to gain it,
constexpr int64_t STABLE_TIME = SECOND * 7 / 10;                          // if they are over this long

/// Used as std::ranges::sort may recurse, which a toolchain that computes stack sizes refuses to link.
void insertion_sort(std::span<int32_t> const values) noexcept
{
    for (size_t i = 1; i < values.size(); ++i) {
        for (size_t j = i; (j > 0) && (values[j] < values[j - 1]); --j) {
            std::swap(values[j], values[j - 1]);
        }
    }
}

}  // namespace

void AveragingEstimator::change_master() noexcept
{
    has_previous_ = false;
    delay_count_ = 0;  // the last one's is the best guess until this one's is measured
    if (!is_locked_) {
        map_.rate = locked_rate_;
        forget_rate();
    }
    measured_delay_.reset();
}

void AveragingEstimator::lose_lock() noexcept
{
    locked_rate_ = is_locked_ ? map_.rate : locked_rate_;
    is_locked_ = false;
    has_previous_ = false;
    step_count_ = 0;
    forget_rate();
}

void AveragingEstimator::forget_rate() noexcept
{
    has_rate_ = false;
    stable_count_ = 0;
    stable_time_ = 0;
    unstable_count_ = 0;
}

/// Whether a Sync is one to ignore. If it shows a step instead, loses lock, to start from it.
auto AveragingEstimator::is_stray() noexcept -> bool
{
    step_count_ = (magnitude(last_error_) > STEP) ? (step_count_ + 1) : 0;
    if (step_count_ == 0) {
        return false;
    }
    measured_delay_.reset();
    if (is_locked_ && has_previous_ && (step_count_ < STEP_COUNT)) {  // else this may be a new master's first
        return true;
    }
    lose_lock();
    return false;
}

auto AveragingEstimator::on_sync(int64_t const origin, int64_t const arrival) noexcept -> bool
{
    last_error_ = origin + delay_ - map_.at(arrival);
    if (is_stray()) {
        return false;
    }
    update_rate(origin, arrival);
    update_delay();
    move_map(origin, arrival);
    return true;
}

/// Puts the map on the master's time at a Sync.
void AveragingEstimator::move_map(int64_t const origin, int64_t const arrival) noexcept
{
    map_.local = arrival;
    map_.ptp = origin + delay_;
}

void AveragingEstimator::update_rate(int64_t const origin, int64_t const arrival) noexcept
{
    int64_t const ours = arrival - map_.local;  // since the last Sync
    int64_t const theirs = origin + delay_ - map_.ptp;
    bool const has_previous = std::exchange(has_previous_, true);
    if (has_previous && (std::min(ours, theirs) > 0) && (std::max(ours, theirs) <= MAX_GAP)) {
        compare(ours, theirs - ours);
    }
}

void AveragingEstimator::compare(int64_t const elapsed, int64_t const gained) noexcept
{
    int64_t const limit = elapsed >> 9;  // TimeMap::MAX_RATE; beyond it, something was lost or delayed
    if (magnitude(gained) > limit) {
        count_unstable();
        return;
    }
    average_rate(static_cast<int32_t>((gained * (int64_t{1} << TimeMap::RATE_BITS)) / elapsed), elapsed);
}

void AveragingEstimator::average_rate(int32_t const rate, int64_t const elapsed) noexcept
{
    if (!has_rate_) {
        map_.rate = rate;
        has_rate_ = true;
        return;
    }
    int64_t const difference = int64_t{rate} - map_.rate;
    if (magnitude(difference) >= STABLE_RATE) {
        count_unstable();  // and leaves it out, so that if this loses lock the rate is still a good one
        return;
    }
    map_.rate += static_cast<int32_t>(difference / RATE_WEIGHT);
    count_stable(elapsed);
}

void AveragingEstimator::count_stable(int64_t const elapsed) noexcept
{
    unstable_count_ = 0;
    stable_count_ = std::min(stable_count_ + 1, STABLE_COUNT);
    stable_time_ = std::min(stable_time_ + elapsed, STABLE_TIME);
    bool const is_long = (stable_count_ >= MIN_STABLE_COUNT) && (stable_time_ == STABLE_TIME);
    is_locked_ = is_locked_ || is_long || (stable_count_ == STABLE_COUNT);
}

void AveragingEstimator::count_unstable() noexcept
{
    stable_count_ = 0;
    stable_time_ = 0;
    if (++unstable_count_ == STABLE_COUNT) {
        lose_lock();
    }
}

void AveragingEstimator::on_delay(int64_t const received, int64_t const sent) noexcept
{
    if (!can_measure()) {
        return;  // the map may be far out by the time the request left
    }
    // The map says when the request left, but is off by the difference of the delay it includes and the true one
    int64_t const apparent = received - map_.at(sent);
    int64_t const measured = (apparent + delay_) / 2;
    if (magnitude(measured) > MAX_DELAY) {
        return;
    }
    measured_delay_ = std::max<int64_t>(measured, 0);  // jitter may exceed a short delay
}

/// Uses a delay only once a Sync agrees with the map that it was measured by: the master's time may have
/// been stepped before it answered.
void AveragingEstimator::update_delay() noexcept
{
    auto const delay = std::exchange(measured_delay_, std::nullopt);
    if (!delay) {
        return;
    }
    int64_t const median = median_delay(*delay);
    bool const is_first = delay_count_ <= delays_.size();
    delay_ = is_first ? median : (delay_ + ((median - delay_) / DELAY_WEIGHT));
}

/// The median of the last few, this one included. One that a queue held up does not move it far; of an
/// even number it is the lesser of the middle two, as a queue only makes them longer.
auto AveragingEstimator::median_delay(int64_t const measured) noexcept -> int64_t
{
    delays_[delay_count_ % delays_.size()] = static_cast<int32_t>(measured);  // at most MAX_DELAY
    ++delay_count_;
    auto last = delays_;
    std::span const known = std::span{last}.first(std::min(delay_count_, last.size()));
    insertion_sort(known);
    return known[(known.size() - 1) / 2];
}

//
// EarliestEstimator
//

namespace {

constexpr int64_t WINDOW = SECOND;
constexpr int64_t WINDOW_STEP = 20'000'000;
constexpr int64_t LOCK_ERROR = 2'000'000;
constexpr int FAST_UPDATES = 20;
constexpr int LOCK_UPDATES = 5;
constexpr int LOCK_DELAYS = 2;
constexpr int64_t QUIET_ERROR = 250'000;  // a network is quiet if no Sync of a window is further out
constexpr int QUIET_WINDOWS = 2;          // in a row, which are enough to lock
constexpr int QUIET_SYNCS = 3;            // in a window, or its jitter isn't known
constexpr int LATE_WINDOWS = 3;           // in a row are not late: the master's time was stepped back
constexpr int STEP_WINDOWS = 5;           // in a row with too great an error: the master's time was stepped
constexpr int GOOD_WINDOWS = 20;          // in a row, after which an error no longer shows in the rate
constexpr int UNANSWERED_REQUESTS = 8;    // before locking without a path delay
constexpr int32_t MAX_EARLIEST_RATE = static_cast<int32_t>((int64_t{1} << TimeMap::RATE_BITS) / 2000);  // 500 ppm

/// The loop's gains for a second between updates, in units of 2^-24. They are the most allowed at first, and
/// then those of a critically damped loop: of time 2w, and of rate w^2, where w is 2 pi times 0.01 Hz.
struct Gains
{
    static constexpr int BITS = 24;
    static constexpr int64_t MAX_TIME = int64_t{1} << BITS;
    static constexpr int64_t MAX_RATE = MAX_TIME / 4;

    int64_t time;
    int64_t rate;
};
constexpr Gains FAST{.time = Gains::MAX_TIME, .rate = Gains::MAX_RATE};
constexpr int64_t QUIET_RATE = (Gains::MAX_TIME * 3) / 4;  // on a quiet network, where an error is mostly of the rate
constexpr Gains SLOW{.time = 2'108'287, .rate = 66'234};

}  // namespace

void EarliestEstimator::change_master() noexcept
{
    has_window_ = false;
    late_count_ = 0;
    trip_count_ = 0;
    answer_count_ = 0;
    drop_trips();
    request_count_ = 0;
    if (!is_locked_) {
        map_.rate = locked_rate_;
        update_count_ = 0;
        quiet_count_ = 0;
        good_count_ = 0;
        bad_count_ = 0;
    }
}

void EarliestEstimator::lose_lock() noexcept
{
    keep_rate();
    is_locked_ = false;
    change_master();
}

/// Notes the rate as good, unless an error has lately disturbed it.
void EarliestEstimator::keep_rate() noexcept
{
    if (is_locked_ && (good_count_ == GOOD_WINDOWS)) {
        locked_rate_ = map_.rate;
    }
}

auto EarliestEstimator::map() const noexcept -> TimeMap
{
    return TimeMap{.local = map_.local, .ptp = map_.ptp + delay_, .rate = map_.rate};
}

/// Whether the map is a new one, and not the last master's.
auto EarliestEstimator::begin(int64_t const origin, int64_t const arrival) noexcept -> bool
{
    open_window(arrival);
    if (update_count_ > 0) {
        return false;
    }
    map_ = TimeMap{.local = arrival, .ptp = origin, .rate = locked_rate_};
    trips_start_ = arrival;
    update_count_ = 1;
    delay_ = 0;
    return true;
}

void EarliestEstimator::open_window(int64_t const arrival) noexcept
{
    has_window_ = true;
    window_start_ = arrival;
    earliest_ = NOT_SEEN;
    furthest_ = 0;
    sync_count_ = 0;
}

auto EarliestEstimator::on_sync(int64_t const origin, int64_t const arrival) noexcept -> bool
{
    bool const is_new = (!has_window_) && begin(origin, arrival);
    int64_t const error = origin - map_.at(arrival);
    earliest_ = std::max(earliest_, error);
    furthest_ = std::max(furthest_, magnitude(error));
    ++sync_count_;
    bool const is_followed = ((arrival - window_start_) >= WINDOW) && end_window(arrival);
    bool const is_near = magnitude(error) < WINDOW_STEP;  // else it was stepped since the earliest
    return is_new || (is_followed && is_near);
}

auto EarliestEstimator::is_settled() const noexcept -> bool
{
    bool const has_delay = (answer_count_ >= LOCK_DELAYS) || (request_count_ >= UNANSWERED_REQUESTS);
    bool const is_steady = (update_count_ >= LOCK_UPDATES) || (quiet_count_ >= QUIET_WINDOWS);
    return is_steady && has_delay;
}

/// Counts the windows in a row in which every Sync was close to the map.
void EarliestEstimator::count_quiet() noexcept
{
    bool const is_quiet = (!is_first_window()) && (sync_count_ >= QUIET_SYNCS) && (furthest_ < QUIET_ERROR);
    quiet_count_ = is_quiet ? (quiet_count_ + 1) : 0;
}

/// Counts the windows in a row that were good, or that were not.
void EarliestEstimator::count(int64_t const arrival, int64_t const error) noexcept
{
    bool const is_good = magnitude(error) < LOCK_ERROR;
    good_count_ = is_good ? std::min(good_count_ + 1, GOOD_WINDOWS) : 0;
    bad_count_ = is_good ? 0 : (bad_count_ + 1);
    if (!is_good) {
        trips_start_ = arrival;  // one sent before a step is not to be compared with the map after it
        drop_trips();
    }
}

auto EarliestEstimator::is_step(int64_t const error) const noexcept -> bool
{
    bool const is_lasting = (bad_count_ >= STEP_WINDOWS) && (update_count_ == FAST_UPDATES);
    return is_lasting || (magnitude(error) > WINDOW_STEP);
}

auto EarliestEstimator::is_late(int64_t const error) noexcept -> bool
{
    late_count_ = (error < -LOCK_ERROR) ? (late_count_ + 1) : 0;
    return (late_count_ > 0) && (late_count_ < LATE_WINDOWS);
}

/// Whether the map was good enough to be corrected by this window.
auto EarliestEstimator::end_window(int64_t const arrival) noexcept -> bool
{
    last_error_ = earliest_;
    count(arrival, last_error_);
    count_quiet();
    if (is_late(last_error_)) {
        open_window(arrival);  // nothing to go by, so coast
        return false;
    }
    if (is_step(last_error_)) {
        lose_lock();  // the master's time was stepped, or is not the last one's
        return false;
    }
    follow(arrival, last_error_);
    return true;
}

/// Corrects the map by a window's error, and decides whether it is locked.
void EarliestEstimator::follow(int64_t const arrival, int64_t const error) noexcept
{
    keep_rate();
    steer(arrival, error);
    use_trips();
    is_locked_ = (magnitude(error) < LOCK_ERROR) && (is_locked_ || is_settled());
}

/// How much of a window's error is put down to the rate, over a window of so many ms.
auto EarliestEstimator::rate_gain(int64_t const ms) const noexcept -> int64_t
{
    if (is_first_window()) {
        return 0;
    }
    if ((quiet_count_ > 0) && (update_count_ < LOCK_UPDATES)) {
        return (QUIET_RATE * 1000) / ms;
    }
    Gains const& gains = (update_count_ < FAST_UPDATES) ? FAST : SLOW;
    return std::min((gains.rate * ms) / 1000, Gains::MAX_RATE);
}

void EarliestEstimator::steer(int64_t const arrival, int64_t const error) noexcept
{  // NOLINT(statusbar-block-statements): one control law, read top to bottom
    Gains const& gains = (update_count_ < FAST_UPDATES) ? FAST : SLOW;
    int64_t const ms = std::min(arrival - window_start_, MAX_GAP) / 1'000'000;
    int64_t const time_gain = std::min((gains.time * ms) / 1000, Gains::MAX_TIME);
    constexpr int64_t SCALE = int64_t{1} << (TimeMap::RATE_BITS - Gains::BITS);
    int64_t const rate = map_.rate + ((error * rate_gain(ms) * SCALE) / SECOND);
    map_ = TimeMap{
        .local = arrival,
        .ptp = map_.at(arrival) + ((error * time_gain) / Gains::MAX_TIME),
        .rate = static_cast<int32_t>(std::clamp<int64_t>(rate, -MAX_EARLIEST_RATE, MAX_EARLIEST_RATE)),
    };
    update_count_ = std::min(update_count_ + 1, FAST_UPDATES);
    open_window(arrival);
}

void EarliestEstimator::on_delay(int64_t const received, int64_t const sent) noexcept
{
    if ((!can_measure()) || (sent < trips_start_)) {
        return;
    }
    // the round trip, as the map is itself behind by the delay from the master
    int64_t const trip = received - map_.at(sent);
    if (magnitude(trip) > (2 * MAX_DELAY)) {
        return;
    }
    request_count_ = 0;  // it does answer
    bool const is_shortest = (received - sent) < (new_trips_.received - new_trips_.sent);
    if ((new_trips_.count == 0) || is_shortest) {
        new_trips_.received = received;
        new_trips_.sent = sent;
    }
    ++new_trips_.count;
}

void EarliestEstimator::drop_trips() noexcept
{
    new_trips_ = {};
    held_trips_ = {};
}

/// Uses trips only once the window after them agrees with the map too: the master's time may have been
/// stepped back before it answered, which the window that they came in need not show. By then the map has
/// been corrected twice since, so the trip is measured by it again.
void EarliestEstimator::use_trips() noexcept
{
    Trips const trips = std::exchange(held_trips_, std::exchange(new_trips_, {}));
    // once there is a delay, it is better than one measured while the map is on its way back from an error
    bool const has_delay = (answer_count_ >= LOCK_DELAYS) && (update_count_ == FAST_UPDATES);
    if ((trips.count > 0) && ((good_count_ == GOOD_WINDOWS) || (!has_delay))) {
        answer_count_ = std::min(answer_count_ + trips.count, LOCK_DELAYS);
        add_trip(static_cast<int32_t>(trips.received - map_.at(trips.sent)));
    }
}

/// Half of the shortest of the last round trips is the delay, once there are LOCK_DELAYS answers.
void EarliestEstimator::add_trip(int32_t const trip) noexcept
{
    trips_[trip_count_ % trips_.size()] = trip;
    ++trip_count_;
    if (answer_count_ >= LOCK_DELAYS) {
        auto const known = std::span{trips_}.first(std::min(trip_count_, trips_.size()));
        delay_ = std::max<int32_t>(std::ranges::min(known), 0) / 2;
    }
}

}  // namespace padl::ptp
