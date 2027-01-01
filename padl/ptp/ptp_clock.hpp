#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// An IEEE 1588-2008 ordinary clock with the end-to-end delay mechanism, over UDP: what AES67's media
/// profile needs. It has neither sockets nor a clock of its own, so it runs anywhere and is tested with
/// fake ones, and it steers nothing: it says what PTP time is by the caller's clock.

#include "padl/ptp/ptp_best_master.hpp"
#include "padl/ptp/ptp_estimator.hpp"
#include "padl/ptp/ptp_message.hpp"
#include "padl/ptp/ptp_time_map.hpp"
#include "statusbar/seeded_random/seeded_random.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace padl::ptp {

/// What IEEE 1588-2008 Table 8 calls LISTENING, MASTER, and both UNCALIBRATED and SLAVE.
enum class PortState : uint8_t
{
    listening,  ///< for a master; time goes on as it was
    master,
    follower,
};

struct ClockConfig
{
    ClockIdentity identity{};
    uint8_t domain{0};
    bool is_follower_only{false};  ///< never to be a master
    /// What others rank this clock by. By default few are worse: it runs free, with unknown accuracy.
    uint8_t priority1{250};
    uint8_t clock_class{248};
    uint8_t clock_accuracy{0xfe};
    uint16_t clock_variance{0xffff};
    uint8_t priority2{248};
    int64_t start_time{0};         ///< PTP time at the start, in nanoseconds, for when this is the master
    bool is_ptp_timescale{false};  ///< start_time is TAI, so say so when master; else it is arbitrary
};

/// A message to send to PRIMARY_GROUP: an event message to EVENT_PORT, another to GENERAL_PORT.
struct OutgoingMessage
{
    std::array<uint8_t, MAX_SENT_MESSAGE> data{};
    size_t size{0};
    bool is_event{false};  ///< give OrdinaryClock::sent() the time that it left

    [[nodiscard]] auto bytes() const noexcept -> std::span<uint8_t const> { return std::span{data}.first(size); }
};

/// The clock. Every `now`, `arrival` and `departure` is by one local monotonic clock, in nanoseconds. Not
/// thread-safe, and it never allocates. ptp_clock.cpp has it for both of ptp_estimator.hpp's estimators.
template <TimeEstimator Estimator>
class OrdinaryClock
{
  public:
    OrdinaryClock(ClockConfig const& config, int64_t now) noexcept;

    /// Changes the domain, or whether this may be a master, and listens again. Lock is lost only if the
    /// domain changes. Does nothing if neither does.
    void configure(uint8_t domain, bool is_follower_only, int64_t now) noexcept;
    /// The network has changed: listens again, and coasts meanwhile.
    void restart(int64_t now) noexcept;

    /// A packet that came to either port. Those that are not for this clock are ignored.
    void receive(std::span<uint8_t const> packet, int64_t arrival) noexcept;
    /// What to send now, if anything. Call this at least every few milliseconds, until it returns nullopt.
    [[nodiscard]] auto poll(int64_t now) noexcept -> std::optional<OutgoingMessage>;
    /// When the event message that poll() last returned left. If that is not known, do not call this.
    void sent(int64_t departure) noexcept;

    /// PTP time, or nullopt if there is none to go by: that of a master that has been locked to, which goes on
    /// after the master has gone, or this clock's own once it has settled as the master.
    [[nodiscard]] auto time(int64_t now) const noexcept -> std::optional<TimeMap>;
    [[nodiscard]] auto state() const noexcept -> PortState { return state_; }
    [[nodiscard]] auto domain() const noexcept -> uint8_t { return config_.domain; }
    /// The identity of the clock that time comes from, or this one's own if it follows none.
    [[nodiscard]] auto grandmaster() const noexcept -> ClockIdentity const& { return master_.rank.grandmaster; }
    /// The port that is followed, or this one's own.
    [[nodiscard]] auto master() const noexcept -> MasterRank const& { return master_.rank; }
    /// The delay from the master, one way, in nanoseconds: the last master's until this one's is measured.
    [[nodiscard]] auto path_delay() const noexcept -> int64_t { return estimator_.path_delay(); }
    /// For diagnosis: how far ahead the master was when it was last compared, in nanoseconds.
    [[nodiscard]] auto last_error() const noexcept -> int64_t { return estimator_.last_error(); }
    /// For diagnosis: when the last Sync arrived, or when this state began if none has since.
    [[nodiscard]] auto last_sync() const noexcept -> int64_t { return last_sync_; }

