// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/ptp/ptp_message.hpp"

#include "padl/ptp/ptp_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <vector>

using namespace padl::ptp;
using padl::ptp::test_support::to_bytes;

namespace {

// An Announce as linuxptp lays one out: domain 127, PTP timescale, class 6, two steps away
constexpr std::array<uint8_t, 64> ANNOUNCE{
    0x0b, 0x02, 0x00, 0x40, 0x7f, 0x00, 0x00, 0x08,  // type, version, length 64, domain, flags
    0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0x80, 0x00,  // correction -1.5 ns
    0x00, 0x00, 0x00, 0x00, 0x00, 0x1b, 0x21, 0xff,  // reserved, source identity
    0xfe, 0xaa, 0xbb, 0xcc, 0x00, 0x02, 0x12, 0x34,  // port 2, sequence 0x1234
    0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // control, log interval 1, origin timestamp
    0x00, 0x00, 0x00, 0x00, 0x00, 0x25, 0x00, 0x80,  // UTC offset 37, priority1 128
    0x06, 0x21, 0x4e, 0x5d, 0x7f, 0x00, 0x11, 0x22,  // class, accuracy, variance, priority2, grandmaster
    0xff, 0xfe, 0x33, 0x44, 0x55, 0x00, 0x02, 0x20,  // steps removed 2, GPS
};

}  // namespace

TEST(ptp_message, an_announce_is_read_field_by_field)
{
    auto const announce = parse_announce(ANNOUNCE);
    EXPECT_TRUE(parse_header(ANNOUNCE).has_value() && announce.has_value());
    EXPECT_TRUE(announce->header.type() == MessageType::announce);
    EXPECT_EQ(announce->header.domain.get(), 127);
    EXPECT_EQ(announce->header.correction_ns(), -2);  // rounded down
    EXPECT_EQ(announce->header.source.port.get(), 2);
    EXPECT_EQ(announce->header.sequence.get(), 0x1234);
    EXPECT_EQ(announce->priority1.get(), 128);
    EXPECT_EQ(announce->clock_variance.get(), 0x4e5d);
    EXPECT_TRUE((announce->grandmaster == ClockIdentity{0x00, 0x11, 0x22, 0xff, 0xfe, 0x33, 0x44, 0x55}));
    EXPECT_EQ(announce->steps_removed.get(), 2);
    EXPECT_TRUE(std::ranges::equal(to_bytes(*announce), ANNOUNCE));
}

TEST(ptp_message, a_message_that_is_not_ptp_version_2_over_udp_is_refused)
{
    auto const refused_with = [](size_t const at, uint8_t const value) {
        auto packet = ANNOUNCE;
        packet[at] = value;
        return !parse_header(packet).has_value();
    };
    EXPECT_FALSE(refused_with(0, 0x0b));
    EXPECT_TRUE(refused_with(0, 0x1b));  // 802.1AS
    EXPECT_TRUE(refused_with(1, 0x01));
    EXPECT_FALSE(refused_with(1, 0x12));  // minor version 1, of IEEE 1588-2019
}

TEST(ptp_message, a_message_shorter_than_its_length_or_type_is_refused)
{
    for (size_t size = 0; size < ANNOUNCE.size(); ++size) {
        EXPECT_FALSE(parse_header(std::span{ANNOUNCE}.first(size)).has_value());
    }
    auto claims_less = ANNOUNCE;
    claims_less[3] = 63;
    EXPECT_TRUE(parse_header(claims_less).has_value());
    EXPECT_FALSE(parse_announce(claims_less).has_value());
    std::vector<uint8_t> padded{ANNOUNCE.begin(), ANNOUNCE.end()};
    padded.resize(70);
    EXPECT_TRUE(parse_header(padded).has_value() && parse_announce(padded).has_value());
}

TEST(ptp_message, timestamps_convert_both_ways_within_range)
{
    for (int64_t const time :
         {int64_t{0}, int64_t{999'999'999}, int64_t{1'798'761'600'123'456'789}, (int64_t{1} << 33) * NS_PER_SECOND}) {
        EXPECT_TRUE(to_nanoseconds(to_timestamp(time)) == time);
    }
    EXPECT_TRUE(to_nanoseconds(to_timestamp(-5)) == 0);
    EXPECT_FALSE(to_nanoseconds(Timestamp{.nanoseconds = 1'000'000'000}).has_value());
    EXPECT_FALSE(to_nanoseconds(Timestamp{.seconds_high = 0xffff, .seconds_low = 0xffffffff}).has_value());
}

TEST(ptp_message, a_header_has_the_length_and_control_field_of_its_type)
{
    auto const header = make_header(MessageType::delay_resp, 3, PortIdentity{.clock = ClockIdentity{uint64_t{1}}, .port = 1}, 9);
    EXPECT_EQ(header.message_length.get(), 54);
    EXPECT_EQ(header.control.get(), 3);
    EXPECT_EQ(make_header(MessageType::announce, 0, {}, 0).message_length.get(), 64);
    EXPECT_EQ(make_header(MessageType::follow_up, 0, {}, 0).control.get(), 2);
}

TEST_MAIN(padl_ptp, ptp_message_test)
