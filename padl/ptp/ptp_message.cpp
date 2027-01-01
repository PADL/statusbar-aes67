// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_message.hpp"

#include <algorithm>

namespace padl::ptp {

namespace {

/// Times in int64_t nanoseconds reach 2262. This leaves room to add corrections and intervals.
constexpr uint64_t MAX_SECONDS = uint64_t{1} << 33;

template <typename Message>
[[nodiscard]] auto parse_message(std::span<uint8_t const> const packet) noexcept -> std::optional<Message>
{
    Message message{};
    statusbar::BufferDeserializerBuilder reader{packet};
    reader.parse(&message);
    if ((!reader) || (message.header.message_length.get() < Message::LENGTH)) {
        return std::nullopt;
    }
    return message;
}

[[nodiscard]] auto message_length(MessageType const type) noexcept -> uint16_t
{
    switch (type) {
        case MessageType::announce:
            return AnnounceMessage::LENGTH;
        case MessageType::delay_resp:
            return DelayRespMessage::LENGTH;
        default:
            return TimestampMessage::LENGTH;
    }
}

/// controlField, which PTP version 1 had for the type - IEEE 1588-2008 Table 23
[[nodiscard]] auto control_field(MessageType const type) noexcept -> uint8_t
{
    switch (type) {
        case MessageType::sync:
            return 0;
        case MessageType::delay_req:
            return 1;
        case MessageType::follow_up:
            return 2;
        case MessageType::delay_resp:
            return 3;
        default:
            return 5;
    }
}

}  // namespace

auto parse_header(std::span<uint8_t const> const packet) noexcept -> std::optional<MessageHeader>
{
    MessageHeader header{};
    statusbar::BufferDeserializerBuilder reader{packet};
    reader.parse(&header);
    bool const is_ptp = ((header.version.get() & 0x0f) == VERSION) && ((header.transport_and_type.get() & 0xf0) == 0);
    bool const is_whole = header.message_length.get() <= packet.size();
    return (reader && is_ptp && is_whole) ? std::optional{header} : std::nullopt;
}

auto parse_timestamp_message(std::span<uint8_t const> const packet) noexcept -> std::optional<TimestampMessage>
{
    return parse_message<TimestampMessage>(packet);
}

auto parse_delay_resp(std::span<uint8_t const> const packet) noexcept -> std::optional<DelayRespMessage>
{
    return parse_message<DelayRespMessage>(packet);
}

auto parse_announce(std::span<uint8_t const> const packet) noexcept -> std::optional<AnnounceMessage>
{
    return parse_message<AnnounceMessage>(packet);
}

auto to_nanoseconds(Timestamp const& timestamp) noexcept -> std::optional<int64_t>
{
    uint64_t const seconds = (uint64_t{timestamp.seconds_high.get()} << 32) | timestamp.seconds_low.get();
    uint32_t const nanoseconds = timestamp.nanoseconds.get();
    if ((seconds > MAX_SECONDS) || (nanoseconds >= NS_PER_SECOND)) {
        return std::nullopt;
    }
    return (static_cast<int64_t>(seconds) * NS_PER_SECOND) + nanoseconds;
}

auto to_timestamp(int64_t const nanoseconds) noexcept -> Timestamp
{
    auto const time = static_cast<uint64_t>(std::max<int64_t>(nanoseconds, 0));
    uint64_t const seconds = time / NS_PER_SECOND;
    return Timestamp{
        .seconds_high = static_cast<uint16_t>(seconds >> 32),
        .seconds_low = static_cast<uint32_t>(seconds),
        .nanoseconds = static_cast<uint32_t>(time % NS_PER_SECOND),
    };
}

auto make_header(MessageType const type, uint8_t const domain, PortIdentity const& source, uint16_t const sequence) noexcept
    -> MessageHeader
{
    return MessageHeader{
        .transport_and_type = static_cast<uint8_t>(type),
        .version = VERSION,
        .message_length = message_length(type),
        .domain = domain,
        .source = source,
        .sequence = sequence,
        .control = control_field(type),
    };
}

auto make_clock_identity(std::array<uint8_t, 6> const& mac_address) noexcept -> ClockIdentity
{
    auto const& mac = mac_address;
    return {mac[0], mac[1], mac[2], 0xff, 0xfe, mac[3], mac[4], mac[5]};
}

}  // namespace padl::ptp
