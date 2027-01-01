// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// libFuzzer harness for SapDirectory::handle_packet (parse_sap_packet, sdp::parse, updates, deletions, eviction and
/// expiry) and, on what parses, origin_line(), read_origin_line() and sdp::to_string(). None may crash; the
/// directory stays bounded, and no entry was first seen after it was last seen.

#include "padl/sap/sap_packet.hpp"
#include "padl/sap/sap_receiver.hpp"
#include "padl/sdp/sdp_session.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace statusbar;

namespace {

/// Each input 400 ms after the last: re-announcements, deletions and timeouts all happen.
constexpr int64_t STEP_NS = 400'000'000;

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(uint8_t const* data, size_t size)
{
    static padl::sap::SapDirectory directory{padl::sap::SapDirectory::DEFAULT_TIMEOUT_NS};
    static int64_t now_ns = 0;
    now_ns += STEP_NS;
    std::span<uint8_t const> const input{data, size};
    auto const message = padl::sap::parse_sap_packet(input);
    bool const forged = (size % 7) == 0;  // now and then from another host than its origin field names
    (void)directory.handle_packet(input, message && (!forged) ? message->origin : statusbar::ip::IPv4Address{10, 0, 0, 9}, now_ns);
    if (message) {
        (void)padl::sap::origin_line(message->sdp);
        (void)padl::sap::read_origin_line(message->sdp);
        if (auto const session = padl::sdp::parse(message->sdp)) {
            (void)padl::sdp::to_string(*session);
        }
    }
    if (((now_ns / STEP_NS) % 1000) == 0) {
        (void)directory.expire(now_ns);
    }
    if (directory.entries().size() > padl::sap::SapDirectory::MAX_SESSIONS) {
        std::abort();
    }
    for (auto const& entry : directory.entries()) {
        if ((entry.first_seen_ns > entry.last_seen_ns) || (entry.last_seen_ns > now_ns)) {
            std::abort();  // first seen, then seen again, never later than now
        }
    }
    return 0;
}
