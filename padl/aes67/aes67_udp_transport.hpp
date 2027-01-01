#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// AES67 over UDP sockets: per receiver a socket bound to its destination, drained with recvmmsg();
/// per sender an unconnected socket marked with SendOptions::dscp, its packets rendered into a
/// SEND_BATCH sendmmsg() batch; per RTCP endpoint one socket for both directions, which a unicast endpoint's sessions
/// share (RtcpSockets).

#include "padl/aes67/aes67_socket.hpp"
#include "padl/aes67/aes67_transport.hpp"

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace padl::aes67 {

/// How a UdpTransport sends.
struct UdpTransportOptions
{
    /// A sender's datagrams to a group also reach this host's receivers of it (IP_MULTICAST_LOOP); off, they leave by
    /// the interface alone. A loopback interface returns them either way.
    bool multicast_loop{false};
};

class UdpTransport final : public Transport
{
  public:
    using Options = UdpTransportOptions;
    /// Datagrams one receive() reads at most.
    static constexpr size_t RECEIVE_BATCH = 32;
    /// Packets one sender may queue before flush().
    static constexpr size_t SEND_BATCH = 16;
    /// The largest datagram kept (an Ethernet MTU's worth).
    static constexpr size_t MAX_DATAGRAM = 1500;

    /// A transport on `interface`, which must have an IPv4 address.
    [[nodiscard]] static auto open(std::string_view interface, Options const& options = {})
        -> statusbar::StatusValue<std::unique_ptr<UdpTransport>>;

    explicit UdpTransport(InterfaceInfo interface, Options const& options = {}) noexcept
        : interface_{std::move(interface)}
        , options_{options}
    {}
    /// Every receive port must be gone first (asserted).
    ~UdpTransport() override;
    UdpTransport(UdpTransport const&) = delete;
    auto operator=(UdpTransport const&) -> UdpTransport& = delete;
    UdpTransport(UdpTransport&&) = delete;
    auto operator=(UdpTransport&&) -> UdpTransport& = delete;

    [[nodiscard]] auto local_address() const noexcept -> statusbar::ip::IPv4Address override { return interface_.address; }
    [[nodiscard]] auto local_mac() const noexcept -> std::optional<statusbar::ieee::Eui48> override { return interface_.mac; }
    [[nodiscard]] auto is_local_address(statusbar::ip::IPv4Address const& address) const noexcept -> bool override
    {
        return is_local(interface_, address);
    }
    [[nodiscard]] auto open_receive(Endpoint const& destination) -> statusbar::StatusValue<std::unique_ptr<ReceivePort>> override;
    /// A group's socket joined for `source` alone: the kernel delivers nothing else to it.
    [[nodiscard]] auto open_receive_from(Endpoint const& destination, statusbar::ip::IPv4Address const& source)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>> override;
    /// A group's socket loops its sends back only with Options::multicast_loop. Fails operation_not_supported for a
    /// SendOptions::vlan: a socket cannot tag.
    [[nodiscard]] auto open_send(SendOptions const& options) -> statusbar::StatusValue<std::unique_ptr<SendPort>> override;
    /// A socket bound to the group (joined) or to RtcpOptions::local, marked
    /// with RtcpOptions::dscp; multicast loops back, so a session sees its own reports. Ports at one unicast local
    /// endpoint share its socket, each receiving every datagram (RtcpSockets::open()).
    [[nodiscard]] auto open_rtcp(RtcpOptions const& options) -> statusbar::StatusValue<std::unique_ptr<RtcpPort>> override;

    /// Truncated datagrams (malformed); the receivers check the rest, and another group's datagrams on a
    /// shared port are not refusals.
    [[nodiscard]] auto receive_refusals() const noexcept -> ReceiveRefusals override { return refusals_.load(); }
    void reset_counters() noexcept override { refusals_.reset(); }

    /// A receive port closing (its destructor, on the control thread).
    void release(Endpoint const& destination) noexcept;
    /// A receive port refused a datagram (real-time thread).
    void refused(Refusal const refusal) noexcept { refusals_.count(refusal); }

  private:
    /// Counts a new receive port, and claims a unicast destination for it.
    void retain(Endpoint const& destination);
    /// A receive port for `destination`, its group joined for `source` alone when given.
    [[nodiscard]] auto open_port(Endpoint const& destination, std::optional<statusbar::ip::IPv4Address> const& source)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>>;

    InterfaceInfo interface_;
    Options options_;
    std::vector<Endpoint> unicast_;  ///< destinations of the unicast receive ports (control thread)
    RtcpSockets rtcp_sockets_;       ///< the unicast RTCP endpoints open (control thread)
    size_t live_ports_{0};           ///< receive ports not yet destroyed (control thread)
    RefusalCounter refusals_;
};

}  // namespace padl::aes67
