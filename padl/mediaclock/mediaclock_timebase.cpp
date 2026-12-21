// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/mediaclock/mediaclock_timebase.hpp"

#include "statusbar/status/statusbar_assert.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace padl::mediaclock {

namespace {

constexpr uint64_t NS_PER_SECOND = 1'000'000'000;

/// Source time of frame `count` at `rate_hz`, rounded to the nanosecond, without overflow.
[[nodiscard]] constexpr auto source_ns_for(uint64_t count, uint32_t rate_hz) noexcept -> int64_t
{
    uint64_t const seconds = count / rate_hz;
    uint64_t const frames = count % rate_hz;
    return static_cast<int64_t>((seconds * NS_PER_SECOND) + (((frames * NS_PER_SECOND) + (rate_hz / 2)) / rate_hz));
}

/// `ns` rounded to the nearest whole frame at `rate_hz`, without overflow: a domain constant on the frame grid.
[[nodiscard]] constexpr auto on_frame_grid(int64_t const ns, uint32_t const rate_hz) noexcept -> int64_t
{
    if (rate_hz == 0) {
        return ns;
    }
    if (ns < 0) {
        return -on_frame_grid(-ns, rate_hz);
    }
    auto const whole = static_cast<uint64_t>(ns);
    uint64_t const frames =
        ((whole / NS_PER_SECOND) * rate_hz) + ((((whole % NS_PER_SECOND) * rate_hz) + (NS_PER_SECOND / 2)) / NS_PER_SECOND);
    return source_ns_for(frames, rate_hz);
}

}  // namespace

auto TimebaseEstimator::clamped(TimebaseEstimatorParams params) noexcept -> TimebaseEstimatorParams
{
    params.window_pairs = std::clamp<uint32_t>(params.window_pairs, 2, MAX_WINDOW_PAIRS);
    params.step_pairs = std::clamp<uint32_t>(params.step_pairs, 1, MAX_STEP_PAIRS);
    params.lock_pairs = std::clamp<uint32_t>(params.lock_pairs, 2, params.window_pairs);
    params.absolute = params.absolute && !params.follow_phase;  // a follower joins, it never re-anchors
    return params;
}

TimebaseEstimator::TimebaseEstimator(TimebaseEstimatorParams const& params) noexcept
    : params_{clamped(params)}
{
    // A follower runs from the start, on the identity timebase: the first update() publishes it.
    published_.running = params_.follow_phase;
    publish_pending_ = params_.follow_phase;
}

auto TimebaseEstimator::pair_at(size_t i) const noexcept -> Pair const&
{
    return window_[(head_ + i) % params_.window_pairs];
}

auto TimebaseEstimator::check_pairs() const noexcept -> size_t
{
    return std::max<size_t>(3, params_.lock_pairs / 8);
}

template <class F>
void TimebaseEstimator::for_each_pair(F const& f) const noexcept
{
    size_t const first = std::min<size_t>(size_, params_.window_pairs - head_);
    for (size_t i = 0; i < first; ++i) {
        f(window_[head_ + i]);
    }
    for (size_t i = 0; i < size_ - first; ++i) {
        f(window_[i]);
    }
}

void TimebaseEstimator::push(Pair const& p) noexcept
{
    STATUSBAR_ASSERT(params_.window_pairs >= 2);  // clamped by the constructor
    if (size_ == params_.window_pairs) {
        head_ = (head_ + 1) % params_.window_pairs;
        --size_;
    }
    window_[(head_ + size_) % params_.window_pairs] = p;
    ++size_;
    ++pending_;
    trim_span();
}

void TimebaseEstimator::trim_span() noexcept
{
    if (params_.window_span_ns <= 0) {
        return;
    }
    size_t const floor = std::max<size_t>(params_.lock_pairs, MIN_SPAN_PAIRS);
    while (size_ > floor && (newest().reference_ns - pair_at(0).reference_ns) > params_.window_span_ns) {
        head_ = (head_ + 1) % params_.window_pairs;
        --size_;
    }
}

void TimebaseEstimator::reset_window() noexcept
{  // NOLINT(statusbar-block-statements): the window's fields reset together
    head_ = 0;
    size_ = 0;
    pending_ = 0;
    held_count_ = 0;
    fit_valid_ = false;
    fit_pairs_ = 0;
    if (state_ == State::locked) {
        state_ = State::holdover;
    }
}

