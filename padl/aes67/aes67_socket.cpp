// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/aes67/aes67_socket.hpp"

#include "padl/aes67/aes67_error.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/net/net_socket.hpp"

#include <ifaddrs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace padl::aes67 {

/// A kernel UDP socket at one RTCP endpoint: each datagram it reads is queued for every port on it, whose receive()
/// returns its own queue. Control thread only.
class RtcpSockets::Socket
{
  public:
    /// Datagrams one drain() reads at most, so a flood cannot hold the reactor, and one port's queue holds.
    static constexpr size_t BATCH = 8;
    /// The largest datagram kept (an Ethernet MTU's worth).
    static constexpr size_t MAX_DATAGRAM = 1500;

    /// One port's datagrams not yet received.
    class Inbox
    {
      public:
        [[nodiscard]] auto full() const noexcept -> bool { return count_ == held_.size(); }
        /// `payload` from `source` queued; the queue must not be full().
        void push(std::span<uint8_t const> const payload, Endpoint const& source) noexcept
        {
            auto& slot = held_[(head_ + count_) % held_.size()];
            std::ranges::copy(payload, slot.bytes.begin());
            slot.length = payload.size();
            slot.source = source;
            ++count_;
        }
        /// Up to `out.size()` queued datagrams, each valid until release().
        auto read(std::span<Datagram> const out) noexcept -> size_t
        {
            returned_ = std::min(out.size(), count_);
            for (size_t i = 0; i < returned_; ++i) {
                auto const& slot = held_[(head_ + i) % held_.size()];
                out[i] = {.payload = std::span<uint8_t const>{slot.bytes}.first(slot.length), .source = slot.source};
            }
            return returned_;
        }
        /// The datagrams the last read() returned are done with.
        void release() noexcept
        {
            head_ = (head_ + returned_) % held_.size();
            count_ -= returned_;
            returned_ = 0;
        }
        void count_refused() noexcept { refused_.fetch_add(1, std::memory_order_relaxed); }
        /// Datagrams refused while this port drained (too long, or not for this endpoint); any thread.
        [[nodiscard]] auto refused() const noexcept -> uint64_t { return refused_.load(std::memory_order_relaxed); }

      private:
        struct Held
        {
            std::array<uint8_t, MAX_DATAGRAM> bytes{};
            size_t length{0};
            Endpoint source;
        };
        std::array<Held, BATCH> held_{};
        size_t head_{0};
        size_t count_{0};
        size_t returned_{0};
        std::atomic<uint64_t> refused_{0};
    };

    Socket(statusbar::net::FileDescriptor fd, statusbar::ip::IPv4Address const& local, unsigned int const interface_index) noexcept
        : fd_{std::move(fd)}
        , local_{local}
        , interface_index_{interface_index}
    {}

    [[nodiscard]] auto fd() const noexcept -> int { return fd_.get(); }
    /// `inbox`, which must stay until detach(), queues every datagram read from now on.
    void attach(Inbox& inbox) { inboxes_.push_back(&inbox); }
    void detach(Inbox const& inbox) noexcept { std::erase(inboxes_, &inbox); }

    /// Reads up to BATCH datagrams into every inbox, stopping while one is full (the rest stay queued in the kernel, the
    /// socket readable); a refused one is counted to `reader`, the port draining.
    void drain(Inbox& reader) noexcept
    {
        for (size_t reads = 0; reads < BATCH; ++reads) {
            sockaddr_in source{};
            auto const read = read_one(source);
            if (!read) {
                return;
            }
            if (!read->accepted) {
                reader.count_refused();
                continue;
            }
            if (!deliver(std::span{buffer_}.first(read->length), statusbar::net::ipv4_endpoint(source))) {
                return;
            }
        }
    }

    /// `payload` from `source` queued in every inbox; whether all still have room.
    auto deliver(std::span<uint8_t const> const payload, Endpoint const& source) noexcept -> bool
    {
        for (auto* const inbox : inboxes_) {
            inbox->push(payload, source);
        }
        return std::ranges::none_of(inboxes_, &Inbox::full);
    }

