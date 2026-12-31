#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// How AES67 receivers and senders reach the network: a Transport opens a ReceivePort per receiver,
/// a SendPort per sender and an RtcpPort per RTCP session. The control thread opens and destroys
/// ports, safely while the real-time thread ticks; it brackets each tick with begin_tick() / end_tick().

#include "padl/aes67/aes67_plan.hpp"
#include "padl/rtp/rtp_frame.hpp"
#include "padl/rtp/rtp_header.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ip/ip_ipv4_address.hpp"
#include "statusbar/net/net_socket.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>

namespace padl::aes67 {

/// An IPv4 address and UDP port, host order: net::ipv4_sockaddr_in(address, port) and net::ipv4_endpoint() convert.
using Endpoint = statusbar::net::IPv4Endpoint;

/// The RTCP endpoint beside a stream's: the same address, the next port (RFC 3550 Section 11).
[[nodiscard]] constexpr auto rtcp_endpoint_for(Endpoint const& media) noexcept -> Endpoint
{
    return {.address = media.address, .port = static_cast<uint16_t>(media.port + 1)};
}

/// A received UDP payload. `payload` is valid until the next receive() on the
/// same port or the next begin_tick(), whichever is first.
struct Datagram
{
    std::span<uint8_t const> payload;
    Endpoint source;
};

/// True when `datagram` is RTCP, as on a port carrying RTP and RTCP alike: version 2 and a packet type
/// of 192 to 223, which RTP payload types never use there (RFC 5761 Section 4).
[[nodiscard]] constexpr auto is_multiplexed_rtcp(std::span<uint8_t const> const datagram) noexcept -> bool
{
    return (datagram.size() >= 2) && ((datagram[0] >> 6U) == 2) && (datagram[1] >= 192) && (datagram[1] <= 223);
}

/// Why a transport refused a received frame before any receiver saw it.
enum class Refusal : uint8_t
{
    malformed,  ///< not a whole IPv4/UDP frame (cut short, or lengths past its end), or truncated
    unmatched,  ///< no receive port or RTCP port for its destination address and port (AF_XDP)
    not_rtp,    ///< for a receive port's destination, but not an RTP packet
    port_full,  ///< a receive port already held as many datagrams as it keeps for one tick
};

/// A transport's refused frames by Refusal, since it opened.
struct ReceiveRefusals
{
    uint64_t malformed{0};
    uint64_t unmatched{0};
    uint64_t not_rtp{0};
    uint64_t port_full{0};

    auto operator==(ReceiveRefusals const&) const noexcept -> bool = default;
};

/// Counts refusals: count() on the real-time thread, load() from any thread (relaxed atomics).
class RefusalCounter
{
  public:
    void count(Refusal const refusal) noexcept { counts_[std::to_underlying(refusal)].fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] auto load() const noexcept -> ReceiveRefusals
    {
        return {
            .malformed = counts_[0].load(std::memory_order_relaxed),
            .unmatched = counts_[1].load(std::memory_order_relaxed),
            .not_rtp = counts_[2].load(std::memory_order_relaxed),
            .port_full = counts_[3].load(std::memory_order_relaxed),
        };
    }
    /// Every count to zero (relaxed; a count landing meanwhile may be lost). Any thread.
    void reset() noexcept
    {
        for (auto& count : counts_) {
            count.store(0, std::memory_order_relaxed);
        }
    }

  private:
    std::array<std::atomic<uint64_t>, 4> counts_{};
};

//
// Frame ports
//

/// Where a frame port's frames are held in its device's memory, so that another frame port of that device can read them
/// without the host: the device, its buffer there, and the clock whose sample indices address the buffer.
struct FrameLocation
{
    uint64_t device{0};
    uint32_t buffer{0};
    uint32_t clock{0};

    auto operator==(FrameLocation const&) const noexcept -> bool = default;
};

/// `count` of a send port's channels from `first_sink`, read from channels from `first_source` of the frames at
/// `source`, frame by frame at the same sample indices.
struct FrameRoute
{
    FrameLocation source;
    uint16_t first_source{0};
    uint16_t first_sink{0};
    uint16_t count{0};

