// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Two UdpTransports on two veth pairs receiving the same group: a datagram arriving on one
/// interface reaches only that interface's RTP and RTCP ports. Two XdpTransports on one pair: a
/// tagged stream is received through the tagged group rule, a membership on an up VLAN link
/// beside; a priority-tagged one is not received. A UdpTransport: an offer is received from its sender
/// alone; a group sender's datagram comes back to its own host only when asked. Needs root (or a
/// user and network namespace, but for AF_XDP); skips without it.

#include "padl/aes67/aes67_receiver.hpp"
#include "padl/aes67/aes67_udp_transport.hpp"
#include "padl/aes67/aes67_xdp_transport.hpp"
#include "padl/rtp/rtp_frame.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/net/net_socket.hpp"
#include "statusbar/test/test.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

using namespace statusbar;
using namespace padl::aes67;
using statusbar::ip::IPv4Address;

namespace {

/// Queue `payload` on `port`, copied in through send_rendered().
auto copy_send(SendPort& port, padl::rtp::RtpHeader const& header, std::span<uint8_t const> const payload) -> bool
{
    return port.send_rendered(header, payload.size(), [payload](std::span<uint8_t> const out) noexcept {
        std::ranges::copy(payload, out.begin());
        return true;
    });
}

/// A veth pair, its first end addressed (and its second, given `far_address`), both up; removed on destruction.
class VethPair
{
  public:
    VethPair(std::string near, std::string const& far, std::string const& address, std::string const& far_address = {})
        : near_{std::move(near)}
    {
        (void)std::system(std::format("ip link del {} 2>/dev/null", near_).c_str());
        ok_ = std::system(std::format(
                              "ip link add {0} type veth peer name {1} && ip addr add {2} dev {0} && ip link set {0} up && "
                              "ip link set {1} up",
                              near_,
                              far,
                              address)
                              .c_str()) == 0;
        if (ok_ && (!far_address.empty())) {
            ok_ = std::system(std::format("ip addr add {} dev {}", far_address, far).c_str()) == 0;
        }
    }
    ~VethPair() { (void)std::system(std::format("ip link del {} 2>/dev/null", near_).c_str()); }
    VethPair(VethPair const&) = delete;
    auto operator=(VethPair const&) -> VethPair& = delete;
    VethPair(VethPair&&) = delete;
    auto operator=(VethPair&&) -> VethPair& = delete;

    [[nodiscard]] auto ok() const noexcept -> bool { return ok_; }

  private:
    std::string near_;
    bool ok_{false};
};

/// Send one UDP datagram to `group`:`port` from `source` as a raw frame on `interface`, tagged with `vlan` if given;
/// to `mac` if given, else the group's MAC.
auto inject(
    std::string const& interface,
    IPv4Address const& source,
    IPv4Address const& group,
    uint16_t const port,
    std::optional<ieee::VlanTag> const vlan = std::nullopt,
    std::optional<ieee::Eui48> const mac = std::nullopt) -> bool
{
    net::FileDescriptor const fd{::socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP))};
    padl::rtp::FrameAddressing const addressing{
        .destination_mac = mac.value_or(padl::rtp::multicast_mac(group)),
        .source_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x02},
        .vlan = vlan,
        .source_address = source,
        .destination_address = group,
        .source_port = port,
        .destination_port = port,
    };
    padl::rtp::RtpHeader header{};
    header.init(97, 1, 2, 3);
    std::array<uint8_t, 12> const payload{};
    std::array<uint8_t, 128> frame{};
    auto const length = padl::rtp::serialize_rtp_frame(addressing, header, payload, frame);
    sockaddr_ll address{};
    address.sll_family = AF_PACKET;
    address.sll_protocol = htons(ETH_P_IP);
    address.sll_ifindex = static_cast<int>(::if_nametoindex(interface.c_str()));
    address.sll_halen = ETH_ALEN;
    return (fd.get() >= 0) && length &&
        (::sendto(fd.get(), frame.data(), *length, 0, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) ==
         static_cast<ssize_t>(*length));
}