void TimebaseEstimator::source_discontinuity() noexcept
{
    reset_window();
    source_restarted_ = true;  // a follower's next lock is a restart even where it lands
    if (params_.absolute && state_ != State::unlocked) {
        state_ = State::unlocked;  // the last timebase is no longer the source's time
        published_.running = false;
        publish_pending_ = true;
    }
}

auto TimebaseEstimator::fitted_source_ns(int64_t t_phc) const noexcept -> int64_t
{
    return anchor_source_ns_ + std::llround(intercept_ + (slope_ * static_cast<double>(t_phc - anchor_reference_ns_)));
}

auto TimebaseEstimator::residual(Pair const& p) const noexcept -> double
{
    double const ds = static_cast<double>(p.source_ns - anchor_source_ns_);
    return ds - intercept_ - (slope_ * static_cast<double>(p.reference_ns - anchor_reference_ns_));
}

void TimebaseEstimator::track_source(ClockSample const& sample) noexcept
{
    if (have_source_ && (sample.epoch != source_epoch_ || sample.rate_hz != source_rate_hz_)) {
        outliers_ += static_cast<uint32_t>(held_count_);
        source_discontinuity();
    }
    have_source_ = true;
    source_epoch_ = sample.epoch;
    source_rate_hz_ = sample.rate_hz;
}

void TimebaseEstimator::hold_reference(int64_t const reference_ns) noexcept
{
    // Only a reference already followed is held: a hold before the first pair brings nothing to keep.
    if (have_reference_ && reference_ns > last_reference_ns_) {
        last_reference_ns_ = reference_ns;
    }
}

auto TimebaseEstimator::accept_reference(int64_t const reference_ns) noexcept -> bool
{
    if (have_reference_ && reference_ns <= last_reference_ns_) {
        return false;
    }
    have_reference_ = true;
    last_reference_ns_ = reference_ns;
    return true;
}

void TimebaseEstimator::hold(Pair const& p) noexcept
{
    held_first_ = held_count_ == 0 ? p : held_first_;
    held_first_ns_ = held_first_.reference_ns;
    if (held_count_ < MAX_STEP_PAIRS) {
        held_[held_count_] = p;
    } else {
        std::shift_left(held_.begin(), held_.end(), 1);  // the newest kept, oldest first
        held_.back() = p;
    }
    ++held_count_;
    if (held_count_ >= params_.step_pairs && (p.reference_ns - held_first_ns_) >= params_.step_span_ns) {
        confirm_step();
    }
}

void TimebaseEstimator::count_discontinuity() noexcept
{
    // Held pairs are screened against a valid fit: the first's residual is the move, however many were held.
    ++discontinuities_;
    last_discontinuity_source_ns_ = held_first_.source_ns;
    last_discontinuity_step_ns_ = std::llround(residual(held_first_));
}

void TimebaseEstimator::confirm_step() noexcept
{
    count_discontinuity();
    bool const stepped = fit_pairs_ >= params_.lock_pairs;  // a shorter fit is restarted, not stepped
    if (stepped) {
        ++steps_;
        last_step_ns_ = held_first_ns_;
    }
    size_t const n = std::min(held_count_, MAX_STEP_PAIRS);
    bool const settling = after_step_ && params_.keep_lock_while_settling;  // a short fit, its lock kept from the last step
    if ((stepped || settling) && params_.keep_lock_on_step && params_.absolute && state_ == State::locked) {
        keep_lock_across_step(n);
        return;
    }
    source_discontinuity();
    for (size_t i = 0; i < n; ++i) {
        push(held_[i]);
    }
}

void TimebaseEstimator::keep_lock_across_step(size_t const held) noexcept
{
    Timebase const kept = published_;
    reset_window();
    for (size_t i = 0; i < held; ++i) {
        push(held_[i]);
    }
    published_ = Timebase{
        .reference_ns = newest().reference_ns,
        .domain_ns = newest().source_ns,
        .rate_offset = kept.rate_offset,
        .epoch = kept.epoch + 1,
        .running = true,
        .locked = true,
        .restarts = kept.restarts,
        .reference_shift_ns = kept.reference_shift_ns};
    state_ = State::locked;
    last_good_ns_ = newest().reference_ns;
    after_step_ = true;
    publish_pending_ = true;
}

auto TimebaseEstimator::settle_window() noexcept -> bool
{
    bool const kept = params_.keep_lock_while_settling && params_.keep_lock_on_step && params_.absolute;
    if (!kept || state_ != State::locked || !reference_present_ || !fit_valid_ || held_count_ != 0 || size_ < check_pairs()) {
        return false;
    }
    size_t const n = std::min<size_t>(check_pairs(), MAX_STEP_PAIRS);
    for (size_t i = 0; i < n; ++i) {
        held_[i] = pair_at(size_ - n + i);  // the newest, oldest first, as a step's held pairs
    }
    keep_lock_across_step(n);
    return true;
}

