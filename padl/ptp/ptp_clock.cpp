// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_clock.hpp"

#include <algorithm>
#include <utility>

namespace padl::ptp {

namespace {

constexpr uint8_t PORT_NUMBER = 1;  // an ordinary clock has only one
constexpr int8_t ANNOUNCE_LOG_INTERVAL = 0;
constexpr int8_t SYNC_LOG_INTERVAL = -3;  // AES67-2018 Annex A: the media profile's default
constexpr int64_t ANNOUNCE_INTERVAL = NS_PER_SECOND;
constexpr int64_t SYNC_INTERVAL = NS_PER_SECOND / 8;
constexpr int64_t MIN_REQUEST_INTERVAL = NS_PER_SECOND;
constexpr int64_t SETTLE_TIME = 5 * NS_PER_SECOND;     // others follow a new master once no better one appears
constexpr int64_t MAX_LISTENING = 20 * NS_PER_SECOND;  // more than the longest Announce interval
constexpr int8_t MAX_REQUEST_LOG_INTERVAL = 6;
constexpr int64_t SYNC_TIMEOUT = 10 * NS_PER_SECOND;
constexpr int64_t MAX_PENDING = NS_PER_SECOND / 2;  // between a Sync and its Follow_Up; no master restarts as soon
constexpr uint16_t MAX_STEPS_REMOVED = 255;         // IEEE 1588-2008 Clause 9.3.2.5

template <typename Message>
[[nodiscard]] auto outgoing(Message const& message) noexcept -> OutgoingMessage
{
    static_assert(Message::LENGTH <= MAX_SENT_MESSAGE);
    OutgoingMessage out{.size = Message::LENGTH, .is_event = static_cast<uint8_t>(message.header.type()) < 8};
    statusbar::BufferSerializerBuilderWithBuffer writer{std::span<uint8_t>{out.data}};
    writer.append(message);
    return out;
}

/// Whether something that is sent at intervals is due, and if so when it next is. It keeps to the interval
/// unless it is far behind.
[[nodiscard]] auto is_due(int64_t const now, int64_t& next, int64_t const interval) noexcept -> bool
{
    if (now < next) {
        return false;
    }
    next = ((now - next) < interval) ? (next + interval) : (now + interval);
    return true;
}

}  // namespace

//
// State - IEEE 1588-2008 Clause 9.2
//

template <TimeEstimator Estimator>
OrdinaryClock<Estimator>::OrdinaryClock(ClockConfig const& config, int64_t const now) noexcept
    : config_{config}
    , estimator_{TimeMap{.local = now, .ptp = config.start_time}}
{
    is_ptp_timescale_ = config.is_ptp_timescale;
    for (uint8_t const octet : config.identity.span()) {
        random_ = (random_ * 31) + octet;
    }
    follow_self(PortState::listening, now);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::is_settled(int64_t const now) const noexcept -> bool
{
    return (state_ == PortState::master) && ((now - state_since_) >= SETTLE_TIME);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::own_rank() const noexcept -> MasterRank
{
    bool const is_follower_only = config_.is_follower_only;
    return MasterRank{
        .priority1 = is_follower_only ? uint8_t{255} : config_.priority1,
        .clock_class = is_follower_only ? uint8_t{255} : config_.clock_class,
        .clock_accuracy = config_.clock_accuracy,
        .clock_variance = config_.clock_variance,
        .priority2 = config_.priority2,
        .grandmaster = config_.identity,
        .sender = config_.identity,
        .sender_port = PORT_NUMBER,
    };
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::own_port() const noexcept -> PortIdentity
{
    return PortIdentity{.clock = config_.identity, .port = PORT_NUMBER};
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::is_from_master(MessageHeader const& header) const noexcept -> bool
{
    return (state_ == PortState::follower) && master_.is_from(header.source);
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::set_state(PortState const state, int64_t const now) noexcept
// NOLINTNEXTLINE(statusbar-block-statements): one reset of what belongs to a state
{
    has_own_time_ = has_own_time_ || is_settled(now);
    state_ = state;
    state_since_ = now;
    estimator_.change_master();
    pending_ = {};
    last_sync_ = now;
    awaiting_departure_.reset();
    requested_at_.reset();
    request_interval_ = MIN_REQUEST_INTERVAL;
    sync_departure_.reset();
    request_count_ = 0;
    next_announce_ = now;
    next_sync_ = now;
    next_request_ = now;
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::follow_self(PortState const state, int64_t const now) noexcept
{
    master_ = Candidate{.rank = own_rank()};
    set_state(state, now);
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::follow(Candidate const& candidate, int64_t const now) noexcept
{
    master_ = candidate;  // which may be in the table, so it is not valid after this
    candidates_.remove(PortIdentity{.clock = master_.rank.sender, .port = master_.rank.sender_port});
    set_state(PortState::follower, now);
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::restart(int64_t const now) noexcept
{
    candidates_.clear();
    follow_self(PortState::listening, now);
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::configure(uint8_t const domain, bool const is_follower_only, int64_t const now) noexcept
{
    if ((domain == config_.domain) && (is_follower_only == config_.is_follower_only)) {
        return;
    }
    bool const is_same_domain = domain == config_.domain;
    config_.domain = domain;
    config_.is_follower_only = is_follower_only;
    restart(now);
    if (!is_same_domain) {
        lose_time();  // the time of one has nothing to do with the other's
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::lose_time() noexcept
{
    has_own_time_ = false;
    if (estimator_.is_locked()) {
        estimator_.lose_lock();
    }
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::time(int64_t const now) const noexcept -> std::optional<TimeMap>
{
    return (is_settled(now) || has_own_time_ || estimator_.is_locked()) ? std::optional{estimator_.map()} : std::nullopt;
}

//
// Receiving
//

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::receive(std::span<uint8_t const> const packet, int64_t const arrival) noexcept
{
    auto const header = parse_header(packet);
    if ((!header) || (header->domain.get() != config_.domain) || (header->source.clock == config_.identity)) {
        return;
    }
    switch (header->type()) {
        case MessageType::announce:
            if (auto const announce = parse_announce(packet)) {
                receive_announce(*announce, arrival);
            }
            break;
        case MessageType::sync:
        case MessageType::follow_up:
            if (auto const message = parse_timestamp_message(packet); message && is_from_master(*header)) {
                receive_sync(*message, arrival);
            }
            break;
        case MessageType::delay_req:
            if (parse_timestamp_message(packet)) {
                receive_delay_req(*header, arrival);
            }
            break;
        case MessageType::delay_resp:
            if (auto const message = parse_delay_resp(packet); message && is_from_master(*header)) {
                receive_delay_resp(*message);
            }
            break;
        default:
            break;
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::receive_announce(AnnounceMessage const& announce, int64_t const arrival) noexcept
{
    // one that stands by for another, or that follows this clock, is no master
    bool const is_usable = ((announce.header.flags.get() & FLAG_ALTERNATE_MASTER) == 0) &&
        (announce.grandmaster != config_.identity) && (announce.steps_removed.get() < MAX_STEPS_REMOVED);
    if (!is_from_master(announce.header)) {
        note_other(announce, is_usable, arrival);
    } else if (is_usable) {
        refresh_master(announce, arrival);
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::note_other(AnnounceMessage const& announce, bool const is_usable, int64_t const arrival) noexcept
{
    auto const rank = MasterRank::from(announce);
    bool const is_worse_than_self = (!config_.is_follower_only) && (rank > own_rank());
    if ((!is_usable) || is_worse_than_self) {
        candidates_.remove(announce.header.source);
        return;
    }
    Candidate const* const qualified = candidates_.note(announce, arrival);
    if ((qualified != nullptr) && ((state_ != PortState::follower) || (rank < master_.rank))) {
        follow(*qualified, arrival);
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::refresh_master(AnnounceMessage const& announce, int64_t const arrival) noexcept
{
    master_ = Candidate::from(announce, arrival);
    // it may now be worse than another, or than this clock
    Candidate const* const other = candidates_.best(arrival);
    if ((other != nullptr) && (other->rank < master_.rank)) {
        follow(*other, arrival);
    } else if ((!config_.is_follower_only) && (master_.rank > own_rank())) {
        follow_self(PortState::master, arrival);
    }
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::PendingSync::is_of(uint16_t const other, int64_t const when) const noexcept -> bool
{
    return (sequence == other) && ((when - arrival) < MAX_PENDING);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::PendingSync::add(TimestampMessage const& message, int64_t const when) noexcept -> bool
{  // NOLINT(statusbar-block-statements): one message's fields, checked and then stored
    bool const is_sync = message.header.type() == MessageType::sync;
    bool const gives_origin = (!is_sync) || ((message.header.flags.get() & FLAG_TWO_STEP) == 0);
    auto const time = to_nanoseconds(message.timestamp);
    if ((is_sync && has_arrival) || (gives_origin && (has_origin || (!time)))) {
        return false;
    }
    if (is_sync) {
        arrival = when;
        has_arrival = true;
    }
    if (gives_origin) {
        origin = *time;
        has_origin = true;
    }
    correction += message.header.correction_ns();  // what transparent clocks added to either
    return has_arrival && has_origin;
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::receive_sync(TimestampMessage const& message, int64_t const arrival) noexcept
{
    uint16_t const sequence = message.header.sequence.get();
    PendingSync& pending = pending_[sequence % pending_.size()];
    if (!pending.is_of(sequence, arrival)) {
        pending = PendingSync{.sequence = sequence, .arrival = arrival};
    }
    if (pending.add(message, arrival)) {
        last_sync_ = std::max(last_sync_, pending.arrival);
        if (estimator_.on_sync(pending.origin + pending.correction, pending.arrival)) {
            is_ptp_timescale_ = master_.is_ptp_timescale;
            has_own_time_ = false;
        }
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::receive_delay_req(MessageHeader const& header, int64_t const arrival) noexcept
{
    if ((state_ != PortState::master) || (request_count_ == requests_.size())) {
        return;  // one that is not answered asks again
    }
    requests_[request_count_++] = DelayRequest{
        .sequence = header.sequence.get(),
        .source = header.source,
        .correction = header.correction.get(),
        .arrival = arrival,
    };
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::receive_delay_resp(DelayRespMessage const& message) noexcept
{
    auto const received = to_nanoseconds(message.receive_timestamp);
    bool const is_answer = (message.requester == own_port()) && (message.header.sequence.get() == request_sequence_);
    if ((!received) || (!is_answer) || (!requested_at_)) {
        return;
    }
    request_interval_ = std::max(
        interval_ns(static_cast<int8_t>(message.header.log_interval.get()), MAX_REQUEST_LOG_INTERVAL), MIN_REQUEST_INTERVAL);
    if (estimator_.can_measure()) {
        estimator_.on_delay(*received - message.header.correction_ns(), *requested_at_);
    }
    requested_at_.reset();
}

//
// Sending
//

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::poll(int64_t const now) noexcept -> std::optional<OutgoingMessage>
{
    candidates_.expire(now);
    switch (state_) {
        case PortState::listening:
            poll_listening(now);
            return std::nullopt;
        case PortState::master:
            return poll_master(now);
        case PortState::follower:
            return poll_follower(now);
    }
    return std::nullopt;
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::poll_listening(int64_t const now) noexcept
{
    // the second Announce of a better master may yet come, but this does not wait for ever
    int64_t const wait = std::min((ANNOUNCE_TIMEOUTS * ANNOUNCE_INTERVAL) + candidates_.longest_window(), MAX_LISTENING);
    if ((!config_.is_follower_only) && ((now - state_since_) >= wait)) {
        follow_self(PortState::master, now);
    }
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::leave_lost_master(int64_t const now) noexcept
{
    // if there is no other, those that are left choose one that goes on with the same time
    if (Candidate const* const other = candidates_.best(now)) {
        follow(*other, now);
    } else {
        follow_self(PortState::listening, now);
    }
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::poll_follower(int64_t const now) noexcept -> std::optional<OutgoingMessage>
{
    if (!master_.is_recent(now, ANNOUNCE_TIMEOUTS)) {
        leave_lost_master(now);
        return std::nullopt;
    }
    if ((now - last_sync_) > SYNC_TIMEOUT) {
        lose_time();
    }
    if ((now < next_request_) || (!estimator_.can_measure())) {
        return std::nullopt;  // an answer that cannot be used yet would put off the next
    }
    next_request_ = now + next_request_delay();
    return make_delay_req();
}

/// At random, from nothing to twice the interval, so that followers do not ask together for long -
/// IEEE 1588-2008 Clause 9.5.11.2.
template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::next_request_delay() noexcept -> int64_t
{
    random_ = (random_ * 1'664'525) + 1'013'904'223;
    return (request_interval_ * 2 * (random_ >> 16)) >> 16;
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::poll_master(int64_t const now) noexcept -> std::optional<OutgoingMessage>
{
    if (auto const departure = std::exchange(sync_departure_, std::nullopt)) {
        return make_follow_up(*departure);
    }
    if (is_due(now, next_announce_, ANNOUNCE_INTERVAL)) {
        return make_announce();
    }
    if (is_due(now, next_sync_, SYNC_INTERVAL)) {
        return make_sync();
    }
    // last, so that many of these cannot keep the others from being sent
    return (request_count_ > 0) ? std::optional{make_delay_resp(requests_[--request_count_])} : std::nullopt;
}

template <TimeEstimator Estimator>
void OrdinaryClock<Estimator>::sent(int64_t const departure) noexcept
{
    if (awaiting_departure_ == MessageType::sync) {
        sync_departure_ = departure;
    } else if (awaiting_departure_ == MessageType::delay_req) {
        requested_at_ = departure;
    }
    awaiting_departure_.reset();
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::make_sync() noexcept -> OutgoingMessage
{
    TimestampMessage message{.header = make_header(MessageType::sync, config_.domain, own_port(), ++sync_sequence_)};
    message.header.flags = FLAG_TWO_STEP;
    message.header.log_interval = static_cast<uint8_t>(SYNC_LOG_INTERVAL);
    awaiting_departure_ = MessageType::sync;
    return outgoing(message);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::make_follow_up(int64_t const departure) noexcept -> OutgoingMessage
{
    TimestampMessage message{.header = make_header(MessageType::follow_up, config_.domain, own_port(), sync_sequence_)};
    message.header.log_interval = static_cast<uint8_t>(SYNC_LOG_INTERVAL);
    message.timestamp = to_timestamp(estimator_.map().at(departure));
    return outgoing(message);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::make_delay_req() noexcept -> OutgoingMessage
{
    TimestampMessage message{.header = make_header(MessageType::delay_req, config_.domain, own_port(), ++request_sequence_)};
    message.header.log_interval = static_cast<uint8_t>(LOG_INTERVAL_NONE);
    requested_at_.reset();
    estimator_.on_delay_request();
    awaiting_departure_ = MessageType::delay_req;
    return outgoing(message);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::make_delay_resp(DelayRequest const& request) noexcept -> OutgoingMessage
{
    DelayRespMessage message{.header = make_header(MessageType::delay_resp, config_.domain, own_port(), request.sequence)};
    message.header.correction = request.correction;  // the requester subtracts what the network added to its request
    message.receive_timestamp = to_timestamp(estimator_.map().at(request.arrival));
    message.requester = request.source;
    return outgoing(message);
}

template <TimeEstimator Estimator>
auto OrdinaryClock<Estimator>::make_announce() noexcept -> OutgoingMessage
{
    AnnounceMessage const message{
        .header =
            [this] {
                auto header = make_header(MessageType::announce, config_.domain, own_port(), ++announce_sequence_);
                header.flags = is_ptp_timescale_ ? FLAG_PTP_TIMESCALE : uint16_t{0};
                header.log_interval = static_cast<uint8_t>(ANNOUNCE_LOG_INTERVAL);
                return header;
            }(),
        .priority1 = config_.priority1,
        .clock_class = config_.clock_class,
        .clock_accuracy = config_.clock_accuracy,
        .clock_variance = config_.clock_variance,
        .priority2 = config_.priority2,
        .grandmaster = config_.identity,
        .time_source = TIME_SOURCE_INTERNAL_OSCILLATOR,
    };
    return outgoing(message);
}

template class OrdinaryClock<AveragingEstimator>;
template class OrdinaryClock<EarliestEstimator>;

}  // namespace padl::ptp