    auto operator==(FrameRoute const&) const noexcept -> bool = default;
};

/// What one FrameReceive::drain() did.
struct FrameDrain
{
    uint32_t packets{0};           ///< packets whose frames it handed on
    bool accepted{false};          ///< a packet of the learnt source arrived: receive_state() moved on
    bool offset_forgotten{false};  ///< a sender-clocked plan adopted a new source (Depacketizer::admit()'s no_offset)
};

/// A receive port that admits and places the stream's packets itself, by the Depacketizer's rules and its ReceivePlan,
/// and gives frames at sample indices (ReceivePort::frames()). The draining thread calls it; nothing here may block or
/// make a system call. set_offset() is published to whatever places the packets off the real-time thread.
class FrameReceive
{
  public:
    virtual ~FrameReceive() = default;
    /// Hands `handler` (never empty) the frames placed since the last drain, by sample index (`now_index` the media
    /// clock's index at the current PTP time), and says what it did.
    [[nodiscard]] virtual auto drain(uint64_t now_index, FrameHandler const& handler) noexcept -> FrameDrain = 0;
    /// The stream's counters, as Receiver::counters() (Depacketizer::counters()).
    [[nodiscard]] virtual auto counters() const noexcept -> Counters const& = 0;
    /// Every counter to zero; the stream goes on.
    virtual void reset_counters() noexcept = 0;
    /// The latest report block inputs; valid once a source is learnt.
    [[nodiscard]] virtual auto receive_state() const noexcept -> ReceiveState = 0;
    /// Places packets by `offset` (Receiver::set_offset()) from now on, or holds them no_offset (nullopt). It replaces
    /// the plan's; a change applies once published, after the call returns.
    virtual void set_offset(std::optional<uint32_t> offset) noexcept = 0;
    /// Where the frames it places are held for another frame port of its device to read (FrameSend::gather_from()),
    /// while it places them there; none (the default) when they are not. The thread that configures its receiver.
    [[nodiscard]] virtual auto location() const -> std::optional<FrameLocation> { return std::nullopt; }
};

/// Datagrams addressed to one receiver's destination.
class ReceivePort
{
  public:
    virtual ~ReceivePort() = default;
    /// Up to `out.size()` datagrams that arrived since the last call; returns
    /// how many were written. Never blocks.
    [[nodiscard]] virtual auto receive(std::span<Datagram> out) noexcept -> size_t = 0;
    /// Why the stream cannot arrive now (the transport's filter does not accept its group), or none (the default).
    /// The draining thread; it clears when the transport accepts the group again.
    [[nodiscard]] virtual auto error() const noexcept -> std::error_code { return {}; }
    /// The port as a frame port, which the Receiver drains for frames instead of receive(); nullptr (the default): a
    /// packet port. Constant for the port's life.
    [[nodiscard]] virtual auto frames() noexcept -> FrameReceive* { return nullptr; }
};

/// What a FrameSend has sent of the run it is sending: the run it last accepted, which may lag start().
struct SendProgress
{
    uint32_t ssrc{0};         ///< the run's SendRun::ssrc; 0: none accepted yet
    uint64_t first_index{0};  ///< the run's SendRun::first_index
    uint64_t next_index{0};   ///< the first frame of the next packet it sends
    uint32_t packets{0};      ///< packets sent in the run, mod 2^32
    uint32_t lost{0};         ///< frames of its packets the port itself found missing and sent as silence, mod 2^32
};

/// A send port that packetises the stream itself, by a PacketSchedule of its SendPlan and its SendRun, from frames the
/// Sender writes at sample indices. The ticking thread calls it, so nothing may block or make a system call: start(),
/// stop() and set_send_offset() only record a change, published off that thread. Destroying the port stops its run.
class FrameSend
{
  public:
    virtual ~FrameSend() = default;
    /// How far past the newest due packet a run's first packet is placed, in frames: time for start() to apply.
    [[nodiscard]] virtual auto start_lead_frames() const noexcept -> uint32_t = 0;
    /// Sends `run` from its first packet, once that is due, on the plan's grid; the run before it must be stopped.
    virtual void start(SendRun const& run) noexcept = 0;
    /// Stops the run after the packet in hand.
    virtual void stop() noexcept = 0;
    /// The run goes on with packets due once their last frame is `frames` behind now (Sender::set_send_offset()).
    virtual void set_send_offset(uint32_t frames) noexcept = 0;
    /// Where frames [first_index, first_index + n) are written, n <= `frames`: n whole frames, fewer at the end of the
    /// port's storage (ask again from first_index + n); empty when first_index is not one it can hold now.
    [[nodiscard]] virtual auto writable(uint64_t first_index, uint32_t frames) noexcept -> std::span<uint8_t> = 0;
    /// Frames [first_index, first_index + frames) are written: the run may send them. False when refused. A packet
    /// none of whose frames were committed is one the Sender dropped (writable() had no room; Counters::dropped): the
    /// run leaves it out, its sequence number spent, as a packet port does with a packet it had no buffer for.
    [[nodiscard]] virtual auto commit(uint64_t first_index, uint32_t frames) noexcept -> bool = 0;
    /// What the run it last accepted has sent. It may still describe the run before start() until the change
    /// applies: SendProgress::ssrc and first_index say which run it is, and the Sender reads it only for its own.
    [[nodiscard]] virtual auto progress() const noexcept -> SendProgress = 0;
    /// Why the port cannot send the run and will not try again unasked (it refused or stopped it), or none (the
    /// default); the Sender reports it as Transport::send_error(). A plain read; it clears once the port sends again.
    [[nodiscard]] virtual auto error() const noexcept -> std::error_code { return {}; }
    /// Packetises `routes`' channels from the frames other ports of its device hold (FrameReceive::location()), not
    /// from the frames written to it; empty: from those again. Idempotent; the thread that configures its sender. On
    /// failure it packetises the frames written to it. Default: success for empty, operation_not_supported otherwise.
    [[nodiscard]] virtual auto gather_from(std::span<FrameRoute const> const routes) -> statusbar::Status
    {
        if (!routes.empty()) {
            return statusbar::failure(std::errc::operation_not_supported);
        }
        return statusbar::success();
    }
};

/// Writes a packet's payload in place, exactly the length asked of send_rendered(), into the TX
/// buffer; false abandons the packet. Called on the real-time thread at most once per
/// send_rendered() call: a sender pulls its frames from it.
using PayloadRenderer = statusbar::sg14::inplace_function<bool(std::span<uint8_t> payload), 64>;

/// RTP packets from one sender to its destination.
class SendPort
{
  public:
    virtual ~SendPort() = default;
    /// Queue a packet whose `payload_length`-byte payload `render` writes straight into the next TX
    /// buffer, after the headers; `render` is not called when no buffer can be reserved. True when
    /// queued; when `render` returns false or the packet is refused after it, the buffer goes unsent.
    [[nodiscard]] virtual auto send_rendered(
        rtp::RtpHeader const& header, size_t payload_length, PayloadRenderer const& render) noexcept -> bool = 0;
    /// As send_rendered(), the packet departing at @p departure_ns, the PTP time (ns) its sender sends it
    /// (0: untimed): a transport sending at launch times sends it then plus its lead; others ignore it.
    [[nodiscard]] virtual auto send_rendered_at(
        rtp::RtpHeader const& header,
        size_t const payload_length,
        PayloadRenderer const& render,
        uint64_t const departure_ns) noexcept -> bool
    {
        (void)departure_ns;
        return send_rendered(header, payload_length, render);
    }
    /// Send what send_rendered() queued. Returns the number of packets the network
    /// refused (0 on success).
    virtual auto flush() noexcept -> size_t = 0;
    /// Tag the packets queued from now on with `vlan` (PCP and VID), or none (nullopt); sequence and
    /// timestamps are the caller's and go on. One thread, not the real-time one, which never waits for it.
    /// Default: untagged only (a tag fails operation_not_supported).
    [[nodiscard]] virtual auto set_vlan(std::optional<statusbar::ieee::VlanTag> const& vlan) noexcept -> statusbar::Status
    {
        if (vlan) {
            return statusbar::failure(std::errc::operation_not_supported);
        }
        return statusbar::success();
    }
    /// The port as a frame port, which the Sender writes frames to instead of sending packets; nullptr (the default): a
    /// packet port. Constant for the port's life.
    [[nodiscard]] virtual auto frames() noexcept -> FrameSend* { return nullptr; }
    /// A packet port's packets carry `routes`' channels from the frames other ports of its device hold
    /// (FrameReceive::location()), not the payloads rendered for it; empty: those again. Each packet keeps the sequence
    /// and timing its sender gives it. Idempotent; the thread that configures its sender. On failure it sends what is
    /// rendered. Default: success for empty, operation_not_supported otherwise.
    [[nodiscard]] virtual auto gather_from(std::span<FrameRoute const> const routes) -> statusbar::Status
    {
        if (!routes.empty()) {
            return statusbar::failure(std::errc::operation_not_supported);
        }
        return statusbar::success();
    }
    /// What a packet port has sent from frames gathered elsewhere (gather_from()): the run it is of and the frames it
    /// found missing (SendProgress::lost); ssrc 0 (the default) when none. The ticking thread; a plain read.
    [[nodiscard]] virtual auto progress() const noexcept -> SendProgress { return {}; }
    /// Its sender's packets are now due once their last frame is `frames` behind now, and stay there: told when the
    /// sender opens the port (the thread that configures it), then on the ticking thread at each tick its packets settle
    /// at a new one (Sender::set_send_offset_step()), never at a step on the way. Never waits. Default: nothing.
    virtual void set_send_offset(uint32_t const frames) noexcept { (void)frames; }
    /// Its sender's packets have left the send offset last told and are stepping toward another, told by
    /// set_send_offset() once they settle: their departures meanwhile follow neither. The ticking thread, once per
    /// stepping. Never waits. Default: nothing.
    virtual void notify_send_offset_stepping() noexcept {}
    /// Whether the packets it sends now are those rendered for it, not gathered elsewhere (false while it gathers): a
    /// data plane that stops feeding a routed sender feeds it again while it does. The ticking thread. Default: true.
    [[nodiscard]] virtual auto sends_rendered() const noexcept -> bool { return true; }
    /// The send offset its packets leave at when that is not its sender's (a packet port whose packets another device
    /// gathers at its own); nullopt (the default): its sender's. Any thread; a plain read.
    [[nodiscard]] virtual auto send_offset_in_force() const noexcept -> std::optional<uint32_t> { return std::nullopt; }
};

/// Where a sender's packets go and how they are marked.
struct SendOptions
{
    Endpoint destination;
    uint8_t ttl{32};                                 ///< the IPv4 TTL, to a group or a unicast destination (0: default)
    uint8_t dscp{rtp::FrameAddressing::DSCP_MEDIA};  ///< the IPv4 DSCP (Sender::set_dscp())
    std::optional<statusbar::ieee::VlanTag> vlan;    ///< the 802.1Q tag (SendPort::set_vlan()); none: untagged
};

/// Where an RtcpPort's reports go and arrive, and how they are marked.
struct RtcpOptions
{
    /// Where reports go: a group (also where they arrive), or the unicast peer.
    Endpoint destination;
    /// Where reports arrive for a unicast destination: an address of this host (unspecified: the
    /// transport's) and port (0: destination.port). A group is its own local endpoint.
    Endpoint local{};
    uint8_t ttl{32};  ///< multicast TTL
    /// AES67-2023 Clause 6.2: a sender's stream DSCP; a receiver's, the DSCP it would send a similar stream with.
    uint8_t dscp{rtp::FrameAddressing::DSCP_MEDIA};
    /// A source-specific group's sender (RFC 4607): the group is joined for it alone, as its stream's is, so the
    /// interface's report stays INCLUDE; nullopt: any source.
    std::optional<statusbar::ip::IPv4Address> source;
};

/// One RTCP session's datagrams. Control or reactor thread only, never the real-time thread;
/// sends do not block, and both directions may make system calls.
class RtcpPort
{
  public:
    virtual ~RtcpPort() = default;
    /// A descriptor that polls readable when receive() has datagrams, or -1: call receive() each
    /// reactor cycle instead.
    [[nodiscard]] virtual auto fd() const noexcept -> int = 0;
    /// Up to `out.size()` datagrams that arrived since the last call; each payload is valid until
    /// the next call. Never blocks.
    [[nodiscard]] virtual auto receive(std::span<Datagram> out) noexcept -> size_t = 0;
    /// Send one compound packet to RtcpOptions::destination.
    [[nodiscard]] virtual auto send(std::span<uint8_t const> packet) noexcept -> statusbar::Status = 0;
    /// Datagrams discarded before receive() (too long, or a full queue); any thread.
    [[nodiscard]] virtual auto dropped() const noexcept -> uint64_t { return 0; }
};

class Transport
{
  public:
    virtual ~Transport() = default;
    /// The interface's IPv4 address: the origin of every sender's SDP.
    [[nodiscard]] virtual auto local_address() const noexcept -> statusbar::ip::IPv4Address = 0;
    /// The interface's hardware address, which `ts-refclk:localmac=` names (RFC 7273 Section 4.8); nullopt, the default,
    /// when unknown.
    [[nodiscard]] virtual auto local_mac() const noexcept -> std::optional<statusbar::ieee::Eui48> { return std::nullopt; }
    /// Whether `address` is this host's on the interface, so a receive port can bind it; by default local_address().
    [[nodiscard]] virtual auto is_local_address(statusbar::ip::IPv4Address const& address) const noexcept -> bool
    {
        return address == local_address();
    }
    /// Receive datagrams sent to `destination`, joining it if it is a group.
    [[nodiscard]] virtual auto open_receive(Endpoint const& destination)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>> = 0;
    /// open_receive() of group `destination` joined for `source` alone (RFC 4607 Section 4.1), as a source-specific
    /// group needs; by default an any-source open_receive(), the receiver filtering by source itself.
    [[nodiscard]] virtual auto open_receive_from(Endpoint const& destination, statusbar::ip::IPv4Address const& source)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>>
    {
        (void)source;
        return open_receive(destination);
    }
    /// Send to `options.destination`.
    [[nodiscard]] virtual auto open_send(SendOptions const& options) -> statusbar::StatusValue<std::unique_ptr<SendPort>> = 0;
    /// Receive the stream `plan` describes. Default: open_receive_from() its join source when the destination is a
    /// source-specific group (RFC 4607), else open_receive().
    [[nodiscard]] virtual auto open_receive_stream(ReceivePlan const& plan) -> statusbar::StatusValue<std::unique_ptr<ReceivePort>>
    {
        bool const specific = plan.join_source && statusbar::net::is_source_specific_group(plan.destination.address);
        return specific ? open_receive_from(plan.destination, *plan.join_source) : open_receive(plan.destination);
    }
    /// Send the stream `plan` describes. Default: open_send() to its destination with its TTL, DSCP and tag.
    [[nodiscard]] virtual auto open_send_stream(SendPlan const& plan) -> statusbar::StatusValue<std::unique_ptr<SendPort>>
    {
        return open_send({.destination = plan.destination, .ttl = plan.ttl, .dscp = plan.dscp, .vlan = plan.vlan});
    }
    /// RTCP to and from `options.destination`, joining it if it is a group. Not supported by default.
    [[nodiscard]] virtual auto open_rtcp(RtcpOptions const& options) -> statusbar::StatusValue<std::unique_ptr<RtcpPort>>
    {
        (void)options;
        return statusbar::failure(std::errc::operation_not_supported);
    }
    /// Before the receivers drain, each tick.
    virtual void begin_tick() noexcept {}
    /// After the senders send, each tick.
    virtual void end_tick() noexcept {}
    /// True when a port keeps datagrams only for the tick they arrived in
    /// (XDP), so receivers must drain every tick; false when it queues (UDP).
    [[nodiscard]] virtual auto drain_every_tick() const noexcept -> bool { return false; }
    /// Why the transport is not getting packets onto the wire (an AF_XDP
    /// kick the kernel keeps refusing), or none. Senders report it as their
    /// error. Real-time safe; any thread.
    [[nodiscard]] virtual auto send_error() const noexcept -> std::error_code { return {}; }
    /// Received frames refused before any receiver saw them, by reason. Any thread.
    [[nodiscard]] virtual auto receive_refusals() const noexcept -> ReceiveRefusals { return {}; }
    /// Start the transport's counters afresh: receive_refusals() now, a socket's own at its next
    /// tick; what it refuses meanwhile may go uncounted. Any thread. Default: nothing counted.
    virtual void reset_counters() noexcept {}
};

}  // namespace padl::aes67
