#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// AES67 over AF_XDP: one XdpContext on one NIC queue (XdpQueueLayout) serves every receiver and sender; the XDP
/// program redirects the joined groups' untagged IPv4/UDP frames (and, with set_receive_vid(), every
/// group's tagged with one VID) and passes the rest to the kernel. Senders may tag (SendPort::set_vlan()).
/// Multicast destinations only, at most MAX_GROUPS groups; ports and threads as aes67_transport.hpp.
/// RTCP goes by kernel socket, except to a group whose frames the program redirects: begin_tick()
/// copies those into the port's RtcpPipe. With launch time, every frame the socket sends is timed, but where the
/// driver's LaunchWindow sends an untimed frame at once.
/// A receive port's kernel socket only holds its group's membership: nothing reads it.

#include "padl/aes67/aes67_socket.hpp"
#include "padl/aes67/aes67_transport.hpp"
#include "padl/rtp/rtp_frame.hpp"
#include "statusbar/itc/itc_message_pipe.hpp"
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "statusbar/net/net_compiled_rule.hpp"
#include "statusbar/net/net_launch_order.hpp"
#include "statusbar/net/net_linux_xdp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rss.hpp"
#include "statusbar/net/net_tc_launch_time.hpp"
#include "statusbar/net/net_tcam_classifier.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace padl::aes67 {

class XdpRtcpPort;

/// Where the socket's TX queue and PTP's lie on a NIC, as the caller chooses them for its driver (this package
/// knows none). The defaults, XdpTransport::QUEUE and PTP_QUEUE with the rest past them, suit a NIC whose
/// lowest queue is its highest priority (Intel's i210 and i225/i226).
struct XdpQueueLayout
{
    /// The queue the socket binds, RSS is steered to and an etf keeps for its timed frames.
    uint16_t queue{0};
    /// PTP event traffic's own queue; dropped where it would leave no queue beyond itself for the rest.
    std::optional<uint16_t> ptp_queue{2};
    /// The rest, and PTP's queue, below the socket's (net::tc::LaunchTimeQueue::rest_below): for a NIC that
    /// does not rank queue 0 highest.
    bool rest_below{false};

    auto operator==(XdpQueueLayout const&) const noexcept -> bool = default;
};

/// What a NIC's launch-time queue reads a launch time against, as the caller knows it for its driver (this package
/// knows none). The defaults are no limit and no untimed frame on a timed socket (igc's FIFO needs every frame timed).
struct LaunchWindow
{
    /// How far past the PHC's now a launch time may lie, ns; 0 for no limit. A frame timed further ahead is sent
    /// untimed with untimed_asap, else dropped; counted either way (XdpTransport::LaunchClock::out_of_window()).
    uint64_t horizon_ns{0};
    /// The driver sends a frame without a launch time at once, behind the frames before it: frames with no lead in
    /// force, or late at their commit, go untimed instead of at a time the tick's PHC reading may have left behind.
    bool untimed_asap{false};

    auto operator==(LaunchWindow const&) const noexcept -> bool = default;
};

/// What XdpTransport::open() accepts past the interface (outside the class so it
/// can be a defaulted argument there).
struct XdpTransportOptions
{
    /// Zero-copy or copy bind (net::XdpBindMode).
    statusbar::net::XdpBindMode bind_mode{statusbar::net::XdpBindMode::auto_};
    /// How a fresh attach attaches the program (net::XdpConfig::attach_mode).
    statusbar::net::XdpAttachMode attach_mode{statusbar::net::XdpAttachMode::native};
    /// Where the program is pinned and adopted from (net::XdpConfig::pin_path):
    /// empty for none, or net::XdpProgram::pin_path_for(interface).
    std::string pin_path;
    /// Frames carry launch times (net::XdpConfig::tx_launch_time): the host found that the driver
    /// honours them (net::netdev::launch_time_supported). open() goes on without when the build, kernel or NIC lacks it.
    bool launch_time{false};
    /// The NIC queue the socket binds and RSS is steered to: XdpQueueLayout::queue, or an SR class's queue
    /// for streams its credit-based shaper paces (IEEE 802.1Q-2022 Clause 8.6.8.2).
    uint32_t queue{0};
    /// The driver's launch-time window, with launch_time.
    LaunchWindow launch_window{};
};

class XdpTransport final : public Transport
{
  public:
    /// The NIC queue the socket binds unless Options::queue says another: XdpQueueLayout's default, the
    /// caller's fallback where it cannot read the NIC's driver or queues.
    static constexpr uint32_t QUEUE = XdpQueueLayout{}.queue;
    /// Frames begin_tick() reads from the RX ring at most (XdpConfig::rx_drain_max).
    static constexpr size_t RECEIVE_BATCH = 64;
    /// Frames one port may hold for receive() between ticks.
    static constexpr size_t PORT_BATCH = 32;
    /// UMEM frames held back for senders.
    static constexpr size_t TX_POOL = 64;
    /// The fill ring's entries.
    static constexpr size_t FILL_RING = 1024;
    /// UMEM frames: the fill ring's worth plus as many again for frames in the
    /// RX ring, held for receivers, in the TX pool and in flight.
    static constexpr size_t UMEM_FRAMES = 2 * FILL_RING;
    /// Distinct groups the receivers may join.
    static constexpr size_t MAX_GROUPS = 16;
    /// Rules installed at most: a group's each, then the tagged rule, as far as the TCAM holds them.
    static constexpr size_t MAX_RULES = std::min(MAX_GROUPS + 1, statusbar::net::tcam_default_capacity);
    /// Receive ports at most (several may share a group).
    static constexpr size_t MAX_PORTS = 64;
    /// Consecutive refused TX kicks that put the transport in error (1 ms of ticks).
    static constexpr uint32_t TX_FAILING_AFTER = 8;
    /// RTCP ports at most.
    static constexpr size_t MAX_RTCP_PORTS = 64;
    /// The handle major of the mqprio root launch_time_queue() installs.
    static constexpr uint16_t LAUNCH_TIME_QDISC_MAJOR = 0x9100;
    /// PTP event traffic's own TX queue (net::tc::PTP_PRIORITY) by default, with 4 TX queues or more: queue 1
    /// stays idle, as an SR class B queue would be, and the rest uses the queues past it.
    static constexpr uint16_t PTP_QUEUE = *XdpQueueLayout{}.ptp_queue;