    [[nodiscard]] auto send_datagram(sockaddr_in const& destination, std::span<uint8_t const> const packet) const noexcept
        -> statusbar::Status
    {
        ssize_t const sent = ::sendto(
            fd_.get(), packet.data(), packet.size(), MSG_DONTWAIT, statusbar::net::sockaddr_cast(destination), sizeof(destination));
        if (sent < 0) {
            return statusbar::failure(statusbar::net::errno_code());
        }
        return statusbar::success();
    }

  private:
    /// A datagram read: its length, and whether it was whole and for this socket.
    struct Read
    {
        size_t length{0};
        bool accepted{false};
    };

    /// Reads one datagram into buffer_, its source into `source`; nullopt when none is waiting.
    [[nodiscard]] auto read_one(sockaddr_in& source) noexcept -> std::optional<Read>
    {
        iovec iov{.iov_base = buffer_.data(), .iov_len = buffer_.size()};
        alignas(cmsghdr) std::array<uint8_t, PKTINFO_SPACE> control{};
        msghdr header{
            .msg_name = &source,
            .msg_namelen = sizeof(source),
            .msg_iov = &iov,
            .msg_iovlen = 1,
            .msg_control = control.data(),
            .msg_controllen = control.size(),
            .msg_flags = 0,
        };
        ssize_t const got = ::recvmsg(fd_.get(), &header, MSG_DONTWAIT);
        if (got < 0) {
            return std::nullopt;
        }
        return Read{
            .length = static_cast<size_t>(got),
            .accepted = ((header.msg_flags & MSG_TRUNC) == 0) && statusbar::net::destined_for(header, local_, interface_index_),
        };
    }

    statusbar::net::FileDescriptor fd_;
    statusbar::ip::IPv4Address local_;  ///< the bound address: the group, or this host's
    unsigned int interface_index_;      ///< the group's interface, or 0 for a unicast socket
    std::array<uint8_t, MAX_DATAGRAM> buffer_{};
    std::vector<Inbox*> inboxes_;
};

namespace {

using RtcpSocket = RtcpSockets::Socket;

/// One session's port on an RtcpSocket, which it may share: it sends to its own destination and receives every
/// datagram the socket reads. Shared, its queue may hold datagrams another port read while the socket polls idle: a
/// session sharing one reads them at its next on_ready().
class UdpRtcpPort final : public RtcpPort
{
  public:
    UdpRtcpPort(std::shared_ptr<RtcpSocket> socket, Endpoint const& destination)
        : socket_{std::move(socket)}
        , destination_{statusbar::net::ipv4_sockaddr_in(destination.address, destination.port)}
    {
        socket_->attach(inbox_);
    }
    UdpRtcpPort(UdpRtcpPort const&) = delete;
    auto operator=(UdpRtcpPort const&) -> UdpRtcpPort& = delete;
    UdpRtcpPort(UdpRtcpPort&&) = delete;
    auto operator=(UdpRtcpPort&&) -> UdpRtcpPort& = delete;
    ~UdpRtcpPort() override { socket_->detach(inbox_); }

    [[nodiscard]] auto fd() const noexcept -> int override { return socket_->fd(); }

    auto receive(std::span<Datagram> const out) noexcept -> size_t override
    {
        inbox_.release();
        socket_->drain(inbox_);
        return inbox_.read(out);
    }

    auto send(std::span<uint8_t const> const packet) noexcept -> statusbar::Status override
    {
        return socket_->send_datagram(destination_, packet);
    }

    [[nodiscard]] auto dropped() const noexcept -> uint64_t override { return inbox_.refused(); }