  private:
    /// A Sync and the time it was sent, which for a two-step master is in a Follow_Up.
    struct PendingSync
    {
        uint16_t sequence{0};
        bool has_arrival{false};
        bool has_origin{false};
        int64_t arrival{0};  ///< of the Sync, or until then of its Follow_Up
        int64_t origin{0};   ///< with the corrections of both

        /// Whether this is of the Sync that a message which came then is of, and not an earlier one's.
        [[nodiscard]] auto is_of(uint16_t other, int64_t when) const noexcept -> bool;
        /// Adds a Sync or its Follow_Up. True if that completes it; a repeat of either changes nothing.
        auto add(TimestampMessage const& message, int64_t when) noexcept -> bool;
    };
    struct DelayRequest
    {
        uint16_t sequence{0};
        PortIdentity source{};
        uint64_t correction{0};
        int64_t arrival{0};
    };

    [[nodiscard]] auto is_settled(int64_t now) const noexcept -> bool;
    [[nodiscard]] auto next_request_delay() noexcept -> int64_t;
    [[nodiscard]] auto own_rank() const noexcept -> MasterRank;
    [[nodiscard]] auto own_port() const noexcept -> PortIdentity;
    [[nodiscard]] auto is_from_master(MessageHeader const& header) const noexcept -> bool;
    void set_state(PortState state, int64_t now) noexcept;
    void follow_self(PortState state, int64_t now) noexcept;
    void follow(Candidate const& candidate, int64_t now) noexcept;

    void receive_announce(AnnounceMessage const& announce, int64_t arrival) noexcept;
    void note_other(AnnounceMessage const& announce, bool is_usable, int64_t arrival) noexcept;
    void refresh_master(AnnounceMessage const& announce, int64_t arrival) noexcept;
    void receive_sync(TimestampMessage const& message, int64_t arrival) noexcept;
    void receive_delay_req(MessageHeader const& header, int64_t arrival) noexcept;
    void receive_delay_resp(DelayRespMessage const& message) noexcept;

    void poll_listening(int64_t now) noexcept;
    [[nodiscard]] auto poll_follower(int64_t now) noexcept -> std::optional<OutgoingMessage>;
    [[nodiscard]] auto poll_master(int64_t now) noexcept -> std::optional<OutgoingMessage>;
    void lose_time() noexcept;
    void leave_lost_master(int64_t now) noexcept;
    [[nodiscard]] auto make_sync() noexcept -> OutgoingMessage;
    [[nodiscard]] auto make_follow_up(int64_t departure) noexcept -> OutgoingMessage;
    [[nodiscard]] auto make_delay_req() noexcept -> OutgoingMessage;
    [[nodiscard]] auto make_delay_resp(DelayRequest const& request) noexcept -> OutgoingMessage;
    [[nodiscard]] auto make_announce() noexcept -> OutgoingMessage;

    ClockConfig config_;
    Estimator estimator_;
    PortState state_{PortState::listening};
    int64_t state_since_{0};
    bool has_own_time_{false};      ///< settled as the master, and not replaced by another's since
    bool is_ptp_timescale_{false};  ///< of the time

    Candidate master_{};  ///< the one followed, or this clock's own rank
    CandidateTable candidates_;

    std::array<PendingSync, Estimator::PENDING_SYNCS> pending_{};
    int64_t last_sync_{0};

    std::optional<MessageType> awaiting_departure_;
    std::optional<int64_t> requested_at_;  ///< of a Delay_Req that is not answered
    int64_t request_interval_{NS_PER_SECOND};
    std::optional<int64_t> sync_departure_;   ///< of a Sync whose Follow_Up is to be sent
    std::array<DelayRequest, 8> requests_{};  ///< to answer
    size_t request_count_{0};

    int64_t next_announce_{0};
    int64_t next_sync_{0};
    int64_t next_request_{0};
    uint16_t announce_sequence_{0};
    uint16_t sync_sequence_{0};
    uint16_t request_sequence_{0};
    statusbar::SeededRandom random_;
};

extern template class OrdinaryClock<AveragingEstimator>;
extern template class OrdinaryClock<EarliestEstimator>;

}  // namespace padl::ptp