/// The datagrams `port` holds after 20 ms.
template <typename Port>
auto received(Port& port) -> size_t
{
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    std::array<Datagram, 8> batch{};
    size_t total = 0;
    for (size_t n = port.receive(batch); n > 0; n = port.receive(batch)) {
        total += n;
    }
    return total;
}

/// One packet sent by `sender` on `sending` and the datagrams `receiving`'s `port` receives within 50 ticks of 1 ms.
auto sent_and_received(XdpTransport& sending, SendPort& sender, XdpTransport& receiving, ReceivePort& port) -> size_t
{
    receiving.begin_tick();  // installs the rules
    receiving.end_tick();
    sending.begin_tick();
    padl::rtp::RtpHeader header{};
    header.init(97, 1, 2, 3);
    std::array<uint8_t, 288> const payload{};
    EXPECT_TRUE(copy_send(sender, header, payload));
    sending.end_tick();
    std::array<Datagram, 8> batch{};
    size_t total = 0;
    for (int tick = 0; (tick < 50) && (total == 0); ++tick) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        receiving.begin_tick();
        total += port.receive(batch);
        receiving.end_tick();
    }
    return total;
}

/// `interface`'s MAC address (SIOCGIFHWADDR, which a network namespace answers and sysfs may not).
auto mac_for(std::string const& interface) -> std::optional<ieee::Eui48>
{
    ifreq request{};
    if (!net::ifreq_ioctl(interface, SIOCGIFHWADDR, request)) {
        return std::nullopt;
    }
    ieee::Eui48 mac{};
    std::ranges::copy(net::hwaddr_bytes(request), mac.value.begin());
    return mac;
}

/// A packet socket bound to `interface`, reading every frame on it; invalid when it cannot be opened.
auto capture_on(std::string const& interface) -> net::FileDescriptor
{
    net::FileDescriptor fd{::socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, htons(ETH_P_ALL))};
    sockaddr_ll address{};
    address.sll_family = AF_PACKET;
    address.sll_protocol = htons(ETH_P_ALL);
    address.sll_ifindex = static_cast<int>(::if_nametoindex(interface.c_str()));
    bool const bound = (fd.get() >= 0) && (address.sll_ifindex != 0) &&
        (::bind(fd.get(), reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
    return bound ? std::move(fd) : net::FileDescriptor{};
}

/// The RTP frames to `destination` `capture` holds after 20 ms.
auto captured(net::FileDescriptor const& capture, Endpoint const& destination) -> size_t
{
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    std::array<uint8_t, 2048> frame{};
    size_t total = 0;
    for (ssize_t n = ::recv(capture.get(), frame.data(), frame.size(), 0); n > 0;
         n = ::recv(capture.get(), frame.data(), frame.size(), 0)) {
        auto const parsed = padl::rtp::parse_rtp_frame(std::span<uint8_t const>{frame}.first(static_cast<size_t>(n)));
        total += parsed && (parsed->addressing.destination_address == destination.address) &&
                (parsed->addressing.destination_port == destination.port)
            ? 1
            : 0;
    }
    return total;
}

}  // namespace

TEST(aes67_veth, a_tagged_stream_is_received_through_the_tagged_group_rule)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67xveth0", "a67xveth1", "10.233.0.1/24", "10.233.0.2/24"};
    if (!pair.ok()) {
        std::println("  skipped: cannot create a veth pair");
        return;
    }
    XdpTransportOptions const options{.bind_mode = net::XdpBindMode::copy, .attach_mode = net::XdpAttachMode::generic};
    auto sending = XdpTransport::open("a67xveth0", options);
    auto receiving = XdpTransport::open("a67xveth1", options);
    if ((!sending) || (!receiving)) {
        std::println("  skipped: AF_XDP unavailable");
        return;
    }
    Endpoint const stream{.address = IPv4Address{239, 69, 233, 1}, .port = 45210};
    auto port = (*receiving)->open_receive(stream);
    auto sender = (*sending)->open_send({.destination = stream, .vlan = ieee::make_vlan_tag(2, false, 3)});
    EXPECT_TRUE(port && sender);
    if ((!port) || (!sender)) {
        return;
    }
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{0});  // the untagged rule only
    (*receiving)->set_receive_vid(2);
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{1});
    EXPECT_TRUE((*sender)->set_vlan(std::nullopt));
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{1});
    EXPECT_TRUE((*receiving)->rules_status().has_value());
    port->reset();
    sender->reset();
}

