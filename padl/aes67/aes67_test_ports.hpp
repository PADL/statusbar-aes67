#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Test support: UDP ports the kernel picks, for the tests that bind real sockets, so that concurrent processes
/// (ctest -j, other suites, the host's own ephemeral sockets) never hold a test's port.

#include "statusbar/ip/ip_ipv4_address.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/net/net_socket.hpp"

#include <cstdint>

#include <netinet/in.h>
#include <sys/socket.h>

namespace padl::aes67 {

/// Whether `fd` could bind `port` on every local address: no socket on any address holds it.
inline auto bind_any_address(int const fd, uint16_t const port) -> bool
{
    sockaddr_in const any = statusbar::net::ipv4_sockaddr_in(statusbar::ip::IPv4Address{}, port);
    return ::bind(fd, statusbar::net::sockaddr_cast(any), sizeof(any)) == 0;
}

/// The port `fd` is bound to, or 0 when it cannot be read.
inline auto bound_port(int const fd) -> uint16_t
{
    sockaddr_in bound{};
    socklen_t length = sizeof(bound);
    if (::getsockname(fd, statusbar::net::sockaddr_cast(bound), &length) != 0) {
        return 0;
    }
    return statusbar::net::ipv4_endpoint(bound).port;
}

/// One pick of free_port_pair(): the even port of the kernel's ephemeral pick and the one above it, or 0.
inline auto pick_port_pair() -> uint16_t
{
    auto first = statusbar::net::make_udp_socket();
    auto second = statusbar::net::make_udp_socket();
    bool const opened = first && second;
    uint16_t const picked = (opened && bind_any_address(first->get(), 0)) ? bound_port(first->get()) : 0;
    auto const even = static_cast<uint16_t>(picked & ~1U);
    auto const other = static_cast<uint16_t>(picked == even ? even + 1 : even);
    return ((picked != 0) && bind_any_address(second->get(), other)) ? even : 0;
}

/// An even UDP port free on every local address, with its RTCP port above it (RFC 3550 Section 11), picked by the
/// kernel; 0 when 16 picks found none. Free when returned only: bind it at once.
inline auto free_port_pair() -> uint16_t
{
    for (int pick = 0; pick < 16; ++pick) {
        if (uint16_t const port = pick_port_pair(); port != 0) {
            return port;
        }
    }
    return 0;
}

}  // namespace padl::aes67
