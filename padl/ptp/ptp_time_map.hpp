#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// The relation of PTP time to a local clock.

#include <algorithm>
#include <cstdint>

namespace padl::ptp {

/// PTP time as a function of a local monotonic clock. Both are in nanoseconds, whatever the local
/// clock counts in, and the caller extends a counter that wraps. Integer arithmetic only.
struct TimeMap
{
    static constexpr int RATE_BITS = 36;
    static constexpr int32_t MAX_RATE = int32_t{1} << (RATE_BITS - 9);  ///< 1953 ppm: no oscillator is so far out

    int64_t local{0};
    int64_t ptp{0};   ///< PTP time at `local`
    int32_t rate{0};  ///< the speed of PTP time by the local clock's, less one, in units of 2^-36

    /// PTP time at a local time, before `local` or after it. Exact to a few nanoseconds for a year.
    [[nodiscard]] constexpr auto at(int64_t const local_time) const noexcept -> int64_t
    {
        int64_t const elapsed = local_time - local;
        return ptp + elapsed + gained(elapsed);
    }

    /// The local time at a PTP time: the reverse of at(), to a nanosecond or two within a day.
    [[nodiscard]] constexpr auto local_at(int64_t const ptp_time) const noexcept -> int64_t
    {
        int64_t const elapsed = ptp_time - ptp;
        int64_t ours = elapsed;
        for (int i = 0; i < 4; ++i) {
            ours = elapsed - gained(ours);
        }
        return local + ours;
    }

    [[nodiscard]] constexpr auto parts_per_billion() const noexcept -> int32_t
    {
        return static_cast<int32_t>((int64_t{rate} * 1'000'000'000) >> RATE_BITS);
    }

  private:
    /// How much further PTP time goes than the local clock, in two parts as the product may need over 64 bits.
    [[nodiscard]] constexpr auto gained(int64_t const elapsed) const noexcept -> int64_t
    {
        constexpr int LOW_BITS = 20;
        constexpr int64_t MOST = int64_t{1} << 55;  // over a year
        int64_t const bounded = std::clamp(elapsed, -MOST, MOST);
        int64_t const high = ((bounded >> LOW_BITS) * rate) >> (RATE_BITS - LOW_BITS);
        int64_t const low = ((bounded & ((int64_t{1} << LOW_BITS) - 1)) * rate) >> RATE_BITS;
        return high + low;
    }
};

}  // namespace padl::ptp