  private:
    std::shared_ptr<RtcpSocket> socket_;
    sockaddr_in destination_;
    RtcpSocket::Inbox inbox_;
};

/// Every IPv4 address of the interface `name` in `list`, and whether it is a loopback interface.
[[nodiscard]] auto find_ipv4(ifaddrs const* const list, std::string_view const name)
    -> std::pair<std::vector<statusbar::ip::IPv4Address>, bool>
{
    std::pair<std::vector<statusbar::ip::IPv4Address>, bool> found{};
    for (ifaddrs const* entry = list; entry != nullptr; entry = entry->ifa_next) {
        bool const ipv4 = (entry->ifa_addr != nullptr) && (entry->ifa_addr->sa_family == AF_INET);
        if ((!ipv4) || (name != entry->ifa_name)) {
            continue;
        }
        sockaddr_in address{};
        std::memcpy(&address, entry->ifa_addr, sizeof(address));
        found.first.push_back(statusbar::net::ipv4_endpoint(address).address);
        found.second = (entry->ifa_flags & IFF_LOOPBACK) != 0;
    }
    return found;
}

/// The interface's IPv4 addresses and loopback flag; fails interface_not_found when it has none.
[[nodiscard]] auto interface_addresses(std::string_view const name)
    -> statusbar::StatusValue<std::pair<std::vector<statusbar::ip::IPv4Address>, bool>>
{
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return statusbar::failure(statusbar::net::errno_code());
    }
    auto found = find_ipv4(list, name);
    ::freeifaddrs(list);
    if (found.first.empty()) {
        return statusbar::failure(Aes67Error::interface_not_found);
    }
    return found;
}

/// The interface's hardware address (net::read_interface_mac()), unless it has none or it is all zeros (loopback's).
[[nodiscard]] auto interface_mac(std::string_view const name) noexcept -> std::optional<statusbar::ieee::Eui48>
{
    auto const mac = statusbar::net::read_interface_mac(name);
    return mac && (*mac != statusbar::ieee::Eui48{}) ? mac : std::nullopt;
}

/// The options a receive socket needs: shared when asked, IP_PKTINFO, and for a group only its own traffic.
[[nodiscard]] auto set_receive_options(int const fd, bool const shared, bool const multicast) noexcept -> statusbar::Status
{
    if (shared) {
        if (auto set = statusbar::net::set_reuse_addr(fd); !set) {
            return statusbar::failure(set.error());
        }
    }
    if (auto set = statusbar::net::set_receive_pktinfo(fd); !set) {
        return set;
    }
    return multicast ? statusbar::net::set_multicast_all(fd, false) : statusbar::success();
}

/// Binds `fd` to `local`.
[[nodiscard]] auto bind_to(int const fd, Endpoint const& local) noexcept -> statusbar::Status
{
    sockaddr_in const address = statusbar::net::ipv4_sockaddr_in(local.address, local.port);
    if (::bind(fd, statusbar::net::sockaddr_cast(address), sizeof(address)) != 0) {
        return statusbar::failure(statusbar::net::errno_code());
    }
    return statusbar::success();
}

/// Where an RTCP port binds: a group's own endpoint, else the local one with this host's address and
/// the destination's port filling what is unset.
[[nodiscard]] auto rtcp_local_endpoint(InterfaceInfo const& interface, RtcpOptions const& options) noexcept -> Endpoint
{
    if (options.destination.address.is_multicast()) {
        return options.destination;
    }
    return Endpoint{
        .address = options.local.address == statusbar::ip::IPv4Address{} ? interface.address : options.local.address,
        .port = options.local.port == 0 ? options.destination.port : options.local.port,
    };
}

/// Sends to a group leave from `interface`'s address, the one the SDP's origin and source-filter name (IP_MULTICAST_IF
/// with ip_mreqn, ip(7)). Without it a socket bound to the group gets the route's source, another interface's when this
/// one's addresses are all link scope.
[[nodiscard]] auto set_multicast_source(int const fd, InterfaceInfo const& interface) noexcept -> statusbar::Status
{
#if defined(__linux__)
    ip_mreqn request{};
    request.imr_address = statusbar::net::ipv4_sockaddr_in(interface.address).sin_addr;
    request.imr_ifindex = static_cast<int>(interface.index);
    if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &request, sizeof(request)) != 0) {
        return statusbar::failure(statusbar::net::errno_code());
    }
#else
    (void)fd;
    (void)interface;
#endif
    return statusbar::success();
}