    /// The launch time each frame on a socket with launch time carries (internal; public for tests):
    /// the PHC's now until a lead is in force, then departure plus lead, in commit order
    /// (net::LaunchOrder), with the frames kicked after their time counted (net::LaunchKickCheck), kept
    /// inside the driver's LaunchWindow. While kicks are refused with ENETDOWN (no carrier) commit() refuses
    /// every frame, timed or not, until a kick goes through: no backlog builds up behind the link.
    /// next(), commit() and flush() on the real-time thread; set_window() before it ticks; the rest any thread.
    class LaunchClock
    {
      public:
        /// The driver's window from the next frame. Control thread, before the real-time thread ticks.
        void set_window(LaunchWindow const& window) noexcept { window_ = window; }
        /// The window in force.
        [[nodiscard]] auto window() const noexcept -> LaunchWindow const& { return window_; }
        /// Launch times in force from the next frame: each at its departure plus @p ns.
        void set_lead_ns(uint64_t const ns) noexcept { lead_ns_.store(static_cast<int64_t>(ns), std::memory_order_relaxed); }
        /// No lead in force from the next frame: every frame at now again.
        void clear_lead() noexcept { lead_ns_.store(-1, std::memory_order_relaxed); }
        /// The lead in force; nullopt before set_lead_ns() (every frame goes at now).
        [[nodiscard]] auto lead_ns() const noexcept -> std::optional<uint64_t>
        {
            int64_t const lead = lead_ns_.load(std::memory_order_relaxed);
            return lead < 0 ? std::nullopt : std::optional{static_cast<uint64_t>(lead)};
        }
        /// The time for a frame departing at @p departure_ns (0, or no lead in force: untimed, at
        /// @p now_ns, the launch clock as the caller read it): departure plus lead, never before the
        /// last time given. @p now_ns 0 (no reading): a timed frame held at the last time, an untimed one 0.
        [[nodiscard]] auto next(uint64_t const departure_ns, uint64_t const now_ns) noexcept -> uint64_t
        {
            int64_t const lead = lead_ns_.load(std::memory_order_relaxed);
            uint64_t const wanted = lead < 0 || departure_ns == 0 ? 0 : departure_ns + static_cast<uint64_t>(lead);
            uint64_t const given = order_.next(wanted, now_ns);
            kick_check_.record(given, wanted, now_ns);
            return given;
        }
        /// The frame next() last timed never reached the ring: it holds back no later frame and is not
        /// checked at the kick. Real-time thread; safe to call twice.
        void withdraw() noexcept
        {
            order_.withdraw();
            kick_check_.withdraw();
        }
        /// Commit frame @p handle of @p length octets on @p context (net::XdpContext, or a test's stand-in),
        /// timed by stamp() when the socket carries launch times and withdrawn if the ring refuses it. False,
        /// the frame freed, while the link is down or when the window refuses its time.
        template <typename Context>
        [[nodiscard]] auto commit(
            Context& context,
            uint64_t const handle,
            size_t const length,
            uint64_t const departure_ns,
            uint64_t const now_ns) noexcept -> bool
        {
            if (link_down_.load(std::memory_order_relaxed)) {
                return refuse(context, handle, withheld_);
            }
            bool const timed = context.tx_launch_time();
            Stamp const stamped = timed ? stamp(departure_ns, now_ns) : Stamp{};
            if (stamped.refused) {
                return refuse(context, handle, refused_);
            }
            if (timed) {
                (void)context.tx_set_launch_time(handle, static_cast<int64_t>(stamped.time_ns));  // 0: untimed
            }
            bool const committed = context.tx_commit(handle, length).has_value();  // a full ring frees the frame
            if (!committed && stamped.ordered) {
                withdraw();
            }
            return committed;
        }
        /// Kick @p context's committed frames to the NIC (tx_flush), then, when the kernel accepted the kick,
        /// count the frames whose time @p clock had passed (read once, and only with one held). A refused kick's
        /// frames wait for the next; a busy-polled zero-copy queue's are forgotten (the order's check at the
        /// commit is all there is: its NAPI thread sends them, no kick). A kick refused with ENETDOWN puts the
        /// link down for commit(), one that goes through up again. The kick's result.
        template <typename Context, typename Clock>
        [[nodiscard]] auto flush(Context& context, Clock const& clock) -> statusbar::Status
        {
            uint64_t const kicks = context.stats().tx_kicks();
            uint64_t const transient = context.stats().tx_flush_transient;
            auto flushed = context.tx_flush();
            bool const kicked = context.stats().tx_kicks() != kicks;
            follow_link(kicked, context.stats().tx_flush_transient != transient && context.stats().tx_flush_errno == ENETDOWN);
            if (context.tx_launch_time()) {
                after_flush(context, kicked, clock);
            }
            return flushed;
        }
        /// The ordering's counters: frames held, late at their commit, the largest of each, clock steps.
        [[nodiscard]] auto order() const noexcept -> statusbar::net::LaunchOrder const& { return order_; }
        /// Frames on time at their commit and late at the kick, the largest lateness, the overflow.
        [[nodiscard]] auto kick_check() const noexcept -> statusbar::net::LaunchKickCheck const& { return kick_check_; }
        /// Frames whose time lay past the window's horizon: sent untimed (LaunchWindow::untimed_asap) or dropped.
        [[nodiscard]] auto out_of_window() const noexcept -> uint64_t { return out_of_window_.load(std::memory_order_relaxed); }
        /// Frames dropped as outside the window (out_of_window() without untimed_asap).
        [[nodiscard]] auto refused() const noexcept -> uint64_t { return refused_.load(std::memory_order_relaxed); }
        /// Frames dropped while the link was down.
        [[nodiscard]] auto withheld() const noexcept -> uint64_t { return withheld_.load(std::memory_order_relaxed); }
        /// Whether the last kick refused with ENETDOWN, and none has gone through since.
        [[nodiscard]] auto link_down() const noexcept -> bool { return link_down_.load(std::memory_order_relaxed); }