// The group joined on the receiving end's VLAN link too, up (as an SRP listener reports it): the socket
// still receives the tagged stream, the XDP program redirecting it before the VLAN link sees it
TEST(aes67_veth, a_group_joined_on_an_up_vlan_link_leaves_the_tagged_stream_to_the_socket)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67yveth0", "a67yveth1", "10.234.0.1/24", "10.234.0.2/24"};
    bool const vlan =
        pair.ok() && (std::system("ip link add link a67yveth1 name a67yveth1.2 type vlan id 2 && ip link set a67yveth1.2 up") == 0);
    XdpTransportOptions const options{.bind_mode = net::XdpBindMode::copy, .attach_mode = net::XdpAttachMode::generic};
    auto sending = XdpTransport::open("a67yveth0", options);
    auto receiving = XdpTransport::open("a67yveth1", options);
    if ((!vlan) || (!sending) || (!receiving)) {
        std::println("  skipped: no veth pair with a VLAN link, or AF_XDP unavailable");
        return;
    }
    Endpoint const stream{.address = IPv4Address{239, 69, 234, 1}, .port = 45210};
    auto const membership = net::open_group_membership(stream.address, ::if_nametoindex("a67yveth1.2"));
    auto port = (*receiving)->open_receive(stream);
    auto sender = (*sending)->open_send({.destination = stream, .vlan = ieee::make_vlan_tag(2, false, 3)});
    EXPECT_TRUE(membership && port && sender);
    if ((!membership) || (!port) || (!sender)) {
        return;
    }
    (*receiving)->set_receive_vid(2);
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{1});
    port->reset();
    sender->reset();
}

// A priority-tagged stream (VID 0): the program cannot see its group in the window and passes it, and nothing
// reads the port's group socket, so only the untagged stream arrives; another VID's stays out as well.
TEST(aes67_veth, a_priority_tagged_stream_is_not_received_over_xdp)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67zveth0", "a67zveth1", "10.235.0.1/24", "10.235.0.2/24"};
    XdpTransportOptions const options{.bind_mode = net::XdpBindMode::copy, .attach_mode = net::XdpAttachMode::generic};
    auto sending = XdpTransport::open("a67zveth0", options);
    auto receiving = XdpTransport::open("a67zveth1", options);
    if ((!pair.ok()) || (!sending) || (!receiving)) {
        std::println("  skipped: no veth pair, or AF_XDP unavailable");
        return;
    }
    Endpoint const stream{.address = IPv4Address{239, 69, 235, 1}, .port = 45220};
    auto port = (*receiving)->open_receive(stream);
    auto sender = (*sending)->open_send({.destination = stream});
    EXPECT_TRUE(port && sender);
    if ((!port) || (!sender)) {
        return;
    }
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{1});
    EXPECT_TRUE((*sender)->set_vlan(ieee::make_vlan_tag(0, false, 5)));
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{0});
    EXPECT_TRUE((*sender)->set_vlan(ieee::make_vlan_tag(7, false, 5)));
    EXPECT_EQ(sent_and_received(**sending, **sender, **receiving, **port), size_t{0});
    port->reset();
    sender->reset();
}

