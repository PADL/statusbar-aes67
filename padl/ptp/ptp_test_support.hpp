#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// A simulated network of PTP clocks, each with a local clock of its own speed, and masters that send
/// what a test asks for.

#include "padl/ptp/ptp_clock.hpp"
#include "statusbar/buffer/buffer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <random>
#include <span>
#include <vector>

namespace padl::ptp::test_support {

inline constexpr int64_t EPOCH = 1'798'761'600 * NS_PER_SECOND;  // 2027-01-01
inline constexpr double NEVER = std::numeric_limits<double>::infinity();

[[nodiscard]] inline auto identity(uint8_t const id) -> ClockIdentity
{
    return ClockIdentity::from_eui48({2, 0, 0, 0, 0, id});
}

template <typename Message>
[[nodiscard]] auto to_bytes(Message const& message) -> std::vector<uint8_t>
{
    std::vector<uint8_t> out(Message::LENGTH);
    statusbar::BufferSerializerBuilderWithBuffer writer{std::span<uint8_t>{out}};
    writer.append(message);
    return out;
}

struct Impairments
{
    double jitter_ns{0};
    double residence_ns{0};  ///< the most that a switch holds a message
    double loss{0};
    bool is_transparent{false};  ///< the switch corrects for its residence
    bool is_one_step{false};
    bool is_reordered{false};  ///< a Follow_Up arrives before its Sync
};

template <typename Clock>
struct Node
{
    double ppm;
    double link_ns;  ///< to the switch
    double start;    ///< of its local clock
    Clock clock;
    bool is_up{true};
    std::array<int, 16> sent{};

    /// The local clock, which counts tens of nanoseconds.
    [[nodiscard]] static auto local(double const start, double const ppm, double const ns) -> int64_t
    {
        return static_cast<int64_t>(start + (ns / 10 * (1 + (ppm * 1e-6)))) * 10;
    }
    [[nodiscard]] auto local(double const ns) const -> int64_t { return local(start, ppm, ns); }
};

/// Steps of a millisecond, in each of which every node is polled once.
template <typename Clock>
class Network
{
  public:
    explicit Network(Impairments const& impairments = {}, uint32_t const seed = 1)
        : impairments_{impairments}
        , random_{seed}
    {}

    auto add(double const ppm, double const link_ns, bool const is_follower_only = false, int64_t const start_time = 0)
        -> Node<Clock>&
    {
        auto const index = static_cast<uint8_t>(nodes_.size());
        double const start = 1e9 + (index * 1e8);
        ClockConfig const config{
            .identity = identity(static_cast<uint8_t>(index + 1)), .is_follower_only = is_follower_only, .start_time = start_time};
        int64_t const local = Node<Clock>::local(start, ppm, now_ns_);
        return nodes_.emplace_back(ppm, link_ns, start, Clock{config, local});
    }

    void step()
    {
        now_ns_ += 1e6;
        for (auto& node : nodes_) {
            send_from(node);
        }
        deliver_due();
    }
    void run(double const seconds)
    {
        for (double const end = now_ns_ + (seconds * 1e9); now_ns_ < end;) {
            step();
        }
    }

    [[nodiscard]] auto now_ns() const -> double { return now_ns_; }
    [[nodiscard]] auto seconds() const -> double { return now_ns_ / 1e9; }
    [[nodiscard]] auto local(Node<Clock> const& node) const -> int64_t { return node.local(now_ns_); }
    [[nodiscard]] auto is_valid(Node<Clock> const& node) const -> bool { return node.clock.time(local(node)).has_value(); }
    [[nodiscard]] auto time_map_of(Node<Clock> const& node) const -> TimeMap
    {
        return node.clock.time(local(node)).value_or(TimeMap{});
    }
    /// PTP time by a node that has it.
    [[nodiscard]] auto time_of(Node<Clock> const& node) const -> int64_t
    {
        return node.clock.time(local(node)).value_or(TimeMap{}).at(local(node));
    }