      private:
        /// What commit() puts on a frame: its time (0: untimed), whether the ordering holds it, or a refusal.
        struct Stamp
        {
            uint64_t time_ns{0};
            bool ordered{false};  ///< next() timed it: withdrawn if the ring refuses the frame
            bool refused{false};  ///< outside the window, and no untimed frame on this socket
        };

        /// The stamp for a frame departing at @p departure_ns, the launch clock reading @p now_ns: untimed where the
        /// driver sends it at once and there is no lead, departure or reading; else next()'s time, kept inside the window.
        [[nodiscard]] auto stamp(uint64_t const departure_ns, uint64_t const now_ns) noexcept -> Stamp
        {
            bool const untimed = lead_ns_.load(std::memory_order_relaxed) < 0 || departure_ns == 0 || now_ns == 0;
            if (window_.untimed_asap && untimed) {
                return {};
            }
            uint64_t const given = next(departure_ns, now_ns);
            if (now_ns == 0 || given == 0) {
                return {.time_ns = given, .ordered = true};
            }
            return windowed(given, now_ns);
        }
        /// @p given against the window at @p now_ns: kept; untimed when late and the driver sends it at once; past the
        /// horizon withdrawn and counted, untimed or refused.
        [[nodiscard]] auto windowed(uint64_t const given, uint64_t const now_ns) noexcept -> Stamp
        {
            if (window_.horizon_ns != 0 && given > now_ns + window_.horizon_ns) {
                withdraw();  // its time holds back no later frame
                out_of_window_.fetch_add(1, std::memory_order_relaxed);
                return {.refused = !window_.untimed_asap};
            }
            bool const late = given < now_ns && window_.untimed_asap;  // counted late by the order
            return {.time_ns = late ? 0 : given, .ordered = true};
        }
        /// @p handle freed uncommitted, counted in @p count: false, as a full ring answers.
        template <typename Context>
        [[nodiscard]] static auto refuse(Context& context, uint64_t const handle, std::atomic<uint64_t>& count) noexcept -> bool
        {
            (void)context.tx_cancel(handle);  // frees the frame: it cannot fail
            count.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        /// A kick that went through brings the link up; one refused with ENETDOWN (@p no_carrier) puts it down.
        void follow_link(bool const kicked, bool const no_carrier) noexcept
        {
            if (kicked || no_carrier) {
                link_down_.store(!kicked, std::memory_order_relaxed);
            }
        }
        template <typename Context, typename Clock>
        void after_flush(Context const& context, bool const kicked, Clock const& clock) noexcept
        {
            if (context.zero_copy() && context.napi_busy_poll()) {
                kick_check_.forget();
                return;
            }
            if (kicked && kick_check_.holding()) {
                kick_check_.kicked(statusbar::net::phc_now_ns(clock));
            }
        }

        LaunchWindow window_{};
        std::atomic<int64_t> lead_ns_{-1};
        statusbar::net::LaunchOrder order_;
        statusbar::net::LaunchKickCheck kick_check_;
        std::atomic<bool> link_down_{false};  ///< written by the real-time thread only
        std::atomic<uint64_t> out_of_window_{0};
        std::atomic<uint64_t> refused_{0};
        std::atomic<uint64_t> withheld_{0};
    };

