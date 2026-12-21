#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// A clock domain's timebase: an affine map from PTP time to the domain's time, fitted by least
/// squares from (PTP time, sample count) pairs that the domain's source supplies. The fit runs on
/// a control thread; the Timebase it publishes is read on the real-time tick.

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace padl::mediaclock {

/// The map t_d = domain_ns + (t - reference_ns) * (1 + rate_offset), anchored at PTP time
/// reference_ns. Trivially copyable, for publication through an itc::SeqlockValue.
struct Timebase
{
    int64_t reference_ns{0};  ///< PTP time of the anchor, ns
    int64_t domain_ns{0};     ///< domain time at the anchor, ns
    double rate_offset{0.0};  ///< r: domain ns per PTP ns, minus one (1e-6 is 1 ppm)
    /// Bumped at each lock (a join, or an absolute fit's re-anchor, which may jump) and at a free_run() of a
    /// follow_phase fit that had locked.
    uint32_t epoch{0};
    bool running{false};   ///< outputs in the domain send: locked or in holdover, a follow_phase fit's always
    bool locked{false};    ///< the fit is locked to its source (not before a lock, not in holdover)
    uint16_t restarts{0};  ///< a follow_phase fit's media clock restarts: a talker toggles mr on each change
    /// The reference steps the timebase was moved onto (TimebaseEstimator::shift_reference()), summed, ns: a reader
    /// that saw its reference step tells by it whether this timebase is on the stepped timescale yet.
    int64_t reference_shift_ns{0};

    /// The provisional map before a first lock: domain time is PTP time; not running.
    [[nodiscard]] static constexpr auto identity() noexcept -> Timebase { return Timebase{}; }

    /// Domain time at PTP time t_phc, ns: one subtraction, one multiply-add, one rounding.
    [[nodiscard]] auto to_domain(int64_t t_phc) const noexcept -> int64_t
    {
        int64_t const dt = t_phc - reference_ns;
        return domain_ns + dt + std::llround(rate_offset * static_cast<double>(dt));
    }

    /// PTP time at domain time t_d, ns; inverts to_domain() within a nanosecond.
    [[nodiscard]] auto from_domain(int64_t t_d) const noexcept -> int64_t
    {
        int64_t const dd = t_d - domain_ns;
        return reference_ns + dd - std::llround(static_cast<double>(dd) * rate_offset / (1.0 + rate_offset));
    }

    /// Field-wise equality.
    friend constexpr auto operator==(Timebase const&, Timebase const&) noexcept -> bool = default;
};

static_assert(sizeof(Timebase) == 40);
static_assert(offsetof(Timebase, locked) == 29);
static_assert(offsetof(Timebase, restarts) == 30);
static_assert(offsetof(Timebase, reference_shift_ns) == 32);
static_assert(std::is_trivially_copyable_v<Timebase>);

/// One pair from a domain's source: PTP time, frames since the source's epoch began, the
/// source's rate, and an epoch the source bumps when its count restarts.
struct ClockSample
{
    uint64_t reference_ns{0};  ///< PTP time of frame `count`, ns
    uint64_t count{0};         ///< frames since the epoch began
    uint32_t rate_hz{0};       ///< the source's nominal rate; 0 makes the pair ignored (a hold excepted)
    uint32_t epoch{0};         ///< changes when count restarts

    /// The count of a hold: no pair, the source's timestamps withheld as uncertain at reference_ns.
    static constexpr uint64_t HOLD_COUNT = ~uint64_t{0};

    /// A hold at PTP time @p reference_ns: the source is there, its timestamps uncertain (IEEE 1722-2016
    /// Clause 4.4.4.7, tu): the fit keeps its window and lock and takes no pair (TimebaseEstimator::feed).
    [[nodiscard]] static constexpr auto hold(uint64_t const reference_ns) noexcept -> ClockSample
    {
        return ClockSample{.reference_ns = reference_ns, .count = HOLD_COUNT};
    }
    [[nodiscard]] constexpr auto is_hold() const noexcept -> bool { return rate_hz == 0 && count == HOLD_COUNT; }
};

static_assert(sizeof(ClockSample) == 24);

/// Starting values for one kind of source (window, lock, step, holdover); tuned on the bench.
struct TimebaseEstimatorParams
{
    uint32_t window_pairs{2048};  ///< pairs fitted, at most TimebaseEstimator::MAX_WINDOW_PAIRS
    /// A pair older than the newest by more than this leaves a window of over MIN_SPAN_PAIRS and lock_pairs, ns; 0: no limit.
    int64_t window_span_ns{0};
    uint32_t lock_pairs{256};                   ///< pairs needed before the fit may lock
    int64_t lock_span_ns{250'000'000};          ///< PTP time those pairs must span, ns
    int64_t lock_rms_ns{2'000};                 ///< locked while the RMS residual is under this, ns
    double lock_rate_ppm{500.0};                ///< and |rate offset| is under this, ppm
    int64_t step_threshold_ns{20'000};          ///< a residual over this is held, not fitted, ns
    uint32_t step_pairs{3};                     ///< this many held in a row is a step
    int64_t step_span_ns{0};                    ///< and they span this much PTP time, ns: one rule at any cadence
    int64_t reference_timeout_ns{100'000'000};  ///< no pair for this long: reference absent, ns
    /// Nonzero: the timeout is this many of the window's mean pair intervals, within [reference_timeout_ns,
    /// reference_timeout_max_ns], and the ceiling while under two pairs are held: a sender's own cadence sets it.
    uint32_t timeout_intervals{0};
    int64_t reference_timeout_max_ns{0};  ///< the ceiling of a cadence-derived timeout, ns
    int64_t holdover_ns{5'000'000'000};   ///< run on the last timebase this long after the last good fit, ns
    bool absolute{false};                 ///< domain time is the source's own time: each lock re-anchors, not joins
    /// An absolute fit that confirms a step while locked keeps its lock: the timebase moves by the step at its rate, in a
    /// new epoch, the pairs before the step dropped, and its rate is fitted afresh from the pairs after it until the
    /// window locks again. Off: the timebase stops at the step until the fit relocks (16 pairs for phc_pairs()).
    bool keep_lock_on_step{false};
    /// With keep_lock_on_step: a step confirmed after a kept one, before the window locks again (a PHC its servo is
    /// still slewing onto the same grandmaster), keeps the lock too, as does a window that stops meeting the lock while
    /// its reference is present: each restarts the window from its newest pairs, the timebase moved onto them at the rate
    /// in force, so the fit follows the source's moves. Off: the first restarts the fit, the second holds over.
    bool keep_lock_while_settling{false};
    /// A media clock follower (clears `absolute`): runs from the start, holds over without end, each lock landing the
    /// source's frames on its frame grid; a loss of the reference, and a lock after it, after a source discontinuity or
    /// moving domain time by over RESTART_NS, each count a restart (IEEE 1722-2016 Clause 4.4.4.3).
    bool follow_phase{false};

    /// An AVB stream, one pair per millisecond (every 8th class A packet).
    [[nodiscard]] static constexpr auto avb_stream() noexcept -> TimebaseEstimatorParams { return TimebaseEstimatorParams{}; }

    /// RTCP sender reports (RFC 3550 Section 6.4.1), every one fed, from RFC 3550's randomised 5 s to IPMX's 10 ms (VSF
    /// TR-10-1 Section 8.10.1): 15 s of them (16 at least), locked on 4 spanning 2.5 s, lost after 3 mean intervals (1 to 20 s).
    [[nodiscard]] static constexpr auto rtcp_sender_reports() noexcept -> TimebaseEstimatorParams
    {
        return TimebaseEstimatorParams{
            .window_pairs = 2048,
            .window_span_ns = 15'000'000'000,
            .lock_pairs = 4,
            .lock_span_ns = 2'500'000'000,
            .step_pairs = 2,
            .step_span_ns = 2'000'000'000,
            .reference_timeout_ns = 1'000'000'000,
            .timeout_intervals = 3,
            .reference_timeout_max_ns = 20'000'000'000,
        };
    }

    /// A CRF stream (Milan v1.2 Section 7.3), 500 timestamps a second (48 kHz, timestamp_interval 96).
    [[nodiscard]] static constexpr auto crf() noexcept -> TimebaseEstimatorParams
    {
        return TimebaseEstimatorParams{.window_pairs = 1024, .lock_pairs = 128};
    }

    /// `params` as a media clock follower: follow_phase set (a fit then ignores `absolute`).
    [[nodiscard]] static constexpr auto follower(TimebaseEstimatorParams params) noexcept -> TimebaseEstimatorParams
    {
        params.follow_phase = true;
        return params;
    }

    /// A CRF stream a talker follows: follower(crf()).
    [[nodiscard]] static constexpr auto crf_follower() noexcept -> TimebaseEstimatorParams { return follower(crf()); }

    /// PHC-to-PHC cross-timestamps against a followed PTP instance, 16 a second; count is that
    /// PTP's time in ns at rate_hz 1e9, and domain time is that PTP's time (absolute).
    [[nodiscard]] static constexpr auto phc_pairs() noexcept -> TimebaseEstimatorParams
    {
        return TimebaseEstimatorParams{
            .window_pairs = 64,
            .lock_pairs = 16,
            .lock_span_ns = 900'000'000,
            .lock_rms_ns = 1'000,
            .step_threshold_ns = 2'000,
            .reference_timeout_ns = 500'000'000,
            .absolute = true,
        };
    }
};

/// Whose timescale an absolute fit's source keeps across a step of the reference (TimebaseEstimator::shift_reference()).
enum class SourceTimescale : uint8_t
{
    reference,    ///< the reference's: the source stepped with it (a member on the reference's grandmaster)
    independent,  ///< its own: the source did not step (another network's grandmaster)
};

/// A domain's fit state, for reporting.
struct TimebaseEstimatorStatus
{
    bool locked{false};             ///< the window meets the lock criteria and the reference is present
    bool holdover{false};           ///< running on the last timebase after losing lock
    bool reference_present{false};  ///< a pair arrived within reference_timeout_ns
    double rate_offset_ppm{0.0};    ///< the latest fit's rate offset, else the timebase's, ppm
    int64_t residual_ns{0};         ///< the latest fit's RMS residual, ns (0 with no fit)
    int64_t last_step_ns{0};        ///< PTP time of the last step's first pair, ns; 0 for none
    uint32_t steps{0};              ///< steps detected
    uint32_t outliers{0};           ///< held pairs dropped as outliers
    uint32_t pairs{0};              ///< pairs in the window
    bool step_suspected{false};     ///< pairs are being held as a possible step, not yet confirmed or dropped
    /// Steps confirmed from held pairs, a step of a fit too short to count in `steps` included: every move of the source.
    uint32_t discontinuities{0};
    int64_t last_discontinuity_source_ns{0};  ///< the source's time at the last one's first pair, ns (the moved timescale)
    int64_t last_discontinuity_step_ns{0};    ///< its size: that pair against the fit before it, in source ns
};

/// Least-squares fit of a domain's time against PTP time over a window of pairs; control thread only, no allocation.
/// feed() each pair, update() once per pass, and publish timebase() when it returns true. Each lock joins the new timebase
/// to the old, so domain time never jumps; an absolute fit re-anchors on the source's time and stops on a step.
class TimebaseEstimator
{
  public:
    /// The largest window_pairs a preset may ask for (the window is a fixed array).
    static constexpr size_t MAX_WINDOW_PAIRS = 2048;
    /// A follower's lock that moves domain time by more than this is a restart, whatever came before it, ns.
    static constexpr int64_t RESTART_NS = 1'000;
    /// The largest step_pairs a preset may ask for; a step spanning more pairs restarts the window from its last ones.
    static constexpr size_t MAX_STEP_PAIRS = 8;
    /// window_span_ns never trims a window to fewer pairs than this: a slow sender's fit keeps its averaging.
    static constexpr size_t MIN_SPAN_PAIRS = 16;

    /// A fit with the given preset: window_pairs clamped to [2, MAX_WINDOW_PAIRS], step_pairs to
    /// [1, MAX_STEP_PAIRS], lock_pairs to [2, window_pairs].
    explicit TimebaseEstimator(TimebaseEstimatorParams const& params) noexcept;

    /// Record one pair: a new epoch or rate resets the window; once a fit spans lock_pairs / 8 (at
    /// least 3), a residual over the step threshold is held and step_pairs in a row restart the
    /// window from them (a step, if the fit spanned lock_pairs). A hold (ClockSample::hold) is no
    /// pair: the reference stays present to its time, the window and the lock as they are.
    void feed(ClockSample const& sample) noexcept;

    /// Refit if pairs arrived, then move between locked, holdover and unlocked at PTP time now_ns;
    /// no pair for reference_timeout_ns resets the window. True when timebase() should be published.
    [[nodiscard]] auto update(int64_t now_ns) noexcept -> bool;

    /// The current timebase: identity() before the first lock, running while locked or in holdover (a follow_phase fit's
    /// always).
    [[nodiscard]] auto timebase() const noexcept -> Timebase { return published_; }

    /// A follow_phase fit (else nothing) stops following at now_ns: the timebase runs on at the reference's rate, continuous,
    /// in a new epoch, a restart once it had locked; the window dropped. Pairs fed afterwards are followed afresh.
    void free_run(int64_t now_ns) noexcept;

    /// A follow_phase fit (else nothing) leaves its source at now_ns as free_run() does (a restart once it had locked),
    /// then adopts another source kind's preset, clamped as constructed and kept a follower: the old source forgotten
    /// (window, reference, epoch), the timebase continuous.
    void retune(int64_t now_ns, TimebaseEstimatorParams const& params) noexcept;

    /// The reference timescale stepped by `step_ns` (new minus old) at `at_ns`, its instant on the stepped timescale: the
    /// timebase and the pairs from before it move onto the stepped timescale, so the domain's time at the stepped time is
    /// what it was and the source's pairs after it fit on as before. A pair already stamped on the stepped timescale stays,
    /// however late at_ns is told. Nothing for an absolute fit whose `source` stepped with the reference (the default);
    /// one whose source is independent moves as any fit does, its domain time still its source's own.
    void shift_reference(int64_t step_ns, int64_t at_ns, SourceTimescale source = SourceTimescale::reference) noexcept;
    /// Whether `sample`, not yet fed, is stamped on the reference timescale stepped by `step_ns` at `at_ns`, so a caller
    /// feeds it after shift_reference() and an earlier one before: placed against the fit as shift_reference() places its
    /// own pairs. One of a new source epoch or rate, which restarts the window, is after; a hold is placed by its time.
    [[nodiscard]] auto stamped_after_step(ClockSample const& sample, int64_t step_ns, int64_t at_ns) const noexcept -> bool;

    /// Lock state, rate offset, residual and step counts as of the last feed() and update().
    [[nodiscard]] auto status() const noexcept -> TimebaseEstimatorStatus;

    /// The preset in use, after clamping.
    [[nodiscard]] auto params() const noexcept -> TimebaseEstimatorParams const& { return params_; }

  private:
    struct Pair
    {
        int64_t reference_ns;
        int64_t source_ns;
    };

    enum class State : uint8_t
    {
        unlocked,
        locked,
        holdover,
    };

    void push(Pair const& p) noexcept;
    /// Drops the oldest pairs past window_span_ns of the newest, keeping MIN_SPAN_PAIRS and lock_pairs.
    void trim_span() noexcept;
    /// window_pairs, step_pairs and lock_pairs clamped to their ranges; absolute cleared on a follower.
    [[nodiscard]] static auto clamped(TimebaseEstimatorParams params) noexcept -> TimebaseEstimatorParams;
    void reset_window() noexcept;
    void source_discontinuity() noexcept;
    void refit() noexcept;
    /// Fits the window by least squares, centred on `anchor`; false, the old fit kept, when degenerate.
    [[nodiscard]] auto fit_window(Pair const& anchor) noexcept -> bool;
    /// The RMS residual of the window about the fit, ns.
    [[nodiscard]] auto rms_residual() const noexcept -> double;
    /// Restarts the window when the source's epoch or rate changes, and remembers them.
    void track_source(ClockSample const& sample) noexcept;
    /// Accepts a pair's reference time; false when out of order or repeated.
    /// A hold at @p reference_ns: the reference followed stays present to that time; no pair is taken.
    void hold_reference(int64_t reference_ns) noexcept;
    [[nodiscard]] auto accept_reference(int64_t reference_ns) noexcept -> bool;
    /// Holds a pair off the fit when its residual says it may be a step; true when it was held.
    [[nodiscard]] auto screen_step(Pair const& p) noexcept -> bool;
    /// Holds a step candidate; enough in a row, spanning step_span_ns, restart the window from them (a step, once the
    /// fit was long).
    void hold(Pair const& p) noexcept;
    /// Restarts the window from the pairs held: a step when the fit spanned lock_pairs.
    void confirm_step() noexcept;
    /// confirm_step()'s move counted with its source time and size (TimebaseEstimatorStatus::discontinuities).
    void count_discontinuity() noexcept;
    /// keep_lock_on_step's step: the window restarted from the `held` pairs, the timebase moved onto them at its rate.
    void keep_lock_across_step(size_t held) noexcept;
    /// keep_lock_while_settling: a locked window that no longer meets the lock while its reference is present (the
    /// source's rate moving under it) restarted from its newest pairs, the lock kept as across a step; true when it was.
    [[nodiscard]] auto settle_window() noexcept -> bool;
    /// After keep_lock_across_step(): the window's refit published as it grows, until it locks as before (or loses
    /// its reference); true when the timebase changed.
    [[nodiscard]] auto follow_after_step(int64_t now_ns, bool refitted) noexcept -> bool;
    /// The time without a pair after which the reference is absent: fixed, or from the window's cadence.
    [[nodiscard]] auto reference_timeout() const noexcept -> int64_t;
    /// Notes whether the reference is present at `now_ns`; pairs from before a silence are dropped.
    void check_reference(int64_t now_ns) noexcept;
    /// Publishes the locked timebase, joining it to the one in use when the lock is new; true when published.
    [[nodiscard]] auto publish_locked(int64_t now_ns, bool refitted) noexcept -> bool;
    /// Goes to holdover, then unlocked once the holdover runs out (a follow_phase fit never); true when the timebase stopped.
    [[nodiscard]] auto lose_lock(int64_t now_ns) noexcept -> bool;
    /// The domain constant joining the new timebase to the one in use at `now_ns`: on the source's frame grid when follow_phase.
    [[nodiscard]] auto join_constant(int64_t now_ns) const noexcept -> int64_t;
    /// shift_reference()'s pairs: each in the window and each held that is from before the step, moved by `step_ns`.
    void shift_pairs(int64_t step_ns, int64_t at_ns) noexcept;
    /// `p`'s reference time after a reference step of `step_ns` at `at_ns`: moved when `p` is from before it (nearer the
    /// fit than a step off it), else as it is.
    [[nodiscard]] auto shifted_reference(Pair const& p, int64_t step_ns, int64_t at_ns) const noexcept -> int64_t;
    /// A media clock restart: counted in the published timebase, which update() publishes.
    void restart() noexcept;
    /// Drops the window: the fit is unlocked until its source locks afresh.
    void forget_source() noexcept;
    /// free_run()'s new timebase: the one in use at `now_ns`, at the reference's rate, in a new epoch; a restart.
    void run_at_reference_rate(int64_t now_ns) noexcept;
    /// A follower's lock at `now_ns`: a restart unless it regains the source it was following in place.
    void notify_follow_lock(int64_t now_ns) noexcept;
    [[nodiscard]] auto pair_at(size_t i) const noexcept -> Pair const&;
    [[nodiscard]] auto newest() const noexcept -> Pair const& { return pair_at(size_ - 1); }
    [[nodiscard]] auto residual(Pair const& p) const noexcept -> double;
    [[nodiscard]] auto fitted_source_ns(int64_t t_phc) const noexcept -> int64_t;
    [[nodiscard]] auto check_pairs() const noexcept -> size_t;
    template <class F>
    void for_each_pair(F const& f) const noexcept;
    [[nodiscard]] auto meets_lock() const noexcept -> bool;
    [[nodiscard]] auto locked_timebase() const noexcept -> Timebase;

    TimebaseEstimatorParams params_;
    std::array<Pair, MAX_WINDOW_PAIRS> window_{};
    size_t head_{0};  // index of the oldest pair
    size_t size_{0};
    size_t pending_{0};                        // pairs since the last refit
    std::array<Pair, MAX_STEP_PAIRS> held_{};  // the newest of the pairs held, oldest first
    size_t held_count_{0};                     // pairs held in a row (held_ keeps the last MAX_STEP_PAIRS)
    int64_t held_first_ns_{0};                 // PTP time of the first pair held
    Pair held_first_{};                        // the first pair held, kept when held_ has moved on past it

    bool have_reference_{false};
    int64_t last_reference_ns_{0};  // newest pair accepted, fitted or held
    bool have_source_{false};
    uint32_t source_epoch_{0};
    uint32_t source_rate_hz_{0};

    // The latest fit: source_ns = anchor_source_ns_ + intercept_ + slope_ * (t - anchor_reference_ns_).
    bool fit_valid_{false};
    size_t fit_pairs_{0};
    int64_t anchor_reference_ns_{0};
    int64_t anchor_source_ns_{0};
    double intercept_{0.0};
    double slope_{1.0};
    double rms_ns_{0.0};

    State state_{State::unlocked};
    int64_t domain_constant_ns_{0};  // the epoch's constant: domain_ns = source_ns + this; 0 when absolute
    int64_t last_good_ns_{0};
    bool reference_present_{false};
    bool publish_pending_{false};   // the timebase changed outside a lock since the last update()
    bool following_{false};         // a follower locked to its source and has not lost it since
    bool source_restarted_{false};  // a step or new epoch of the source since the last lock
    bool after_step_{false};        // keep_lock_on_step: locked across a step, the window not yet full again
    Timebase published_{Timebase::identity()};
    int64_t last_step_ns_{0};
    uint32_t steps_{0};
    uint32_t discontinuities_{0};
    int64_t last_discontinuity_source_ns_{0};
    int64_t last_discontinuity_step_ns_{0};
    uint32_t outliers_{0};
};

}  // namespace padl::mediaclock
