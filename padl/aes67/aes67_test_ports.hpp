#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Test support: UDP ports the kernel picks, for the tests that bind real sockets, so that concurrent processes
/// (ctest -j, other suites, the host's own ephemeral sockets) never hold a test's port.

#include "statusbar/ip/ip_ipv4_address.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/net/net_socket.hpp"
#include "statusbar/status/throw_or_abort.hpp"

#include <cstdint>
#include <system_error>

#include <netinet/in.h>
#include <sys/socket.h>

namespace padl::aes67 {

/// The port `fd` is bound to, host order; 0 when it is bound to none or cannot be read.
[[nodiscard]] inline auto bound_port(int const fd) noexcept -> uint16_t
{
    sockaddr_in bound{};
    socklen_t length = sizeof(bound);
    (void)::getsockname(fd, statusbar::net::sockaddr_cast(bound), &length);  // a failure leaves port 0
    return statusbar::net::ipv4_endpoint(bound).port;
}

namespace detail {

/// Binds `fd` to `port` on every local address: whether it could, no socket on any address holding the port.
[[nodiscard]] inline auto bind_to_any_address(int const fd, uint16_t const port) noexcept -> bool
{
    sockaddr_in const any = statusbar::net::ipv4_sockaddr_in(statusbar::ip::IPv4Address{}, port);
    return ::bind(fd, statusbar::net::sockaddr_cast(any), sizeof(any)) == 0;
}

/// One pick of free_port_pair(): the even port of the kernel's ephemeral pick, its partner free too, or 0.
[[nodiscard]] inline auto pick_port_pair() noexcept -> uint16_t
{
    auto first = statusbar::net::make_udp_socket();
    auto second = statusbar::net::make_udp_socket();
    bool const opened = first && second;
    uint16_t const picked = (opened && bind_to_any_address(first->get(), 0)) ? bound_port(first->get()) : 0;
    auto const partner = static_cast<uint16_t>(picked ^ 1U);
    return ((picked != 0) && bind_to_any_address(second->get(), partner)) ? static_cast<uint16_t>(picked & ~1U) : 0;
}

}  // namespace detail

/// An even UDP port free on every local address, with its RTCP port above it (RFC 3550 Section 11), picked by the
/// kernel. Free when returned only: bind it at once. Aborts the test (throw_or_abort) when 16 picks find none.
[[nodiscard]] inline auto free_port_pair() -> uint16_t
{
    for (int pick = 0; pick < 16; ++pick) {
        if (uint16_t const port = detail::pick_port_pair(); port != 0) {
            return port;
        }
    }
    statusbar::throw_or_abort(std::errc::address_in_use, "free_port_pair: no free even port and its partner");
}

}  // namespace padl::aes67