    /// A send port's frame addressing: fixed at open but for the 802.1Q tag, which set_vlan() replaces
    /// from one thread and current() reads on the real-time thread, wait-free (internal; public for tests).
    class SendAddressing
    {
      public:
        explicit SendAddressing(rtp::FrameAddressing const& addressing) noexcept
            : addressing_{addressing}
            , vlan_{packed(addressing.vlan)}
        {}
        /// Frames from the next current() on tagged with `vlan`, or untagged (nullopt).
        void set_vlan(std::optional<statusbar::ieee::VlanTag> const& vlan) noexcept
        {
            vlan_.store(packed(vlan), std::memory_order_relaxed);
        }
        /// The addressing of the next frame. Real-time thread.
        [[nodiscard]] auto current() noexcept -> rtp::FrameAddressing const&
        {
            uint32_t const vlan = vlan_.load(std::memory_order_relaxed);
            auto const tag = statusbar::ieee::VlanTag::from_raw(static_cast<uint16_t>(vlan >> 16U), static_cast<uint16_t>(vlan));
            addressing_.vlan = vlan == 0 ? std::nullopt : std::optional{tag};
            return addressing_;
        }

      private:
        /// TPID and TCI in one word; 0 for none (or a tag whose TPID is not 802.1Q's).
        [[nodiscard]] static auto packed(std::optional<statusbar::ieee::VlanTag> const& vlan) noexcept -> uint32_t
        {
            return vlan && vlan->is_set() ? (static_cast<uint32_t>(vlan->tpid) << 16U) | static_cast<uint32_t>(vlan->tci) : 0;
        }

        rtp::FrameAddressing addressing_;
        std::atomic<uint32_t> vlan_;
    };

    /// The queue that carries an RTCP port's redirected datagrams from begin_tick() to the
    /// reactor, copied out of the UMEM (internal; public for tests).
    class RtcpPipe
    {
      public:
        /// Datagrams held at most; more are dropped and counted.
        static constexpr size_t DEPTH = 16;
        /// The longest datagram kept, as long as a kernel socket's; a longer one is dropped and counted.
        static constexpr size_t MAX_DATAGRAM = 1500;

        /// A copied datagram; only `length` bytes are written.
        struct Frame
        {
            std::array<uint8_t, MAX_DATAGRAM> bytes;
            uint16_t length{0};
            Endpoint source;
        };

        explicit RtcpPipe(Endpoint const& destination) noexcept
            : destination_{destination}
        {}

        /// The RTCP endpoint (group and port) whose datagrams this pipe receives.
        [[nodiscard]] auto destination() const noexcept -> Endpoint const& { return destination_; }
        /// Real-time thread: copy `datagram` in; false, and counted, when too long or full.
        auto offer(Datagram const& datagram) noexcept -> bool;
        /// Reactor: move up to `storage.size()` datagrams into `storage` and view them in `out`
        /// (as long as `storage`); returns how many.
        auto read(std::span<Datagram> out, std::span<Frame> storage) noexcept -> size_t;
        /// Datagrams offer() refused. Any thread.
        [[nodiscard]] auto dropped() const noexcept -> uint64_t { return dropped_.load(std::memory_order_relaxed); }

      private:
        statusbar::itc::QueuedPipe<Frame, DEPTH> queue_;
        std::atomic<uint64_t> dropped_{0};  ///< written by the real-time thread only
        Endpoint destination_;

      public:
        std::atomic<bool> closed{false};  ///< set when the port is gone (control thread)
    };

    /// Frames held back for senders (internal; public for tests).
    class TxPool
    {
      public:
        /// Counts a miss (empty_count()) when empty.
        [[nodiscard]] auto claim() noexcept -> std::optional<statusbar::net::EthernetTxSlot>
        {
            if (count_ == 0) {
                empty_.store(empty_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                return std::nullopt;
            }
            return slots_[--count_];
        }
        /// False when full.
        auto put(statusbar::net::EthernetTxSlot const& slot) noexcept -> bool
        {
            if (count_ == TX_POOL) {
                return false;
            }
            slots_[count_++] = slot;
            return true;
        }
        [[nodiscard]] auto size() const noexcept -> size_t { return count_; }
        /// claim() calls that found the pool empty. Any thread.
        [[nodiscard]] auto empty_count() const noexcept -> uint64_t { return empty_.load(std::memory_order_relaxed); }
        /// The count to zero. Any thread; a miss meanwhile may go uncounted.
        void reset_empty_count() noexcept { empty_.store(0, std::memory_order_relaxed); }

      private:
        std::array<statusbar::net::EthernetTxSlot, TX_POOL> slots_{};
        size_t count_{0};
        std::atomic<uint64_t> empty_{0};  ///< written by the owning thread only
    };

    /// Write an RTP frame's headers into a pooled TX frame and have `render` write the payload
    /// after them: the slot and the frame length, or nullopt (pool empty: `render` not called;
    /// frame too long or `render` false: the slot back in the pool).
    [[nodiscard]] static auto render_frame(
        TxPool& pool,
        rtp::FrameAddressing const& addressing,
        rtp::RtpHeader const& header,
        size_t payload_length,
        PayloadRenderer const& render) noexcept -> std::optional<std::pair<statusbar::net::EthernetTxSlot, size_t>>;

    using Options = XdpTransportOptions;

    /// The XdpConfig open() uses on `interface`: UMEM_FRAMES frames, a
    /// FILL_RING fill ring, `options.queue`, no rules yet, and `options` (its pin path
    /// by view: `options` must outlive the config).
    [[nodiscard]] static auto config_for(std::string_view interface, Options const& options = {}) noexcept
        -> statusbar::net::XdpConfig;

