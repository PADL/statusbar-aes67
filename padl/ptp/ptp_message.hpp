#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// The messages of PTP version 2 (IEEE 1588-2008 Clause 13) that an ordinary clock with the
/// end-to-end delay mechanism needs, and their times in nanoseconds since the PTP epoch.

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace padl::ptp {

inline constexpr uint16_t EVENT_PORT = 319;
inline constexpr uint16_t GENERAL_PORT = 320;
inline constexpr std::array<uint8_t, 4> PRIMARY_GROUP{224, 0, 1, 129};  ///< IEEE 1588-2008 Annex D.3

inline constexpr int64_t NS_PER_SECOND = 1'000'000'000;
inline constexpr uint8_t VERSION = 2;

using ClockIdentity = std::array<uint8_t, 8>;

/// messageType - IEEE 1588-2008 Table 19. Those below 8 are event messages, whose times matter.
enum class MessageType : uint8_t
{
    sync = 0x0,
    delay_req = 0x1,
    follow_up = 0x8,
    delay_resp = 0x9,
    announce = 0xb,
};

inline constexpr uint16_t FLAG_ALTERNATE_MASTER = 0x0100;  ///< IEEE 1588-2008 Table 20
inline constexpr uint16_t FLAG_TWO_STEP = 0x0200;
inline constexpr uint16_t FLAG_PTP_TIMESCALE = 0x0008;

inline constexpr uint8_t TIME_SOURCE_INTERNAL_OSCILLATOR = 0xa0;  ///< IEEE 1588-2008 Table 7
inline constexpr int8_t LOG_INTERVAL_NONE = 0x7f;                 ///< IEEE 1588-2008 Table 24

/// portIdentity - IEEE 1588-2008 Clause 5.3.5 (10 bytes)
struct PortIdentity
{
    static constexpr size_t LENGTH = 10;

    ClockIdentity clock{};
    statusbar::ieee::doublet_t port{};

    auto operator==(PortIdentity const&) const noexcept -> bool = default;
};

/// Timestamp - IEEE 1588-2008 Clause 5.3.3 (10 bytes)
struct Timestamp
{
    static constexpr size_t LENGTH = 10;

    statusbar::ieee::doublet_t seconds_high{};
    statusbar::ieee::quadlet_t seconds_low{};
    statusbar::ieee::quadlet_t nanoseconds{};
};

/// The common message header - IEEE 1588-2008 Table 18 (34 bytes)
struct MessageHeader
{
    static constexpr size_t LENGTH = 34;

    statusbar::ieee::octet_t transport_and_type{};
    statusbar::ieee::octet_t version{};
    statusbar::ieee::doublet_t message_length{};
    statusbar::ieee::octet_t domain{};
    statusbar::ieee::octet_t reserved1{};
    statusbar::ieee::doublet_t flags{};
    statusbar::ieee::octlet_t correction{};  ///< signed, in units of 2^-16 ns
    statusbar::ieee::quadlet_t reserved2{};
    PortIdentity source{};
    statusbar::ieee::doublet_t sequence{};
    statusbar::ieee::octet_t control{};
    statusbar::ieee::octet_t log_interval{};

    [[nodiscard]] constexpr auto type() const noexcept -> MessageType
    {
        return static_cast<MessageType>(transport_and_type.get() & 0x0f);
    }
    /// The correction in whole nanoseconds, rounded down.
    [[nodiscard]] constexpr auto correction_ns() const noexcept -> int64_t { return static_cast<int64_t>(correction.get()) >> 16; }
};

/// Sync, Delay_Req and Follow_Up - IEEE 1588-2008 Tables 26 and 27 (44 bytes)
struct TimestampMessage
{
    static constexpr size_t LENGTH = 44;

    MessageHeader header{};
    Timestamp timestamp{};
};

/// Delay_Resp - IEEE 1588-2008 Table 28 (54 bytes)
struct DelayRespMessage
{
    static constexpr size_t LENGTH = 54;

    MessageHeader header{};
    Timestamp receive_timestamp{};
    PortIdentity requester{};
};

/// Announce - IEEE 1588-2008 Table 25 (64 bytes)
struct AnnounceMessage
{
    static constexpr size_t LENGTH = 64;

    MessageHeader header{};
    Timestamp origin_timestamp{};
    statusbar::ieee::doublet_t current_utc_offset{};
    statusbar::ieee::octet_t reserved{};
    statusbar::ieee::octet_t priority1{};
    statusbar::ieee::octet_t clock_class{};
    statusbar::ieee::octet_t clock_accuracy{};
    statusbar::ieee::doublet_t clock_variance{};
    statusbar::ieee::octet_t priority2{};
    ClockIdentity grandmaster{};
    statusbar::ieee::doublet_t steps_removed{};
    statusbar::ieee::octet_t time_source{};
};

static_assert(sizeof(PortIdentity) == PortIdentity::LENGTH);
static_assert(sizeof(Timestamp) == Timestamp::LENGTH);
static_assert(sizeof(MessageHeader) == MessageHeader::LENGTH);
static_assert(sizeof(TimestampMessage) == TimestampMessage::LENGTH);
static_assert(sizeof(DelayRespMessage) == DelayRespMessage::LENGTH);
static_assert(sizeof(AnnounceMessage) == AnnounceMessage::LENGTH);
static_assert(alignof(AnnounceMessage) == 1);
static_assert(offsetof(MessageHeader, correction) == 8);
static_assert(offsetof(MessageHeader, source) == 20);
static_assert(offsetof(MessageHeader, log_interval) == 33);
static_assert(offsetof(DelayRespMessage, requester) == 44);
static_assert(offsetof(AnnounceMessage, priority1) == 47);
static_assert(offsetof(AnnounceMessage, grandmaster) == 53);
static_assert(offsetof(AnnounceMessage, steps_removed) == 61);

inline constexpr size_t MAX_SENT_MESSAGE = AnnounceMessage::LENGTH;  ///< the longest that a clock here sends

/// The header of a PTP version 2 message. nullopt for another version, for 802.1AS (a nonzero
/// transportSpecific), and for a packet shorter than its messageLength; padding after it is allowed.
[[nodiscard]] auto parse_header(std::span<uint8_t const> packet) noexcept -> std::optional<MessageHeader>;

/// These read the rest of a packet that parse_header() accepted; nullopt when its messageLength is too short.
[[nodiscard]] auto parse_timestamp_message(std::span<uint8_t const> packet) noexcept -> std::optional<TimestampMessage>;
[[nodiscard]] auto parse_delay_resp(std::span<uint8_t const> packet) noexcept -> std::optional<DelayRespMessage>;
[[nodiscard]] auto parse_announce(std::span<uint8_t const> packet) noexcept -> std::optional<AnnounceMessage>;

/// A timestamp in nanoseconds; nullopt when it is malformed, or later than the 23rd century.
[[nodiscard]] auto to_nanoseconds(Timestamp const& timestamp) noexcept -> std::optional<int64_t>;
/// The reverse. A time before the epoch becomes the epoch.
[[nodiscard]] auto to_timestamp(int64_t nanoseconds) noexcept -> Timestamp;

/// A header to send: its type, length, flags, domain, source and sequence, and the rest as Table 23 has it.
[[nodiscard]] auto make_header(MessageType type, uint8_t domain, PortIdentity const& source, uint16_t sequence) noexcept
    -> MessageHeader;

/// The EUI-64 clock identity of a MAC address - IEEE 1588-2008 Clause 7.5.2.2.2
[[nodiscard]] auto make_clock_identity(std::array<uint8_t, 6> const& mac_address) noexcept -> ClockIdentity;

}  // namespace padl::ptp

template <>
struct statusbar::traits::is_serializable_wire_fixed_struct<padl::ptp::MessageHeader> : std::true_type
{};
template <>
struct statusbar::traits::is_serializable_wire_fixed_struct<padl::ptp::TimestampMessage> : std::true_type
{};
template <>
struct statusbar::traits::is_serializable_wire_fixed_struct<padl::ptp::DelayRespMessage> : std::true_type
{};
template <>
struct statusbar::traits::is_serializable_wire_fixed_struct<padl::ptp::AnnounceMessage> : std::true_type
{};

namespace padl::ptp {
using statusbar::protocol::load_unchecked;
using statusbar::protocol::store_unchecked;
}  // namespace padl::ptp