    /// How far a node is from the true time, or from so much ahead of it, in nanoseconds.
    [[nodiscard]] auto error_of(Node<Clock> const& node, double const ahead = 0) const -> double
    {
        return std::abs(static_cast<double>(time_of(node)) - (now_ns_ + ahead));
    }

    /// The most that two are apart for a while, in nanoseconds, or NEVER if either has no time.
    auto worst(Node<Clock> const& a, Node<Clock> const& b, double const seconds) -> double
    {
        double most = 0;
        for (double const end = now_ns_ + (seconds * 1e9); now_ns_ < end;) {
            step();
            if ((!is_valid(a)) || (!is_valid(b))) {
                return NEVER;
            }
            most = std::max(most, std::abs(static_cast<double>(time_of(a) - time_of(b))));
        }
        return most;
    }

    /// A packet to every node at once, as if from a host beside each.
    void deliver(std::span<uint8_t const> const packet)
    {
        for (auto& node : nodes_) {
            node.clock.receive(packet, local(node));
        }
    }

  private:
    struct Packet
    {
        double due;
        Node<Clock>* to;
        OutgoingMessage message;
    };

    [[nodiscard]] auto uniform() -> double { return std::uniform_real_distribution<double>{0, 1}(random_); }

    void send_from(Node<Clock>& node)
    {  // NOLINT(statusbar-block-statements): one message, from its clock to the wire
        auto message = node.is_up ? node.clock.poll(local(node)) : std::nullopt;
        if (!message) {
            return;
        }
        bool const is_sync = message->data[0] == static_cast<uint8_t>(MessageType::sync);
        ++node.sent[message->data[0]];
        if (message->is_event) {
            node.clock.sent(local(node));
        }
        if (is_sync && impairments_.is_one_step) {
            auto const follow_up = node.clock.poll(local(node)).value_or(OutgoingMessage{});  // of the two, make one
            message->data[6] = 0;
            std::copy_n(
                follow_up.data.begin() + MessageHeader::LENGTH, Timestamp::LENGTH, message->data.begin() + MessageHeader::LENGTH);
        }
        spread(node, *message, (is_sync && impairments_.is_reordered) ? 1.5e6 : 0);
    }

    void spread(Node<Clock> const& from, OutgoingMessage const& message, double const extra)
    {
        for (auto& to : nodes_) {
            if ((&to == &from) || (!to.is_up) || (uniform() < impairments_.loss)) {
                continue;
            }
            double const residence = impairments_.residence_ns * uniform();
            double const due = now_ns_ + from.link_ns + to.link_ns + residence + extra + (impairments_.jitter_ns * uniform());
            auto& packet = packets_.emplace_back(due, &to, message);
            if (message.is_event && impairments_.is_transparent) {
                correct(packet.message, residence);
            }
        }
    }

    static void correct(OutgoingMessage& message, double const ns)
    {
        auto const header = parse_header(message.bytes()).value_or(MessageHeader{});
        statusbar::ieee::octlet_t correction{header.correction.get() + static_cast<uint64_t>(ns * 65536)};
        std::ranges::copy(correction.span(), message.data.begin() + offsetof(MessageHeader, correction));
    }

    void deliver_due()
    {
        auto const is_later = [this](Packet const& packet) { return packet.due > now_ns_; };
        auto const due = std::ranges::stable_partition(packets_, is_later);
        std::vector<Packet> const arrived{due.begin(), due.end()};
        packets_.erase(due.begin(), due.end());
        for (auto const& packet : arrived) {
            if (packet.to->is_up) {
                packet.to->clock.receive(packet.message.bytes(), packet.to->local(packet.due));
            }
        }
    }

    Impairments impairments_;
    std::deque<Node<Clock>> nodes_;  // whose references last
    std::vector<Packet> packets_;
    std::mt19937 random_;
    double now_ns_{0};
};

/// A master with the true time, that hears nothing. Its Syncs are of one step.
struct Source
{
    uint8_t id;
    uint8_t priority;
    int8_t log_interval{0};  ///< what its Announces say
    double interval{std::exp2(log_interval)};
    double next_announce{0};
    double next_sync{0};
    uint16_t flags{0};
    uint8_t domain{0};
    uint16_t steps_removed{0};
    uint16_t announce_sequence{0};
    uint16_t sync_sequence{0};