    /// The rule redirecting `group`'s untagged frames to the socket.
    [[nodiscard]] static auto group_rule(statusbar::ip::IPv4Address const& group) noexcept -> statusbar::net::CompiledRule<32>;
    /// The rule redirecting every IPv4 group's UDP frames tagged with `vid`, any PCP (MAC 01:00:5e
    /// and bit 24 clear, RFC 1112 Section 6.4); the ports accept their own groups' and count the rest unmatched.
    [[nodiscard]] static auto tagged_groups_rule(uint16_t vid) noexcept -> statusbar::net::CompiledRule<32>;

    /// Whether `layout` has a PTP queue that fits `tx_queues` (net::tc::launch_time_mqprio() installs it).
    [[nodiscard]] static auto ptp_queue_fits(uint16_t const tx_queues, XdpQueueLayout const& layout) noexcept -> bool
    {
        return layout.ptp_queue.has_value() &&
            statusbar::net::tc::launch_time_mqprio({.major = LAUNCH_TIME_QDISC_MAJOR,
                                                    .queue = layout.queue,
                                                    .tx_queues = tx_queues,
                                                    .ptp_queue = layout.ptp_queue,
                                                    .rest_below = layout.rest_below})
                .has_value();
    }

    /// The TX queues of an interface of `tx_queues` (net::tc::settle_launch_time_queue): `layout`'s queue kept
    /// for the socket's timed frames, its PTP queue for PTP where it fits (ptp_queue_fits()), under
    /// LAUNCH_TIME_QDISC_MAJOR, a root that stays when launch time is off.
    [[nodiscard]] static auto launch_time_queue(uint16_t const tx_queues, XdpQueueLayout const& layout = {}) noexcept
        -> statusbar::net::tc::LaunchTimeQueue
    {
        return statusbar::net::tc::LaunchTimeQueue{
            .major = LAUNCH_TIME_QDISC_MAJOR,
            .queue = layout.queue,
            .tx_queues = tx_queues,
            .ptp_queue = ptp_queue_fits(tx_queues, layout) ? layout.ptp_queue : std::nullopt,
            .persistent_root = true,
            .rest_below = layout.rest_below,
        };
    }

    /// `interface`'s qdiscs to `mode` for `layout` (launch_time_queue(), net::tc::settle_launch_time_queue over a
    /// TcClient): off installs the root without an etf, unsupported looks nothing up; on igc the first etf and the
    /// last removal reset the adapter. Linux, CAP_NET_ADMIN; off Linux, or without the interface, fails.
    [[nodiscard]] static auto settle_launch_time(
        std::string_view interface, statusbar::net::tc::LaunchTimeMode mode, XdpQueueLayout const& layout = {})
        -> statusbar::StatusValue<statusbar::net::tc::LaunchTimeQueueAction>;

    /// Open AF_XDP on `interface`'s queue `options.queue`, adopting or attaching (and pinning) the program as net::XdpConfig
    /// says, then steer every RSS bucket to it (rss_verdict()). Fails without a supported NIC, libxdp or the
    /// privileges, zero-copy when it was required, or the steering; without launch time: launch_time_error().
    [[nodiscard]] static auto open(std::string_view interface, Options const& options = {})
        -> statusbar::StatusValue<std::unique_ptr<XdpTransport>>;

    /// Every receive and RTCP port must be gone first (asserted); the real-time
    /// thread must have stopped ticking the transport.
    ~XdpTransport() override;
    /// `options` with launch_time kept only where @p probe (-> Status: net::probe_tx_metadata, then
    /// net::probe_tx_launch_time for the NIC) allows it, else off with the reason in launch_time_error_:
    /// the socket then opens once, untimed, rather than failing where the kernel or NIC refuses it.
    template <typename Probe>
    [[nodiscard]] auto with_launch_time(Options const& options, Probe const& probe) noexcept -> Options
    {
        Options effective = options;
        if (auto const probed = options.launch_time ? probe() : statusbar::Status{}; !probed) {
            launch_time_error_ = probed.error();
            effective.launch_time = false;
        }
        return effective;
    }
    /// A transport that never opened, for with_launch_time() alone (tests).
    [[nodiscard]] static auto unopened() -> std::unique_ptr<XdpTransport>;
    XdpTransport(XdpTransport const&) = delete;
    auto operator=(XdpTransport const&) -> XdpTransport& = delete;
    XdpTransport(XdpTransport&&) = delete;
    auto operator=(XdpTransport&&) -> XdpTransport& = delete;

