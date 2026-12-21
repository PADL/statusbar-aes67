[← back to module index](README.md)

# mediaclock

`PtpMediaClock`: the PTP-locked media clock of RFC 7273 `a=mediaclk:direct`, mapping a
sample index to PTP time and back, and to the 32-bit RTP and AVTP timestamps on the wire.
`Timebase` and `TimebaseEstimator`: a media clock that is not PTP-locked, as an affine map from
PTP time fitted from its source's (PTP time, sample count) pairs.

## Overview

AES67 streams use the PTP clock itself as the media clock (RFC 7273 Section 5.2): sample index
`n` is presented at PTP time `n / fs`. A sample's index is therefore a pure function of
PTP time, and every device on the same grandmaster agrees on it without exchanging
anything. An RTP timestamp is the low 32 bits of the index plus the stream's direct
offset; an AVTP presentation time is `time_for(index)` modulo 2^32 ns. A bridge maps a
sample from one wire to the other with this arithmetic alone: no rate estimation, no
anchoring, no state.

`PtpMediaClock` is header-only and `constexpr` throughout.

A source on its own oscillator (an AVB talker on internal clock, an RTP sender asserting
`mediaclk:sender`, a CRF stream) defines a clock domain whose time is
`t_d = domain_ns + (t - reference_ns) * (1 + r)` for PTP time `t`: a `Timebase`. Its index
at rate `fs` is `PtpMediaClock{fs}.index_at(t_d)`, so every rate in a domain shares one
timebase. `TimebaseEstimator` estimates the map by least squares over a window of pairs the
source supplies (AVTP presentation time and frame count, an RTCP sender report's NTP/RTP
pair converted to PTP time, a CRF timestamp), detects steps and source restarts, and keeps
domain time continuous across them: each lock joins the new timebase to the one in use at that
instant, so only the slope changes. With `absolute` set (a followed PTP instance, whose time
the domain's outputs announce as `mediaclk:direct`) domain time is the source's own time
instead: a step or new epoch of the source stops the domain (`running` false) until it
re-locks on the source's new time. Gate a `direct` announcement on `running` (a follower is never `direct`). With
`follow_phase` set (a CRF that a talker's streams follow) the domain runs from the start, holds
over without end, lands the source's frames on its own frame grid at each lock, and counts each
loss of the reference, and the next lock after it or after a source discontinuity, in
`Timebase::restarts`: a talker toggles `mr` on a change (IEEE 1722-2016 Clause 4.4.4.3).

## Key types

- `PtpMediaClock` — the clock for one sample rate; `make(fs)` returns `nullopt` for a rate it does not support.
  - `index_at(ptp_ns)` — the latest sample presented at or before a PTP time.
  - `time_for(index)` — the PTP time a sample is presented, rounded up to the nanosecond; `index_at(time_for(n)) == n`.
  - `unwrap(timestamp, reference)` — the full index of a 32-bit wire timestamp nearest a reference index.
  - `rtp_timestamp(index, offset)` / `index_of_rtp(timestamp, offset, reference)` — RTP timestamps under `mediaclk:direct=<offset>`.
  - `avtp_timestamp(index)` — a sample's AVTP presentation time, mod 2^32 ns.
  - `samples_per_tick()` — samples per 125 µs (AVB class A) tick: 6, 12 or 24.
- `Timebase` — 32 bytes, trivially copyable: `reference_ns`, `domain_ns`, `rate_offset`, `epoch`, `running`, `locked` (the fit locked to its source: a consumer that reads offsets against the timebase waits for it), `restarts`.
  - `to_domain(t_phc)` / `from_domain(t_d)` — exact within a nanosecond over a day either side of the anchor.
  - `identity()` — domain time is PTP time, not running: the map before a first lock.
- `ClockSample` — one pair: `reference_ns` (PTP), `count` (frames since the epoch), `rate_hz`, `epoch`.
- `TimebaseEstimatorParams` — a preset per source kind; `avb_stream()`, `rtcp_sender_reports()`, `crf()`, `crf_follower()`, `phc_pairs()`; `follower(params)` makes any of them a media clock follower (`follow_phase`); `absolute` makes domain time the source's own; `window_span_ns` bounds the window in PTP time as well as in pairs.
- `TimebaseEstimator` — `feed(sample)` per pair, `update(now_ns)` per pass (true: publish `timebase()`), `status()`;
  `free_run(now_ns)` stops a follower following (another clock source selected); `retune(now_ns, params)` leaves its source as `free_run()` does and gives it the new source's preset, its timebase continuous.
- `TimebaseEstimatorStatus` — `locked`, `holdover`, `reference_present`, `rate_offset_ppm`, `residual_ns`, `last_step_ns`, `steps`, `outliers`, `pairs`.

## Quick example

```cpp
#include "padl/mediaclock/mediaclock_ptp_clock.hpp"

using padl::mediaclock::PtpMediaClock;

auto place(std::uint64_t ptp_now_ns, std::uint32_t rtp_ts, std::uint32_t offset) -> std::uint64_t
{
    auto const clock = PtpMediaClock::make(48000);
    if (!clock) {
        return 0;
    }
    std::uint64_t const now = clock->index_at(ptp_now_ns);
    return PtpMediaClock::index_of_rtp(rtp_ts, offset, now);  // the packet's first sample
}
```

A foreign domain: the fit on the control thread, the tick reading the published map.

```cpp
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "padl/mediaclock/mediaclock_timebase.hpp"

#include <span>

using namespace padl::mediaclock;

statusbar::itc::SeqlockValue<Timebase> published{Timebase::identity()};
TimebaseEstimator fit{TimebaseEstimatorParams::avb_stream()};

auto on_pass(std::span<ClockSample const> pairs, std::int64_t ptp_now_ns) -> void  // control thread
{
    for (auto const& pair : pairs) {
        fit.feed(pair);
    }
    if (fit.update(ptp_now_ns)) {
        published.store(fit.timebase());
    }
}

auto domain_index(std::int64_t ptp_now_ns, PtpMediaClock clock) -> std::uint64_t  // tick
{
    Timebase const tb = published.load();
    return clock.index_at(static_cast<std::uint64_t>(tb.to_domain(ptp_now_ns)));
}
```

## Headers

- `padl/mediaclock/mediaclock.hpp` — the module header: the two below.
- `padl/mediaclock/mediaclock_ptp_clock.hpp` — `PtpMediaClock`.
- `padl/mediaclock/mediaclock_timebase.hpp` — `Timebase`, `ClockSample`, `TimebaseEstimatorParams`, `TimebaseEstimator`.

## Dependencies

- **Statusbar modules:** none.
- **System / external:** `<cstdint>`, `<optional>`, `<array>`, `<cmath>`.
- Publishing a `Timebase` across threads uses `core`'s `itc::SeqlockValue`, which the module does not itself depend on.

## Notes & caveats

- The arithmetic is exact and uses no 128-bit types: a time is split into whole seconds
  and nanoseconds and only the sub-second part is scaled, so the largest intermediate is
  `1e9 * fs` (below 2^48 at 192 kHz).
- Only the 48 kHz family is supported (`fs` a multiple of 24 kHz), which keeps every
  125 µs tick a whole number of samples. Check a rate read from an SDP with
  `supports()` or `make()`; do not assume it.
- `unwrap()` is unambiguous within ±2^31 samples of the reference, about 12 hours at
  48 kHz. A timestamp naming an index before the epoch unwraps to 0: near the epoch (a
  grandmaster on the 1970 timescale) a crafted timestamp cannot give an index near 2^64.
- Subtract the stream's direct offset before unwrapping (`index_of_rtp()` does).
- `TimebaseEstimator` runs on a control thread: `update()` refits the whole window (2048 pairs,
  a few microseconds) once per pass in which pairs arrived. It never allocates; the
  window is a fixed array of `MAX_WINDOW_PAIRS`, so the object is about 33 KB.
- The reader side is one seqlock load and one `to_domain()` per tick; a load retries only
  across a publish, at most one per reactor pass.
- Presets (`TimebaseEstimatorParams`), starting values to be tuned against real sources:

  | Preset | Pairs/s | Window | Lock after | Step | Reference timeout | Absolute |
  |---|---|---|---|---|---|---|
  | `avb_stream()` | 1000 | 2048 pairs (2 s) | 256 pairs spanning 250 ms | 3 residuals over 20 µs | 100 ms | no |
  | `rtcp_sender_reports()` | 0.2 to 100 | 15 s (16 to 2048 pairs) | 4 spanning 2.5 s | 2 over 20 µs | 3 mean intervals, 1 to 20 s | no |
  | `crf()` | 500 | 1024 (2 s) | 128 spanning 250 ms | 3 over 20 µs | 100 ms | no |
  | `phc_pairs()` | 16 | 64 (4 s) | 16 spanning 900 ms | 3 over 2 µs | 500 ms | yes |

  All lock while the RMS residual is under 2 µs (`phc_pairs()`: 1 µs, half its step
  threshold, which keeps every residual in the window) and |r| under 500 ppm, and hold over for
  5 s after the last good fit. `crf()` assumes Milan's 48 kHz CRF with `timestamp_interval`
  96; `phc_pairs()` accepts PHC-to-PHC cross-timestamps with `count` the followed PTP time in
  ns at `rate_hz` 1e9.
- `window_span_ns` drops a pair older than the newest by more than the span, but never below
  `MIN_SPAN_PAIRS` (16) or `lock_pairs` pairs, so one preset fits a sender at any report rate:
  `rtcp_sender_reports()` holds 16 reports at one a second or slower and 1500 at IPMX's 100 a second
  (VSF TR-10-1 Section 8.10.1), which predicts the timebase within about 2σ/√N of the reports' noise σ.
  Feed every report; do not thin them. With `timeout_intervals` set the reference is lost after
  that many of the window's mean intervals (within `reference_timeout_ns` and
  `reference_timeout_max_ns`; the ceiling under two pairs): `rtcp_sender_reports()` loses an IPMX
  sender after 1 s and follows RFC 3550's randomised 5 s interval (Section 6.3.1) without a loss.
  `retune()` forgets the old source's window, reference time and epoch.
- A residual over the step threshold is held; fewer than `step_pairs` in a row, or held pairs
  spanning less than `step_span_ns`, are dropped as outliers when the residuals return; enough of
  both are a step and restart the window from the last `MAX_STEP_PAIRS` of them.
  `rtcp_sender_reports()` asks 2 spanning 2 s: a 20 ms hiccup in an IPMX sender's reports is two
  outliers, not a restart. A new
  `epoch` or `rate_hz` restarts it without counting a step. Either way the domain runs on
  its last timebase (holdover) until the new window locks.
- Residuals are checked once a fit spans `lock_pairs / 8` pairs (at least 3); an outlier
  among the very first pairs makes the next ones look like a step, which restarts the
  window without being counted (only a fit of `lock_pairs` or more counts steps).
- No pair for `reference_timeout_ns` resets the window: the timebase after a silence is
  fitted from fresh pairs, under the same lock criteria.
- An `absolute` fit never joins: each lock sets the timebase to the source's own fitted time
  (the epoch's constant is zero), so its first lock, a step, a new epoch or any re-lock
  moves domain time to the source's, bumping `epoch`. A step or new epoch skips holdover:
  `update()` returns true with `running` false. A silence still holds over.
- With `keep_lock_on_step` (off by default) an `absolute` fit that confirms a step while locked
  stays running and locked: the timebase moves onto the pairs after the step at the rate in force,
  in a new epoch, the pairs before it dropped, and the rate is refitted from the pairs after it
  until the window locks again, so a step that also changes the rate is tracked, not detected
  again. `status().step_suspected` is set while pairs are held as a possible step.
  A further step before the window locks again restarts the fit, unless `keep_lock_while_settling`
  is set too: then each such step is kept the same way, in its own epoch, as is a locked window
  that stops meeting the lock while its reference is present (restarted from its newest pairs), so
  the fit follows a source that keeps moving (a PHC its servo is slewing back onto the same
  grandmaster) and stays running and locked. A new source epoch still restarts it.
- Before the first lock the map is the identity and, unless `absolute`, the first lock
  joins it, so a fresh domain's index starts near PTP's. When holdover expires `running` goes false but the
  timebase is kept, so a later lock still joins it without a jump (unless `absolute`).
- A `follow_phase` fit runs on the identity from the start and never stops: holdover has no end.
  Each lock joins as above with its constant rounded to a whole source frame (under half a frame
  of domain time moves), so the source's events fall on the domain's frame grid (within a
  nanosecond: both rounding rules). `restarts` counts each loss of the reference while locked, and
  the next lock after a loss or a source discontinuity (a step, a new epoch: a toggled `mr`, a
  rebind), so a new epoch while the source keeps coming is one restart; a lock regained on the same
  source (a residual over the threshold for a pass) is none unless its grid snap moves domain time by
  over `RESTART_NS` (1 us). So a follower's timebase restarts exactly when its time moves: a consumer
  toggles `mr` on `restarts` alone. `follow_phase` clears `absolute`.
  `free_run(now)` drops the window and, once it had locked, joins a timebase at PTP's rate at `now` in
  a new epoch: a restart. Pairs fed afterwards are followed afresh. On a fit that is no follower it
  does nothing. `retune(now, params)` leaves the source the same way and adopts the next source's
  preset (`follower(params)`, clamped) with the window dropped and the timebase continuous: one fit
  across a domain's sources. A follower's `running` is true from construction (its outputs always send), so a
  consumer that waits for a lock reads the epoch instead.
- `shift_reference(step_ns, at_ns)` carries a fit across a step of its reference timescale (a new gPTP
  grandmaster at another time) when its domain should not step: the timebase, the fit's line and the pairs
  from before the step move by `step_ns`, so domain time at the stepped time is what it was. A pair is from
  before the step when the fit places it nearer its line than a step off it, so a pair already stamped on the
  stepped timescale (held as a possible step) is not moved twice however late `at_ns` is told; without a fit,
  the stamps before `at_ns` (before `at_ns - step_ns` for a backward step) move. `Timebase::reference_shift_ns`
  sums the steps a fit was moved by, kept across its locks, so a reader that saw the step itself (and moved its
  copy of the timebase meanwhile) tells when the published one is on the stepped timescale. An `absolute` fit is
  left to its own step rule.
- A pair whose PTP time is not after the newest one is ignored: a step backwards by more
  than the pair interval loses the pairs until they pass it.

## Further reading

- RFC 7273 Section 5.2 — the `direct` media clock.
- AES67-2023 — media clock and RTP timestamp requirements.
- RFC 7273 Section 5 — `mediaclk:sender`, a media clock the sender asserts.
- RFC 3550 Section 6.4.1 — sender reports pairing an RTP timestamp with a wall-clock time.
- VSF TR-10-1 Section 8.10.1 — IPMX sender reports, one every 10 ms.
- Milan v1.2 Section 7.3 — the CRF stream.
- [`aes67`](AES67_MODULE.md) — receivers and senders that address frames by this index.