/// A send socket's route: to a group out of `interface` from its address with `ttl`, looped back to this host when
/// `loop`; to a unicast destination by IP_UNICAST_IF with `ttl`, and from the interface's address when `bind_source`.
[[nodiscard]] auto route_send(
    int const fd,
    InterfaceInfo const& interface,
    bool const multicast,
    uint8_t const ttl,
    bool const bind_source,
    bool const loop) noexcept -> statusbar::Status
{
    if (multicast) {
        auto const routed = statusbar::net::set_multicast_send(fd, interface.index, ttl, loop);
        return routed ? set_multicast_source(fd, interface) : routed;
    }
    if (auto routed = statusbar::net::set_unicast_send(fd, AF_INET, interface.index, ttl); !routed) {
        return routed;
    }
    return bind_source ? bind_to(fd, {.address = interface.address, .port = 0}) : statusbar::success();
}

/// A send socket's route (route_send()) and marking, `dscp`; a unicast socket then gets priority 0, so its DSCP never
/// puts it in an SR class's queue (AES67-2023 Annex C.1.2).
[[nodiscard]] auto prepare_send(
    int const fd,
    InterfaceInfo const& interface,
    statusbar::ip::IPv4Address const& destination,
    uint8_t const ttl,
    uint8_t const dscp,
    bool const bind_source,
    bool const loop) noexcept -> statusbar::Status
{
    bool const multicast = destination.is_multicast();
    if (auto routed = route_send(fd, interface, multicast, ttl, bind_source, loop); !routed) {
        return routed;
    }
    if (auto set = statusbar::net::set_dscp(fd, AF_INET, dscp); !set) {
        return set;
    }
    return multicast ? statusbar::success() : statusbar::net::set_priority(fd, 0);
}

/// Join `group` on `interface` (for `source` alone when given, RFC 4607 Section 4.1); nothing for a unicast address.
[[nodiscard]] auto join_receive_group(
    int const fd,
    InterfaceInfo const& interface,
    statusbar::ip::IPv4Address const& group,
    std::optional<statusbar::ip::IPv4Address> const& source) noexcept -> statusbar::Status
{
    if (!group.is_multicast()) {
        return statusbar::success();
    }
    return source ? statusbar::net::join_source_group(fd, group, *source, interface.index)
                  : statusbar::net::join_group(fd, group, interface.index);
}

}  // namespace

namespace {

/// A group's send socket bound to the group and its port: it sends from the destination's port and the route's
/// address, sharing the port with the host's receivers of the group but receiving nothing (it joins no group and,
/// IP_MULTICAST_ALL off, has none another socket joined).
[[nodiscard]] auto bind_group_source(int const fd, Endpoint const& destination) noexcept -> statusbar::Status
{
    if (auto set = statusbar::net::set_reuse_addr(fd); !set) {
        return set;
    }
    if (auto set = statusbar::net::set_multicast_all(fd, false); !set) {
        return set;
    }
    return bind_to(fd, destination);
}

}  // namespace

auto open_send_socket(InterfaceInfo const& interface, SendOptions const& options, bool const loop)
    -> statusbar::StatusValue<statusbar::net::FileDescriptor>
{
    auto fd = statusbar::net::make_udp_socket();
    if (!fd) {
        return statusbar::failure(fd.error());
    }
    if (auto set = prepare_send(fd->get(), interface, options.destination.address, options.ttl, options.dscp, true, loop); !set) {
        return statusbar::failure(set.error());
    }
    if (options.destination.address.is_multicast()) {
        if (auto bound = bind_group_source(fd->get(), options.destination); !bound) {
            return statusbar::failure(bound.error());
        }
    }
    return std::move(*fd);
}

auto is_local(InterfaceInfo const& interface, statusbar::ip::IPv4Address const& address) noexcept -> bool
{
    return std::ranges::contains(interface.addresses, address) || (interface.loopback && (address.octet(0) == 127));
}

auto find_interface(std::string_view const name) -> statusbar::StatusValue<InterfaceInfo>
{
    std::string interface_name{name};
    auto const index = statusbar::net::interface_index(name);
    if (!index) {
        return statusbar::failure(Aes67Error::interface_not_found);
    }
    auto addresses = interface_addresses(interface_name);
    if (!addresses) {
        return statusbar::forward_failure(addresses);
    }
    return InterfaceInfo{
        .name = std::move(interface_name),
        .index = static_cast<unsigned int>(*index),
        .address = addresses->first.front(),
        .addresses = std::move(addresses->first),
        .loopback = addresses->second,
        .mac = interface_mac(name)};
}