    [[nodiscard]] auto local_address() const noexcept -> statusbar::ip::IPv4Address override { return interface_.address; }
    [[nodiscard]] auto local_mac() const noexcept -> std::optional<statusbar::ieee::Eui48> override { return interface_.mac; }
    /// The interface the socket is bound on.
    [[nodiscard]] auto interface_name() const noexcept -> std::string_view { return interface_.name; }
    /// True when the socket runs zero-copy: the program is native and the
    /// bind read back zero-copy; false in copy mode.
    [[nodiscard]] auto zero_copy() const noexcept -> bool { return context_.zero_copy(); }
    /// The bind mode open() asked for.
    [[nodiscard]] auto bind_mode() const noexcept -> statusbar::net::XdpBindMode { return context_.bind_mode(); }
    /// The mode the program runs in.
    [[nodiscard]] auto attach_mode() const noexcept -> statusbar::net::XdpAttachMode { return context_.attach_mode(); }
    /// True when open() adopted a pinned program (no attach, no adapter reset).
    [[nodiscard]] auto adopted() const noexcept -> bool { return context_.adopted(); }
    /// True when the program is pinned (adopted from, or pinned at, Options::pin_path).
    [[nodiscard]] auto pinned() const noexcept -> bool { return context_.program().pinned(); }
    /// The queue the socket is bound to.
    [[nodiscard]] auto queue_id() const noexcept -> uint32_t { return queue_; }
    /// The queue's NAPI busy polls from its kthread: zero-copy TX then needs no kick
    /// (net::XdpContext::set_napi_busy_poll()). Any thread.
    void set_napi_busy_poll(bool const on) noexcept { context_.set_napi_busy_poll(on); }
    [[nodiscard]] auto napi_busy_poll() const noexcept -> bool { return context_.napi_busy_poll(); }
    /// Every RSS bucket of `interface` to `queue`, as open() steers it (net::set_rss_indirection_all, CAP_NET_ADMIN):
    /// success, operation_not_supported for a NIC without RSS, or the ioctl's error.
    [[nodiscard]] static auto steer_rss(std::string_view interface, uint32_t queue = QUEUE) -> statusbar::Status;
    /// Whether open() goes on after steering RSS (@p steered): yes when every bucket went to its queue or the NIC has
    /// no RSS (operation_not_supported); else rss_not_steered, since a spread table would lose groups.
    [[nodiscard]] static auto rss_verdict(statusbar::Status const& steered) noexcept -> statusbar::Status;
    /// open()'s RSS steering: success (every bucket goes to queue_id()) or operation_not_supported (no RSS).
    [[nodiscard]] auto rss_status() const noexcept -> statusbar::Status { return rss_status_; }
    /// Whether sent frames carry launch times (opened with Options::launch_time, and this build has them).
    [[nodiscard]] auto launch_time() const noexcept -> bool { return context_.tx_launch_time(); }
    /// Why open() went on without the launch time it was asked for (empty: it did not).
    [[nodiscard]] auto launch_time_error() const noexcept -> std::error_code { return launch_time_error_; }
    /// Launch times in force: each RTP packet leaves at its departure plus @p ns; before this and after
    /// clear_launch_lead(), every frame goes at once. Set while the NIC's PHC is locked to the domain (on stock
    /// igc, with the system clock following it) and the queue's etf is on. Any thread.
    void set_launch_lead_ns(uint64_t const ns) noexcept { launch_clock_.set_lead_ns(ns); }
    void clear_launch_lead() noexcept { launch_clock_.clear_lead(); }
    /// The launch lead in force (nullopt: not yet); the ordering's and the kick check's counters. Any thread.
    [[nodiscard]] auto launch_clock() const noexcept -> LaunchClock const& { return launch_clock_; }
    /// The sending PHC's clock, which stamps an untimed frame and tells whether a frame is late (net::phc_now_ns);
    /// without one every frame is untimed (0), lead or none. Read on the real-time thread at a tick's start for the
    /// ordering, and after its kick when a frame is held, for the late count. Control thread, before ticking.
    void set_phc_clock(statusbar::net::ClockFn phc) noexcept { phc_clock_ = std::move(phc); }
    /// Redirect groups' frames tagged with `vid` (an SR class VID) as well as untagged ones, or untagged
    /// only (nullopt), from the next tick. Control thread; a TCAM too small for it: rules_status().
    void set_receive_vid(std::optional<uint16_t> const vid) noexcept
    {
        receive_vid_.store(vid ? *vid : -1, std::memory_order_relaxed);
    }
    /// The VID set_receive_vid() set, or nullopt. Any thread.
    [[nodiscard]] auto receive_vid() const noexcept -> std::optional<uint16_t>
    {
        int32_t const vid = receive_vid_.load(std::memory_order_relaxed);
        return vid < 0 ? std::nullopt : std::optional{static_cast<uint16_t>(vid)};
    }
    /// Refused TX kicks, the last errno, and whether the transport is failing
    /// (internal; public for tests). record() on the real-time thread only.
    class TxHealth
    {
      public:
        /// One kick's result: refused with `error` (an errno) unless `ok`.
        void record(bool const ok, int const error) noexcept
        {
            if (ok) {
                in_a_row_ = 0;
                if (failing_.load(std::memory_order_relaxed)) {
                    failing_.store(false, std::memory_order_relaxed);
                }
                return;
            }
            errno_.store(error, std::memory_order_relaxed);
            failures_.fetch_add(1, std::memory_order_relaxed);
            if (++in_a_row_ >= TX_FAILING_AFTER && !failing_.load(std::memory_order_relaxed)) {
                failing_.store(true, std::memory_order_relaxed);
            }
        }
        [[nodiscard]] auto failures() const noexcept -> uint64_t { return failures_.load(std::memory_order_relaxed); }
        /// Forget the kicks counted, not whether transmit is failing nor the last errno. Any thread.
        void reset_failures() noexcept { failures_.store(0, std::memory_order_relaxed); }
        /// The last refusal's errno as an error code (none before the first).
        [[nodiscard]] auto error() const noexcept -> std::error_code
        {
            int const value = errno_.load(std::memory_order_relaxed);
            return value != 0 ? std::error_code{value, std::system_category()} : std::error_code{};
        }
        /// TX_FAILING_AFTER refusals in a row, and none accepted since.
        [[nodiscard]] auto failing() const noexcept -> bool { return failing_.load(std::memory_order_relaxed); }

