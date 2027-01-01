// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_best_master.hpp"

#include <algorithm>

namespace padl::ptp {

namespace {

constexpr int LATE_INTERVALS = 2;  // without a second Announce, after which another may have the place

}  // namespace

auto MasterRank::from(AnnounceMessage const& announce) noexcept -> MasterRank
{
    return MasterRank{
        .priority1 = announce.priority1.get(),
        .clock_class = announce.clock_class.get(),
        .clock_accuracy = announce.clock_accuracy.get(),
        .clock_variance = announce.clock_variance.get(),
        .priority2 = announce.priority2.get(),
        .grandmaster = announce.grandmaster,
        .steps_removed = announce.steps_removed.get(),
        .sender = announce.header.source.clock,
        .sender_port = announce.header.source.port.get(),
    };
}

auto interval_ns(int8_t const log_interval, int8_t const most) noexcept -> int64_t
{
    if ((log_interval < -7) || (log_interval > most)) {
        return NS_PER_SECOND;
    }
    return (log_interval < 0) ? (NS_PER_SECOND >> -log_interval) : (NS_PER_SECOND << log_interval);
}

auto Candidate::from(AnnounceMessage const& announce, int64_t const arrival) noexcept -> Candidate
{
    return Candidate{
        .rank = MasterRank::from(announce),
        .sequence = announce.header.sequence.get(),
        .log_interval = static_cast<int8_t>(announce.header.log_interval.get()),
        .announce_count = 1,
        .announced_at = arrival,
        .is_ptp_timescale = (announce.header.flags.get() & FLAG_PTP_TIMESCALE) != 0,
    };
}

auto Candidate::is_from(PortIdentity const& port) const noexcept -> bool
{
    return (announce_count != 0) && (rank.sender == port.clock) && (rank.sender_port == port.port.get());
}

auto Candidate::is_recent(int64_t const now, int const intervals) const noexcept -> bool
{
    return (now - announced_at) < (intervals * interval_ns(log_interval));
}

auto CandidateTable::find(PortIdentity const& port) noexcept -> Candidate*
{
    auto* const found = std::ranges::find_if(candidates_, [&port](Candidate const& it) { return it.is_from(port); });
    return (found == candidates_.end()) ? nullptr : &*found;
}

auto CandidateTable::make_place(MasterRank const& rank, int64_t const now) noexcept -> Candidate*
{
    auto* const unused = std::ranges::find(candidates_, 0, &Candidate::announce_count);
    if (unused != candidates_.end()) {
        return &*unused;
    }
    auto* const late = std::ranges::find_if(
        candidates_, [now](Candidate const& it) { return (it.announce_count == 1) && (!it.is_recent(now, LATE_INTERVALS)); });
    if (late != candidates_.end()) {
        return &*late;
    }
    auto* const worst = std::ranges::max_element(candidates_, {}, &Candidate::rank);
    return (rank < worst->rank) ? &*worst : nullptr;
}

auto CandidateTable::note(AnnounceMessage const& announce, int64_t const arrival) noexcept -> Candidate const*
{
    auto heard = Candidate::from(announce, arrival);
    if (Candidate* const known = find(announce.header.source)) {
        heard.announce_count = 2;
        bool const is_repeat = known->sequence == heard.sequence;
        return is_repeat ? nullptr : &(*known = heard);
    }
    if (Candidate* const place = make_place(heard.rank, arrival)) {
        *place = heard;
    }
    return nullptr;
}

void CandidateTable::remove(PortIdentity const& port) noexcept
{
    if (Candidate* const known = find(port)) {
        *known = {};
    }
}

void CandidateTable::expire(int64_t const now) noexcept
{
    for (auto& candidate : candidates_) {
        if ((candidate.announce_count != 0) && (!candidate.is_recent(now, ANNOUNCE_WINDOW))) {
            candidate = {};
        }
    }
}

auto CandidateTable::longest_window() const noexcept -> int64_t
{
    int64_t longest = 0;
    for (auto const& candidate : candidates_) {
        if (candidate.announce_count != 0) {
            longest = std::max(longest, ANNOUNCE_WINDOW * interval_ns(candidate.log_interval));
        }
    }
    return longest;
}

auto CandidateTable::best(int64_t const now) const noexcept -> Candidate const*
{
    Candidate const* best = nullptr;
    for (auto const& candidate : candidates_) {
        // one that would be left at once is of no use
        bool const is_usable = (candidate.announce_count == 2) && candidate.is_recent(now, ANNOUNCE_TIMEOUTS);
        if (is_usable && ((best == nullptr) || (candidate.rank < best->rank))) {
            best = &candidate;
        }
    }
    return best;
}

}  // namespace padl::ptp