auto open_receive_socket(
    InterfaceInfo const& interface,
    Endpoint const& local,
    bool const shared,
    std::optional<statusbar::ip::IPv4Address> const& source) -> statusbar::StatusValue<statusbar::net::FileDescriptor>
{
    auto fd = statusbar::net::make_udp_socket();
    if (!fd) {
        return statusbar::failure(fd.error());
    }
    if (auto set = set_receive_options(fd->get(), shared, local.address.is_multicast()); !set) {
        return statusbar::failure(set.error());
    }
    if (auto bound = bind_to(fd->get(), local); !bound) {
        return statusbar::failure(bound.error());
    }
    if (auto joined = join_receive_group(fd->get(), interface, local.address, source); !joined) {
        return statusbar::failure(joined.error());
    }
    return std::move(*fd);
}

namespace {

/// The socket at `local`, an RTCP endpoint of `options`: groups share their port (another RTCP session, an RTP receiver
/// of another stream); a unicast address and port is this socket's alone, so a second bind fails with address_in_use.
[[nodiscard]] auto open_rtcp_endpoint(InterfaceInfo const& interface, RtcpOptions const& options, Endpoint const& local)
    -> statusbar::StatusValue<std::shared_ptr<RtcpSocket>>
{
    bool const multicast = options.destination.address.is_multicast();
    auto fd = open_receive_socket(interface, local, multicast, multicast ? options.source : std::nullopt);
    if (!fd) {
        return statusbar::failure(fd.error());
    }
    // Out by the interface as its stream's socket (already bound to local), marked as it; a group's
    // reports loop back, so the host's other sessions on the group see them.
    if (auto set = prepare_send(fd->get(), interface, options.destination.address, options.ttl, options.dscp, false, true); !set) {
        return statusbar::failure(set.error());
    }
    return std::make_shared<RtcpSocket>(std::move(*fd), local.address, multicast ? interface.index : 0U);
}

}  // namespace

auto open_rtcp_socket(InterfaceInfo const& interface, RtcpOptions const& options)
    -> statusbar::StatusValue<std::unique_ptr<RtcpPort>>
{
    auto socket = open_rtcp_endpoint(interface, options, rtcp_local_endpoint(interface, options));
    if (!socket) {
        return statusbar::failure(socket.error());
    }
    return std::make_unique<UdpRtcpPort>(std::move(*socket), options.destination);
}

auto RtcpSockets::open(InterfaceInfo const& interface, RtcpOptions const& options)
    -> statusbar::StatusValue<std::unique_ptr<RtcpPort>>
{
    // The kernel gives every socket on a group each datagram: a group's port has its own.
    auto socket = options.destination.address.is_multicast()
        ? open_rtcp_endpoint(interface, options, rtcp_local_endpoint(interface, options))
        : shared_socket(interface, options);
    if (!socket) {
        return statusbar::failure(socket.error());
    }
    return std::make_unique<UdpRtcpPort>(std::move(*socket), options.destination);
}

auto RtcpSockets::shared_socket(InterfaceInfo const& interface, RtcpOptions const& options)
    -> statusbar::StatusValue<std::shared_ptr<RtcpSocket>>
{
    std::erase_if(open_, [](Open const& entry) { return entry.socket.expired(); });
    Endpoint const local = rtcp_local_endpoint(interface, options);
    auto const shared = std::ranges::find(open_, local, &Open::local);
    if (shared != open_.end()) {
        if (shared->dscp != options.dscp) {
            return statusbar::failure(std::errc::address_in_use);  // one marking per socket: not this port's
        }
        return shared->socket.lock();
    }
    auto socket = open_rtcp_endpoint(interface, options, local);
    if (socket) {
        open_.push_back({.local = local, .dscp = options.dscp, .socket = *socket});
    }
    return socket;
}

}  // namespace padl::aes67