      private:
        uint32_t in_a_row_{0};  ///< real-time thread
        std::atomic<uint64_t> failures_{0};
        std::atomic<int> errno_{0};
        std::atomic<bool> failing_{false};
    };

    /// TX kicks the kernel refused since open(); any thread.
    [[nodiscard]] auto tx_flush_failures() const noexcept -> uint64_t { return tx_health_.failures(); }
    /// The last refused kick's errno, as an error code (none before the
    /// first); any thread.
    [[nodiscard]] auto tx_flush_error() const noexcept -> std::error_code { return tx_health_.error(); }
    /// While TX_FAILING_AFTER kicks in a row have been refused (and until one
    /// is not): tx_flush_error(); else none.
    [[nodiscard]] auto send_error() const noexcept -> std::error_code override
    {
        return tx_health_.failing() ? tx_health_.error() : std::error_code{};
    }
    /// The socket's counters as of the last end_tick() (rx_count and tx_count are the
    /// frames received and sent; tx_flush_failures() the ticks whose kick failed). Any thread.
    [[nodiscard]] auto socket_stats() const noexcept -> statusbar::net::XdpSocketStats { return socket_stats_.load(); }
    /// Sends that found no pooled TX frame. Any thread.
    [[nodiscard]] auto tx_pool_empty_count() const noexcept -> uint64_t { return tx_pool_.empty_count(); }
    /// Redirected frames no receive port kept, by reason (RTCP pipes' drops are theirs). Any thread.
    [[nodiscard]] auto receive_refusals() const noexcept -> ReceiveRefusals override { return refusals_.load(); }
    /// The refusals, refused kicks and pool misses now; the socket's counters at the next end_tick(). Any thread.
    void reset_counters() noexcept override;
    /// A port's datagrams last only the tick they arrived in.
    [[nodiscard]] auto drain_every_tick() const noexcept -> bool override { return true; }
    /// Fails with too_many_filter_rules past MAX_GROUPS groups, and with
    /// resource_unavailable_try_again past MAX_PORTS ports or when the queue to
    /// the real-time thread is full.
    [[nodiscard]] auto open_receive(Endpoint const& destination) -> statusbar::StatusValue<std::unique_ptr<ReceivePort>> override;
    /// open_receive() with the kernel's membership joined for `source` alone (net::open_source_group_membership()),
    /// so an IGMPv3 snooping switch forwards a source-specific group; the receiver filters by source itself.
    [[nodiscard]] auto open_receive_from(Endpoint const& destination, statusbar::ip::IPv4Address const& source)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>> override;
    [[nodiscard]] auto open_send(SendOptions const& options) -> statusbar::StatusValue<std::unique_ptr<SendPort>> override;
    /// A kernel socket as UdpTransport's for sending and for a group the program passes, and an
    /// RtcpPipe for when it redirects the group; fd() is -1. Groups only (unsupported_destination);
    /// resource_unavailable_try_again past MAX_RTCP_PORTS or when the queue to the real-time thread is full.
    [[nodiscard]] auto open_rtcp(RtcpOptions const& options) -> statusbar::StatusValue<std::unique_ptr<RtcpPort>> override;
    void begin_tick() noexcept override;
    void end_tick() noexcept override;

    /// The last rule installation's result (made by begin_tick()); any thread.
    [[nodiscard]] auto rules_status() const noexcept -> statusbar::Status;

    struct PortState;  ///< a receive port's state (internal; public for tests)
    class Port;        ///< a receive port (internal)
    class Sender;      ///< a send port (internal)

    /// Writes into `rules` a rule per distinct group of `ports` (up to MAX_GROUPS) from slot 0, then, with a
    /// VID, tagged_groups_rule(`vid`) in a slot kept for it: how many, and too_many_filter_rules when a group
    /// did not fit, as each port's rule_error says (internal; public for tests).
    [[nodiscard]] static auto compile_rules(
        std::span<PortState* const> ports, std::optional<uint16_t> vid, std::span<statusbar::net::CompiledRule<32>> rules) noexcept
        -> std::pair<size_t, std::error_code>;

    /// Offers one received Ethernet frame to `ports` and `pipes`, as begin_tick() does, counting a
    /// refusal in `refusals`; true when a port kept it, to be held until the next tick (internal; public for tests).
    [[nodiscard]] static auto dispatch_frame(
        std::span<uint8_t const> frame,
        std::span<PortState* const> ports,
        std::span<RtcpPipe* const> pipes,
        RefusalCounter& refusals) noexcept -> bool;

  private:
    friend class Port;
    friend class Sender;
    friend class aes67::XdpRtcpPort;

    explicit XdpTransport(InterfaceInfo interface) noexcept;
    /// open(): every RSS bucket steered to queue_ (`options.queue`, rss_verdict()), then the socket opened with `options`; a socket
    /// that does not open puts the table back.
    [[nodiscard]] auto open_steered(Options const& options) -> statusbar::Status;

    /// Control thread: a port's handle is gone.
    void port_closed(PortState* state) noexcept;
    /// Control thread: counts one port fewer on `group`.
    void release_group(statusbar::ip::IPv4Address const& group) noexcept;
    /// Control thread: free what the real-time thread retired.
    void collect_retired() noexcept;
    /// Control thread: an RTCP port's handle is gone.
    void rtcp_closed(RtcpPipe* pipe) noexcept;
    /// Real-time thread: adopt new RTCP pipes, retire closed ones.
    void update_rtcp_pipes() noexcept;
    /// Real-time thread: install a rule per distinct group of ports_, then the tagged rule with a receive
    /// VID, without allocating.
    void install_rules() noexcept;