auto TimebaseEstimator::follow_after_step(int64_t const now_ns, bool const refitted) noexcept -> bool
{
    if (!reference_present_) {
        after_step_ = false;
        return lose_lock(now_ns);
    }
    if (meets_lock()) {
        after_step_ = false;
        return publish_locked(now_ns, true);
    }
    if (!refitted || !fit_valid_ || fit_pairs_ < check_pairs()) {
        return false;
    }
    last_good_ns_ = now_ns;
    published_ = locked_timebase();  // the rate as the pairs after the step give it, the epoch kept
    return true;
}

auto TimebaseEstimator::screen_step(Pair const& p) noexcept -> bool
{
    if (!fit_valid_ || fit_pairs_ < check_pairs()) {
        return false;
    }
    if (std::abs(residual(p)) > static_cast<double>(params_.step_threshold_ns)) {
        hold(p);
        return true;
    }
    outliers_ += static_cast<uint32_t>(held_count_);  // the pairs held were outliers, not a step
    held_count_ = 0;
    return false;
}

void TimebaseEstimator::feed(ClockSample const& sample) noexcept
{
    if (sample.is_hold()) {
        hold_reference(static_cast<int64_t>(sample.reference_ns));
        return;
    }
    if (sample.rate_hz == 0) {
        return;
    }
    track_source(sample);
    Pair const p{
        .reference_ns = static_cast<int64_t>(sample.reference_ns), .source_ns = source_ns_for(sample.count, sample.rate_hz)};
    if (!accept_reference(p.reference_ns) || screen_step(p)) {
        return;
    }
    push(p);
}

auto TimebaseEstimator::fit_window(Pair const& anchor) noexcept -> bool
{  // NOLINT(statusbar-block-statements): an ordinary least-squares fit, read as one derivation
    double const n = static_cast<double>(size_);
    double sum_x = 0.0;
    double sum_y = 0.0;
    double sum_xx = 0.0;
    double sum_xy = 0.0;
    for_each_pair([&](Pair const& p) {
        auto const x = static_cast<double>(p.reference_ns - anchor.reference_ns);
        auto const y = static_cast<double>(p.source_ns - anchor.source_ns);
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
    });
    double const mean_x = sum_x / n;
    double const mean_y = sum_y / n;
    double const sxx = sum_xx - (n * mean_x * mean_x);
    double const sxy = sum_xy - (n * mean_x * mean_y);
    if (sxx <= 0.0) {
        return false;
    }
    slope_ = sxy / sxx;
    intercept_ = mean_y - (slope_ * mean_x);
    anchor_reference_ns_ = anchor.reference_ns;
    anchor_source_ns_ = anchor.source_ns;
    return true;
}

auto TimebaseEstimator::rms_residual() const noexcept -> double
{
    double rss = 0.0;
    for_each_pair([&](Pair const& p) {
        double const r = residual(p);
        rss += r * r;
    });
    return std::sqrt(rss / static_cast<double>(size_));
}

void TimebaseEstimator::refit() noexcept
{
    pending_ = 0;
    // Centre on the newest pair: integer subtraction first, so nothing loses a nanosecond.
    fit_valid_ = size_ >= 2 && fit_window(newest());
    if (fit_valid_) {
        rms_ns_ = rms_residual();
        fit_pairs_ = size_;
    }
}

auto TimebaseEstimator::meets_lock() const noexcept -> bool
{
    return fit_valid_ && fit_pairs_ >= params_.lock_pairs &&
        (newest().reference_ns - pair_at(0).reference_ns) >= params_.lock_span_ns &&
        rms_ns_ < static_cast<double>(params_.lock_rms_ns) && std::abs(slope_ - 1.0) < params_.lock_rate_ppm * 1e-6;
}

auto TimebaseEstimator::locked_timebase() const noexcept -> Timebase
{
    return Timebase{
        .reference_ns = anchor_reference_ns_,
        .domain_ns = anchor_source_ns_ + std::llround(intercept_) + domain_constant_ns_,
        .rate_offset = slope_ - 1.0,
        .epoch = published_.epoch,
        .running = true,
        .locked = true,
        .restarts = published_.restarts,
        .reference_shift_ns = published_.reference_shift_ns,
    };
}

void TimebaseEstimator::restart() noexcept
{
    ++published_.restarts;
    publish_pending_ = true;
}