TEST(aes67_veth, a_group_joined_on_two_interfaces_is_received_only_where_it_arrives)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const first{"a67veth0", "a67veth1", "10.232.0.1/24"};
    VethPair const second{"a67veth2", "a67veth3", "10.232.1.1/24"};
    if ((!first.ok()) || (!second.ok())) {
        std::println("  skipped: cannot create veth pairs");
        return;
    }
    auto first_transport = UdpTransport::open("a67veth0");
    auto second_transport = UdpTransport::open("a67veth2");
    EXPECT_TRUE(first_transport.has_value() && second_transport.has_value());
    if ((!first_transport) || (!second_transport)) {
        return;
    }
    // Each names its own veth's MAC (ts-refclk:localmac, VSF TR-10-1 Section 10.4).
    auto const first_mac = (*first_transport)->local_mac();
    EXPECT_TRUE(first_mac.has_value() && (first_mac != (*second_transport)->local_mac()));
    IPv4Address const group{239, 69, 232, 1};
    Endpoint const rtp{.address = group, .port = 45200};
    RtcpOptions const rtcp{.destination = {.address = group, .port = 45201}};
    auto first_rtp = (*first_transport)->open_receive(rtp);
    auto second_rtp = (*second_transport)->open_receive(rtp);
    auto first_rtcp = (*first_transport)->open_rtcp(rtcp);
    auto second_rtcp = (*second_transport)->open_rtcp(rtcp);
    EXPECT_TRUE(first_rtp && second_rtp && first_rtcp && second_rtcp);
    if ((!first_rtp) || (!second_rtp) || (!first_rtcp) || (!second_rtcp)) {
        return;
    }

    EXPECT_TRUE(inject("a67veth1", IPv4Address{10, 232, 0, 2}, group, rtp.port));
    EXPECT_TRUE(inject("a67veth1", IPv4Address{10, 232, 0, 2}, group, rtcp.destination.port));
    EXPECT_EQ(received(**first_rtp), size_t{1});
    EXPECT_EQ(received(**second_rtp), size_t{0});
    EXPECT_EQ(received(**first_rtcp), size_t{1});
    EXPECT_EQ(received(**second_rtcp), size_t{0});

    EXPECT_TRUE(inject("a67veth3", IPv4Address{10, 232, 1, 2}, group, rtp.port));
    EXPECT_TRUE(inject("a67veth3", IPv4Address{10, 232, 1, 2}, group, rtcp.destination.port));
    EXPECT_EQ(received(**first_rtp), size_t{0});
    EXPECT_EQ(received(**second_rtp), size_t{1});
    EXPECT_EQ(received(**first_rtcp), size_t{0});
    EXPECT_EQ(received(**second_rtcp), size_t{1});
    EXPECT_EQ((*first_rtcp)->dropped() + (*second_rtcp)->dropped(), uint64_t{0});
}

// A group sender's datagram leaves by its interface and reaches this host's receiver on that interface only when
// its transport loops sends back (UdpTransportOptions::multicast_loop).
TEST(aes67_veth, a_group_sender_reaches_this_host_only_when_looped)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67lveth0", "a67lveth1", "10.239.0.1/24"};
    auto const capture = pair.ok() ? capture_on("a67lveth1") : net::FileDescriptor{};
    if (!capture.valid()) {
        std::println("  skipped: cannot create a veth pair");
        return;
    }
    auto quiet = UdpTransport::open("a67lveth0");
    auto looped = UdpTransport::open("a67lveth0", {.multicast_loop = true});
    EXPECT_TRUE(quiet && looped);
    if ((!quiet) || (!looped)) {
        return;
    }
    Endpoint const rtp{.address = IPv4Address{239, 69, 239, 1}, .port = 45260};
    auto port = (*quiet)->open_receive(rtp);
    auto quiet_sender = (*quiet)->open_send({.destination = rtp});
    auto looped_sender = (*looped)->open_send({.destination = rtp});
    EXPECT_TRUE(port && quiet_sender && looped_sender);
    if ((!port) || (!quiet_sender) || (!looped_sender)) {
        return;
    }
    padl::rtp::RtpHeader header{};
    header.init(97, 1, 2, 3);
    std::array<uint8_t, 12> const payload{};
    EXPECT_TRUE(copy_send(**quiet_sender, header, payload) && ((*quiet_sender)->flush() == 0));
    EXPECT_EQ(captured(capture, rtp), size_t{1});
    EXPECT_EQ(received(**port), size_t{0});
    EXPECT_TRUE(copy_send(**looped_sender, header, payload) && ((*looped_sender)->flush() == 0));
    EXPECT_EQ(captured(capture, rtp), size_t{1});
    EXPECT_EQ(received(**port), size_t{1});
}

