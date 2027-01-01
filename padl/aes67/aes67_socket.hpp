#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Socket plumbing the transports share: interface lookup and the receive, send and RTCP sockets. Sockets,
/// group joins, sockaddr conversion and IP_PKTINFO are net_socket.hpp's; dotted quads are ip::parse_ipv4().

#include "padl/aes67/aes67_transport.hpp"
#include "statusbar/ip/ip_ipv4_address.hpp"
#include "statusbar/net/net_socket.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>

namespace padl::aes67 {

/// An interface's index and its IPv4 addresses, the first of them `address`.
struct InterfaceInfo
{
    std::string name;
    unsigned int index{0};
    statusbar::ip::IPv4Address address;
    std::vector<statusbar::ip::IPv4Address> addresses;
    bool loopback{false};                       ///< IFF_LOOPBACK: every 127/8 address is its own
    std::optional<statusbar::ieee::Eui48> mac;  ///< its hardware address; nullopt for none (or all zeros, as loopback's)
};

/// Whether `address` is one of `interface`'s own: among its addresses, or any 127/8 address on a loopback interface.
[[nodiscard]] auto is_local(InterfaceInfo const& interface, statusbar::ip::IPv4Address const& address) noexcept -> bool;

/// Look up an interface by name: it must exist and have an IPv4 address.
[[nodiscard]] auto find_interface(std::string_view name) -> statusbar::StatusValue<InterfaceInfo>;

/// The ancillary space recvmsg() needs for IP_PKTINFO (net::destined_for() reads it).
inline constexpr size_t PKTINFO_SPACE = CMSG_SPACE(sizeof(in_pktinfo));

/// A UDP socket bound to `local` with IP_PKTINFO on (SO_REUSEADDR when `shared`). A group is joined on `interface`,
/// for `source` alone when given (RFC 4607), with IP_MULTICAST_ALL off, so only this socket's joins reach it.
[[nodiscard]] auto open_receive_socket(
    InterfaceInfo const& interface,
    Endpoint const& local,
    bool shared,
    std::optional<statusbar::ip::IPv4Address> const& source = std::nullopt)
    -> statusbar::StatusValue<statusbar::net::FileDescriptor>;

/// A sender's unconnected UDP socket, marked with `options.dscp`: to a group out of `interface` with `options.ttl`, from
/// its address (InterfaceInfo::address, the SDP's origin) and the group's port, looped back to this host only when
/// `loop`; to a unicast destination bound to `interface` and its address (IP_UNICAST_IF), with `options.ttl`, at socket
/// priority 0, so the DSCP never maps it to an SR class's queue (AES67-2023 Annex C.1.2).
[[nodiscard]] auto open_send_socket(InterfaceInfo const& interface, SendOptions const& options, bool loop = false)
    -> statusbar::StatusValue<statusbar::net::FileDescriptor>;

/// An RTCP port on a kernel UDP socket: bound to the group (joined, for RtcpOptions::source alone when given; sent to
/// from `interface`'s address, as its stream, with `options.ttl` and loopback) or to RtcpOptions::local (by default
/// `interface`'s address; out of `interface` with RtcpOptions::ttl at socket priority 0, as a unicast stream's), marked
/// with RtcpOptions::dscp.
[[nodiscard]] auto open_rtcp_socket(InterfaceInfo const& interface, RtcpOptions const& options)
    -> statusbar::StatusValue<std::unique_ptr<RtcpPort>>;

/// One interface's unicast RTCP sockets, one per local endpoint, shared by every port opened there: RFC 3550 Section 11
/// pairs RTCP with the RTP port at each end, so this host's input from a peer's port and its output to the same port
/// of that peer report at one local endpoint. Control thread only.
class RtcpSockets
{
  public:
    /// A kernel UDP socket at one RTCP endpoint and the ports that read it (aes67_socket.cpp).
    class Socket;

    /// open_rtcp_socket(), except that a unicast port whose local endpoint is open already shares that socket: each
    /// datagram it receives reaches every port there, and it keeps the TTL of the port that opened it. A port with
    /// another DSCP fails address_in_use, as a second bind would: one socket leaves with one marking.
    [[nodiscard]] auto open(InterfaceInfo const& interface, RtcpOptions const& options)
        -> statusbar::StatusValue<std::unique_ptr<RtcpPort>>;

  private:
    /// The socket at the unicast local endpoint of `options`: the one open there (address_in_use when its DSCP is
    /// another), else a new one kept in open_.
    [[nodiscard]] auto shared_socket(InterfaceInfo const& interface, RtcpOptions const& options)
        -> statusbar::StatusValue<std::shared_ptr<Socket>>;

    /// A unicast endpoint's socket and the DSCP it leaves with (its first port's).
    struct Open
    {
        Endpoint local;
        uint8_t dscp{0};
        std::weak_ptr<Socket> socket;
    };
    std::vector<Open> open_;
};

}  // namespace padl::aes67