    [[nodiscard]] auto header(MessageType const type, uint16_t const sequence) const -> MessageHeader
    {
        return make_header(type, domain, PortIdentity{.clock = identity(id), .port = 1}, sequence);
    }
    [[nodiscard]] auto announce() -> std::vector<uint8_t>
    {  // NOLINT(statusbar-block-statements): the fields of one message
        AnnounceMessage message{.header = header(MessageType::announce, announce_sequence++)};
        message.header.flags = flags;
        message.header.log_interval = static_cast<uint8_t>(log_interval);
        message.priority1 = priority;
        message.clock_class = 6;
        message.grandmaster = identity(id);
        message.steps_removed = steps_removed;
        return to_bytes(message);
    }
    [[nodiscard]] auto delay_req() const -> TimestampMessage { return {.header = header(MessageType::delay_req, 7)}; }
    [[nodiscard]] auto delay_resp(int64_t const received, PortIdentity const& requester, int8_t const log, uint16_t const sequence)
        const -> std::vector<uint8_t>
    {
        DelayRespMessage message{.header = header(MessageType::delay_resp, sequence), .receive_timestamp = to_timestamp(received)};
        message.header.log_interval = static_cast<uint8_t>(log);
        message.requester = requester;
        return to_bytes(message);
    }
    [[nodiscard]] auto two_step_sync(uint16_t const sequence) const -> std::vector<uint8_t>
    {
        TimestampMessage message{.header = header(MessageType::sync, sequence)};
        message.header.flags = FLAG_TWO_STEP;
        return to_bytes(message);
    }
    [[nodiscard]] auto follow_up(int64_t const origin, uint16_t const sequence) const -> std::vector<uint8_t>
    {
        return to_bytes(TimestampMessage{.header = header(MessageType::follow_up, sequence), .timestamp = to_timestamp(origin)});
    }
    [[nodiscard]] auto sync(double const now_ns) -> std::vector<uint8_t>
    {
        return to_bytes(TimestampMessage{
            .header = header(MessageType::sync, sync_sequence++), .timestamp = to_timestamp(static_cast<int64_t>(now_ns))});
    }
};

/// Steps the network, and has each source send what is due.
template <typename Clock>
void step(Network<Clock>& network, std::span<Source> const sources)
{
    network.step();
    for (auto& source : sources) {
        if (network.now_ns() >= (source.next_announce * 1e9)) {
            source.next_announce += source.interval;
            network.deliver(source.announce());
        }
        if (network.now_ns() >= (source.next_sync * 1e9)) {
            source.next_sync = network.seconds() + 0.125;
            network.deliver(source.sync(network.now_ns()));
        }
    }
}

template <typename Clock>
void run(Network<Clock>& network, double const seconds, std::span<Source> const sources)
{
    for (double const end = network.now_ns() + (seconds * 1e9); network.now_ns() < end;) {
        step(network, sources);
    }
}

/// The flags of the next Announce of a clock, or -1 if it sends none for a while.
template <typename Clock>
[[nodiscard]] auto flags_announced_by(Clock& clock, int64_t now) -> int
{
    for (int64_t const end = now + (30 * NS_PER_SECOND); now < end; now += 1'000'000) {
        auto const message = clock.poll(now);
        if (auto const announce = message ? parse_announce(message->bytes()) : std::nullopt) {
            return announce->header.flags.get();
        }
    }
    return -1;
}

template <typename Clock>
[[nodiscard]] auto follows(Node<Clock> const& node, Source const& source) -> bool
{
    return (node.clock.state() == PortState::follower) && (node.clock.master().sender == identity(source.id));
}

}  // namespace padl::ptp::test_support
