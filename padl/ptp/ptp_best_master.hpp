#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// The masters that announce themselves, and which is the best: IEEE 1588-2008 Clause 9.3, for an
/// ordinary clock.

#include "padl/ptp/ptp_message.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>

namespace padl::ptp {

/// What a master is ranked by. The members are in the order that they are compared in, and less is
/// better - IEEE 1588-2008 Clause 9.3.4. Of two paths to one grandmaster, the shorter is better.
struct MasterRank
{
    uint8_t priority1{0};
    uint8_t clock_class{0};
    uint8_t clock_accuracy{0};
    uint16_t clock_variance{0};
    uint8_t priority2{0};
    ClockIdentity grandmaster{};
    uint16_t steps_removed{0};
    ClockIdentity sender{};
    uint16_t sender_port{0};

    [[nodiscard]] static auto from(AnnounceMessage const& announce) noexcept -> MasterRank;

    auto operator<=>(MasterRank const&) const noexcept = default;
};

inline constexpr int8_t MAX_ANNOUNCE_LOG_INTERVAL = 4;  ///< 16 s - IEEE 1588-2008 Clause J.3.2

/// A logMessageInterval in nanoseconds, or a second if it is out of reason.
[[nodiscard]] auto interval_ns(int8_t log_interval, int8_t most = MAX_ANNOUNCE_LOG_INTERVAL) noexcept -> int64_t;

inline constexpr int ANNOUNCE_TIMEOUTS = 3;  ///< announceReceiptTimeout, in Announce intervals
inline constexpr int ANNOUNCE_WINDOW = 4;    ///< FOREIGN_MASTER_TIME_WINDOW - IEEE 1588-2008 Clause 9.3.2.4.4

/// A master, as its last Announce described it.
struct Candidate
{
    MasterRank rank{};
    uint16_t sequence{0};
    uint8_t announce_count{0};  ///< zero if unused, two once it has qualified
    bool is_ptp_timescale{false};
    int64_t announced_at{0};
    int64_t interval{NS_PER_SECOND};  ///< between its Announces

    /// As one Announce of it has it.
    [[nodiscard]] static auto from(AnnounceMessage const& announce, int64_t arrival) noexcept -> Candidate;
    [[nodiscard]] auto is_from(PortIdentity const& port) const noexcept -> bool;
    /// Whether it has announced within so many of its intervals.
    [[nodiscard]] auto is_recent(int64_t now, int intervals) const noexcept -> bool;
};

/// The candidates. Each has a place of its own and the best are kept, except that one which is late with
/// its second Announce gives way to any other. Pointers are valid until the next non-const call.
class CandidateTable
{
  public:
    static constexpr size_t CAPACITY = 5;  ///< the fewest that IEEE 1588-2008 Clause 9.3.2.4.5 allows

    /// Notes an Announce. Returns its sender if it has qualified, with a second within the window; a
    /// repeat of the last, or a master too bad to have a place, is ignored.
    [[nodiscard]] auto note(AnnounceMessage const& announce, int64_t arrival) noexcept -> Candidate const*;
    void remove(PortIdentity const& port) noexcept;
    void clear() noexcept { candidates_ = {}; }

    /// Forgets those whose window is over.
    void expire(int64_t now) noexcept;
    /// The longest window of those there are, in nanoseconds, or zero if there are none.
    [[nodiscard]] auto longest_window() const noexcept -> int64_t;
    /// The best that has qualified and is still announcing, or nullptr.
    [[nodiscard]] auto best(int64_t now) const noexcept -> Candidate const*;

  private:
    [[nodiscard]] auto find(PortIdentity const& port) noexcept -> Candidate*;
    /// An unused place, or that of one which is late, or of the worst if `rank` is better, or nullptr.
    [[nodiscard]] auto make_place(MasterRank const& rank, int64_t now) noexcept -> Candidate*;

    std::array<Candidate, CAPACITY> candidates_{};
};

}  // namespace padl::ptp