    void release_held() noexcept;
    void refill_tx_pool() noexcept;
    /// Destructor: frees every port state and RTCP pipe, live or not yet adopted.
    void delete_port_states() noexcept;
    /// Control thread: why a receive port for `destination` cannot open, if it cannot.
    [[nodiscard]] auto check_receive(Endpoint const& destination) const noexcept -> statusbar::Status;
    /// A receive port for group `destination`, its kernel membership joined for `source` alone when given.
    [[nodiscard]] auto open_port(Endpoint const& destination, std::optional<statusbar::ip::IPv4Address> const& source)
        -> statusbar::StatusValue<std::unique_ptr<ReceivePort>>;
    /// Control thread: counts one more port on `group`.
    void retain_group(statusbar::ip::IPv4Address const& group);
    /// Control thread: a new port's state, handed to the real-time thread.
    [[nodiscard]] auto publish_port(Endpoint const& destination, statusbar::net::FileDescriptor membership) -> PortState*;
    /// Control thread: a new RTCP pipe, handed to the real-time thread.
    [[nodiscard]] auto publish_rtcp_pipe(Endpoint const& destination) -> RtcpPipe*;
    /// Real-time thread: adopt new ports, retire closed ones; true when the set changed.
    [[nodiscard]] auto update_ports() noexcept -> bool;
    /// Real-time thread: reap TX completions, refill the TX pool and the fill ring, begin the cycle.
    void start_cycle() noexcept;
    /// Real-time thread: read the received frames, holding those a receive port kept.
    void receive_frames() noexcept;
    /// Real-time thread: put a written frame on the TX ring, timed for @p departure_ns (0: untimed)
    /// when the socket carries launch times; false when the ring is full (the frame is freed).
    [[nodiscard]] auto commit(statusbar::net::EthernetTxSlot const& slot, size_t length, uint64_t departure_ns) noexcept -> bool;

    InterfaceInfo interface_;
    statusbar::net::XdpContext context_;
    uint32_t queue_{QUEUE};                   ///< the queue open() bound
    statusbar::net::RssEthtool rss_control_;  ///< the NIC open() steers through (net::RssSteering's control)
    statusbar::Status rss_status_;
    std::error_code launch_time_error_;

    // Control thread only.
    std::vector<std::pair<statusbar::ip::IPv4Address, size_t>> groups_;  ///< groups of the open ports, with counts
    size_t live_ports_{0};
    size_t live_rtcp_{0};

    // Between the threads.
    statusbar::itc::QueuedPipe<PortState*, 128> added_;        ///< control -> real-time
    statusbar::itc::QueuedPipe<PortState*, 128> retired_;      ///< real-time -> control
    statusbar::itc::QueuedPipe<RtcpPipe*, 128> rtcp_added_;    ///< control -> real-time
    statusbar::itc::QueuedPipe<RtcpPipe*, 128> rtcp_retired_;  ///< real-time -> control
    statusbar::itc::SeqlockValue<std::error_code> rules_error_;
    statusbar::itc::SeqlockValue<statusbar::net::XdpSocketStats> socket_stats_;  ///< real-time -> any

    // Real-time thread only.
    std::array<PortState*, MAX_PORTS> ports_{};
    size_t port_count_{0};
    std::array<RtcpPipe*, MAX_RTCP_PORTS> rtcp_pipes_{};
    size_t rtcp_count_{0};
    std::array<uint64_t, RECEIVE_BATCH> held_{};
    size_t held_count_{0};
    TxPool tx_pool_;
    std::array<statusbar::net::CompiledRule<32>, MAX_RULES> rules_{};
    TxHealth tx_health_;
    RefusalCounter refusals_;  ///< real-time -> any
    LaunchClock launch_clock_;
    statusbar::net::ClockFn phc_clock_{};
    uint64_t tick_phc_ns_{0};                      ///< real-time: the launch clock as start_cycle() read it, told to each commit()
    std::atomic<bool> reset_socket_stats_{false};  ///< any -> real-time: reset_counters() asked
    std::atomic<int32_t> receive_vid_{-1};         ///< control -> real-time: set_receive_vid(), -1 for none
    std::optional<uint16_t> installed_vid_;        ///< real-time: the VID rules_ were compiled for
};

/// A receive port's state: made on the control thread, used on the real-time thread from the
/// tick that adopts it until the tick that retires it, freed on the control thread.
struct XdpTransport::PortState
{
    PortState(Endpoint const& d, statusbar::net::FileDescriptor m) noexcept
        : destination{d}
        , membership{std::move(m)}
    {}

    Endpoint destination;
    statusbar::net::FileDescriptor membership;  ///< keeps the kernel (and the NIC filter) joined; control thread only
    std::array<Datagram, PORT_BATCH> pending{};
    size_t pending_count{0};
    std::error_code rule_error;       ///< real-time: why no installed rule accepts its group, or none
    std::atomic<bool> closed{false};  ///< set by the handle's destructor

    /// From begin_tick(): false when full.
    auto offer(Datagram const& datagram) noexcept -> bool
    {
        if (pending_count == PORT_BATCH) {
            return false;
        }
        pending[pending_count++] = datagram;
        return true;
    }
};

}  // namespace padl::aes67