auto TimebaseEstimator::reference_timeout() const noexcept -> int64_t
{
    if (params_.timeout_intervals == 0) {
        return params_.reference_timeout_ns;
    }
    if (size_ < 2) {
        return params_.reference_timeout_max_ns;
    }
    int64_t const mean = (newest().reference_ns - pair_at(0).reference_ns) / static_cast<int64_t>(size_ - 1);
    int64_t const ceiling = std::max(params_.reference_timeout_max_ns, params_.reference_timeout_ns);
    return std::clamp(mean * params_.timeout_intervals, params_.reference_timeout_ns, ceiling);
}

void TimebaseEstimator::check_reference(int64_t const now_ns) noexcept
{
    bool const was_present = reference_present_;
    reference_present_ = have_reference_ && (now_ns - last_reference_ns_) <= reference_timeout();
    if (!reference_present_ && size_ != 0) {
        reset_window();
    }
    // A follower that loses the reference it followed restarts its media clock (on the timebase it holds).
    if (was_present && !reference_present_ && std::exchange(following_, false)) {
        restart();
    }
}

void TimebaseEstimator::notify_follow_lock(int64_t const now_ns) noexcept
{
    // The first lock after a loss or a source discontinuity restarts, as does one whose grid snap moves domain time
    // by over RESTART_NS; a lock regained on the same source in place does not.
    int64_t const moved = domain_constant_ns_ - (published_.to_domain(now_ns) - fitted_source_ns(now_ns));
    bool const stepped = moved > RESTART_NS || moved < -RESTART_NS;
    if (params_.follow_phase && (!following_ || source_restarted_ || stepped)) {
        restart();
    }
    following_ = params_.follow_phase;
    source_restarted_ = false;
}

auto TimebaseEstimator::join_constant(int64_t const now_ns) const noexcept -> int64_t
{
    if (params_.absolute) {
        return 0;  // the source's own time
    }
    int64_t const joined = published_.to_domain(now_ns) - fitted_source_ns(now_ns);
    return params_.follow_phase ? on_frame_grid(joined, source_rate_hz_) : joined;
}

auto TimebaseEstimator::publish_locked(int64_t const now_ns, bool const refitted) noexcept -> bool
{
    bool const joined = state_ != State::locked;
    if (joined) {
        // Join the new timebase to the one in use at now_ns (only the slope changes; a follower's phase by under half
        // a frame), or adopt the source's own time when absolute.
        domain_constant_ns_ = join_constant(now_ns);
        ++published_.epoch;
        notify_follow_lock(now_ns);
        state_ = State::locked;
    }
    if (!joined && !refitted) {
        return false;
    }
    last_good_ns_ = now_ns;
    published_ = locked_timebase();
    return true;
}

auto TimebaseEstimator::lose_lock(int64_t const now_ns) noexcept -> bool
{
    if (state_ == State::locked) {
        state_ = State::holdover;
    }
    if (std::exchange(published_.locked, false)) {
        publish_pending_ = true;  // the timebase runs on, no longer locked to its source
    }
    if (state_ == State::holdover && !params_.follow_phase && (now_ns - last_good_ns_) > params_.holdover_ns) {
        state_ = State::unlocked;
        published_.running = false;
        return true;
    }
    return false;
}

auto TimebaseEstimator::update(int64_t now_ns) noexcept -> bool
{
    bool const refitted = pending_ != 0;
    if (refitted) {
        refit();
    }
    check_reference(now_ns);
    bool const changed = after_step_         ? follow_after_step(now_ns, refitted)
        : reference_present_ && meets_lock() ? publish_locked(now_ns, refitted)
                                             : settle_window() || lose_lock(now_ns);
    return std::exchange(publish_pending_, false) || changed;
}

void TimebaseEstimator::free_run(int64_t const now_ns) noexcept
{
    if (!params_.follow_phase) {
        return;  // only a follower leaves its source: another fit's timebase stays the fit's
    }
    bool const left = state_ != State::unlocked;
    forget_source();
    if (left) {
        run_at_reference_rate(now_ns);
    }
}

void TimebaseEstimator::retune(int64_t const now_ns, TimebaseEstimatorParams const& params) noexcept
{
    if (!params_.follow_phase) {
        return;  // only a follower changes source kind without a new fit
    }
    free_run(now_ns);
    have_reference_ = false;  // the next source's pairs are on their own timeline
    have_source_ = false;
    params_ = clamped(TimebaseEstimatorParams::follower(params));
}