// Over UdpTransport the kernel reads a priority-tagged frame (VID 0) as untagged (IEEE 802.1Q) and the group's
// socket receives it; another VID's never reaches it.
TEST(aes67_veth, a_priority_tagged_datagram_reaches_the_group_socket)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67wveth0", "a67wveth1", "10.236.0.1/24"};
    if (!pair.ok()) {
        std::println("  skipped: cannot create a veth pair");
        return;
    }
    auto transport = UdpTransport::open("a67wveth0");
    EXPECT_TRUE(transport.has_value());
    if (!transport) {
        return;
    }
    Endpoint const rtp{.address = IPv4Address{239, 69, 236, 1}, .port = 45230};
    auto port = (*transport)->open_receive(rtp);
    EXPECT_TRUE(port.has_value());
    if (!port) {
        return;
    }
    EXPECT_TRUE(inject("a67wveth1", IPv4Address{10, 236, 0, 2}, rtp.address, rtp.port, ieee::make_vlan_tag(0, false, 5)));
    EXPECT_EQ(received(**port), size_t{1});
    EXPECT_TRUE(inject("a67wveth1", IPv4Address{10, 236, 0, 2}, rtp.address, rtp.port, ieee::make_vlan_tag(7, false, 5)));
    EXPECT_EQ(received(**port), size_t{0});
}

// An offer (AES67-2023 Clause 8.5.2) arriving on the wire at the interface's MAC and address reaches the receiver's
// kernel socket, from its sender alone. Runs unprivileged in a user and network namespace too.
TEST(aes67_veth, an_offer_is_received_at_the_interface_from_its_sender_alone)
{
    if (::geteuid() != 0) {
        std::println("  skipped: needs root to create veth pairs");
        return;
    }
    VethPair const pair{"a67oveth1", "a67oveth0", "10.238.0.2/24"};
    auto transport = pair.ok() ? UdpTransport::open("a67oveth1") : StatusValue<std::unique_ptr<UdpTransport>>{nullptr};
    auto const mac = mac_for("a67oveth1");
    if ((!transport) || (!*transport) || (!mac)) {
        std::println("  skipped: cannot create a veth pair");
        return;
    }
    IPv4Address const sender{10, 238, 0, 9};
    padl::sdp::Session offer{.origin_address = "10.238.0.9", .connection = padl::sdp::Connection{.address = sender}};
    offer.media.push_back(
        {.port = 45250,
         .payload_type = 97,
         .encoding = padl::sdp::Encoding::l24,
         .channels = 2,
         .media_clock = padl::sdp::MediaClock::direct(0)});
    Receiver receiver{{.encoding = padl::sdp::Encoding::l24, .channels = 2}, {}, **transport};
    EXPECT_TRUE(receiver.configure(offer).has_value());
    EXPECT_TRUE(inject("a67oveth0", IPv4Address{10, 238, 0, 8}, IPv4Address{10, 238, 0, 2}, 45250, std::nullopt, mac));
    EXPECT_TRUE(inject("a67oveth0", sender, IPv4Address{10, 238, 0, 2}, 45250, std::nullopt, mac));
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    receiver.drain(0);
    EXPECT_EQ(receiver.counters().drops.source, uint64_t{1});
    EXPECT_EQ(receiver.counters().packets, uint64_t{1});
}

TEST_MAIN(padl_aes67, aes67_veth_test)