void TimebaseEstimator::run_at_reference_rate(int64_t const now_ns) noexcept
{
    // The timebase in use at now_ns, on at the reference's own rate in a new epoch; the source must lock afresh.
    published_ = Timebase{
        .reference_ns = now_ns,
        .domain_ns = published_.to_domain(now_ns),
        .epoch = published_.epoch + 1,
        .running = true,
        .restarts = published_.restarts,
        .reference_shift_ns = published_.reference_shift_ns,
    };
    restart();
}

void TimebaseEstimator::forget_source() noexcept
{
    // The newest reference stays: a pair from before this is still refused (accept_reference).
    reset_window();
    state_ = State::unlocked;
    reference_present_ = false;
    following_ = false;
}

void TimebaseEstimator::shift_reference(int64_t const step_ns, int64_t const at_ns, SourceTimescale const source) noexcept
{
    if (params_.absolute && source == SourceTimescale::reference) {
        return;  // its domain time is its source's own: it steps with it
    }
    shift_pairs(step_ns, at_ns);
    anchor_reference_ns_ += step_ns;
    published_.reference_ns += step_ns;
    published_.reference_shift_ns += step_ns;
    last_good_ns_ += step_ns;
    publish_pending_ = true;
}

auto TimebaseEstimator::stamped_after_step(ClockSample const& sample, int64_t const step_ns, int64_t const at_ns) const noexcept
    -> bool
{
    auto const reference_ns = static_cast<int64_t>(sample.reference_ns);
    if (sample.rate_hz == 0) {
        return reference_ns >= std::max(at_ns, at_ns - step_ns);  // a hold: no count to place against the fit
    }
    if (have_source_ && (sample.epoch != source_epoch_ || sample.rate_hz != source_rate_hz_)) {
        return true;  // a restarted count holds nothing from before the step, wherever it is fed
    }
    Pair const p{.reference_ns = reference_ns, .source_ns = source_ns_for(sample.count, sample.rate_hz)};
    return shifted_reference(p, step_ns, at_ns) == reference_ns;
}

auto TimebaseEstimator::shifted_reference(Pair const& p, int64_t const step_ns, int64_t const at_ns) const noexcept -> int64_t
{
    // The fit places a pair from before the step on its line and one stamped after it a step off, wherever at_ns is
    // told; without a fit, a pair stamped before both ends of the step is from before it.
    if (!fit_valid_) {
        return p.reference_ns + (p.reference_ns < std::max(at_ns, at_ns - step_ns) ? step_ns : 0);
    }
    double const r = residual(p);
    return p.reference_ns + (std::abs(r) <= std::abs(r + static_cast<double>(step_ns)) ? step_ns : 0);
}

void TimebaseEstimator::shift_pairs(int64_t const step_ns, int64_t const at_ns) noexcept
{
    size_t const held = std::min(held_count_, MAX_STEP_PAIRS);
    // The newest pair accepted (the last held while any are) and the first held, placed before their pairs move.
    int64_t const newest_ns = shifted_reference(
        held > 0 ? held_[held - 1] : (size_ > 0 ? newest() : Pair{.reference_ns = last_reference_ns_, .source_ns = 0}),
        step_ns,
        at_ns);
    held_first_.reference_ns = shifted_reference(held_first_, step_ns, at_ns);
    held_first_ns_ = held_first_.reference_ns;
    for (size_t i = 0; i < size_ + held; ++i) {
        auto& p = i < size_ ? window_[(head_ + i) % params_.window_pairs] : held_[i - size_];
        p.reference_ns = shifted_reference(p, step_ns, at_ns);
    }
    last_reference_ns_ = newest_ns;
}

auto TimebaseEstimator::status() const noexcept -> TimebaseEstimatorStatus
{
    double const rate = fit_valid_ ? slope_ - 1.0 : published_.rate_offset;
    return TimebaseEstimatorStatus{
        .locked = state_ == State::locked,
        .holdover = state_ == State::holdover,
        .reference_present = reference_present_,
        .rate_offset_ppm = rate * 1e6,
        .residual_ns = fit_valid_ ? std::llround(rms_ns_) : 0,
        .last_step_ns = last_step_ns_,
        .steps = steps_,
        .outliers = outliers_,
        .pairs = static_cast<uint32_t>(size_),
        .step_suspected = held_count_ != 0,
        .discontinuities = discontinuities_,
        .last_discontinuity_source_ns = last_discontinuity_source_ns_,
        .last_discontinuity_step_ns = last_discontinuity_step_ns_,
    };
}

}  // namespace padl::mediaclock
