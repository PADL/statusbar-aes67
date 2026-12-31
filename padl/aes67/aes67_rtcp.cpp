// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/aes67/aes67_rtcp.hpp"

#include "padl/aes67/aes67_error.hpp"
#include "padl/mediaclock/mediaclock_ptp_clock.hpp"
#include "padl/rtp/rtp_error.hpp"
#include "padl/rtp/rtp_rtcp_ipmx.hpp"
#include "padl/rtp/rtp_rtcp_time.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <utility>

namespace padl::aes67 {

namespace {

/// `handler`, when one is set.
void notify(RtcpEventHandler const& handler)
{
    if (handler) {
        handler();
    }
}

/// RFC 3550 Section 6.2: RTCP uses 5 % of the session bandwidth, here the stream's on the wire.
auto rtcp_bandwidth(StreamFormat const& format) noexcept -> double
{
    double const packets_per_second = static_cast<double>(format.sample_rate) / static_cast<double>(format.frames_per_packet);
    double const octets_per_packet = static_cast<double>(format.bytes_per_packet()) + 12.0 + 8.0 + 20.0;
    return 0.05 * packets_per_second * octets_per_packet;
}

/// RFC 3550 Section 6.3.1's cadence: one sender and the receivers that report; SR + Info Block + SDES is about 200
/// octets with the UDP and IP headers, an RR + SDES about 100.
auto default_cadence(StreamFormat const& format, uint64_t const minimum_ns, bool const sender) -> std::unique_ptr<RtcpCadence>
{
    rtp::RtcpIntervalParams const params{
        .minimum_ns = minimum_ns,
        .members = 2,
        .senders = 1,
        .we_sent = sender,
        .rtcp_bandwidth = rtcp_bandwidth(format),
        .average_size = sender ? 200.0 : 100.0,
    };
    std::random_device random;
    return std::make_unique<Rfc3550Interval>(params, random());
}

/// The one host a session with `rtcp` reports to: its unicast destination; nullopt for a group.
[[nodiscard]] auto unicast_peer(RtcpOptions const& rtcp) noexcept -> std::optional<statusbar::ip::IPv4Address>
{
    return rtcp.destination.address.is_multicast() ? std::nullopt : std::optional{rtcp.destination.address};
}

/// The options a session accepts: a CNAME of at most 255 bytes (RFC 3550 Section 6.5).
[[nodiscard]] auto check_options(RtcpSessionOptions const& options) noexcept -> statusbar::Status
{
    return options.cname.size() > 255 ? statusbar::failure(rtp::RtpError::field_too_long) : statusbar::success();
}

/// The Info Block's `ts-refclk` (VSF TR-10-1 Section 8.7): the SDP's first value, empty when it has none.
[[nodiscard]] auto ts_refclk_for(sdp::ReferenceClocks const& clocks) -> std::string
{
    if (!clocks.ptp.empty()) {
        return sdp::ts_refclk_value(clocks.ptp.front());
    }
    return clocks.other.empty() ? std::string{} : clocks.other.front();
}

/// SR spacing in frames: int(10 ms / ptime) packets, at least one (VSF TR-10-1 Section 8.10.1).
[[nodiscard]] constexpr auto report_stride(StreamFormat const& format) noexcept -> uint64_t
{
    uint64_t const fpp = std::max<uint64_t>(format.frames_per_packet, 1);
    uint64_t const spacing = (uint64_t{format.sample_rate} * RtcpSession::REPORT_SPACING_US) / 1'000'000;
    return std::max<uint64_t>(spacing / fpp, 1) * fpp;
}

/// The PCM Media Info Block for `format` (TR-10-3); `measured_sample_rate` is the nominal rate in PTP time.
[[nodiscard]] auto pcm_media_info(
    StreamFormat const& format, std::string_view const channel_order, uint32_t const measured_sample_rate) noexcept
    -> rtp::IpmxPcmMediaInfo
{
    return rtp::IpmxPcmMediaInfo{
        .sampling_rate = format.sample_rate,
        .sample_size = static_cast<uint8_t>(sdp::bytes_per_sample(format.encoding) * 8),
        .channel_count = static_cast<uint8_t>(std::min<uint16_t>(format.channels, 255)),
        .packet_time_us = static_cast<uint16_t>(format.packet_time_us()),
        .measured_sample_rate = measured_sample_rate,
        .channel_order = channel_order,
    };
}

}  // namespace

auto sender_clock_offset(SenderReportTime const& report, mediaclock::Timebase const& timebase, uint32_t const sample_rate) noexcept
    -> std::optional<uint32_t>
{
    auto const clock = mediaclock::PtpMediaClock::make(sample_rate);
    int64_t const domain_ns = timebase.to_domain(static_cast<int64_t>(report.ptp_ns));
    if ((!clock) || (domain_ns < 0)) {
        return std::nullopt;
    }
    uint64_t const half_sample_ns = mediaclock::PtpMediaClock::NS_PER_SECOND / (2 * uint64_t{sample_rate});
    uint64_t const index = clock->index_at(static_cast<uint64_t>(domain_ns) + half_sample_ns);
    return report.rtp_timestamp - static_cast<uint32_t>(index);
}

auto RtcpSession::open_sender(Sender& sender, Transport& transport, RtcpSessionOptions options)
    -> statusbar::StatusValue<std::unique_ptr<RtcpSession>>
{
    auto const rtcp = sender.rtcp_options();
    if (!rtcp) {
        return statusbar::failure(Aes67Error::not_configured);
    }
    if (auto const checked = check_options(options); !checked) {
        return statusbar::forward_failure(checked);
    }
    auto port = transport.open_rtcp(*rtcp);
    if (!port) {
        return statusbar::failure(port.error());
    }
    return std::unique_ptr<RtcpSession>{
        new RtcpSession{Role::sender, &sender, nullptr, std::move(*port), unicast_peer(*rtcp), std::move(options)}};
}

auto RtcpSession::open_receiver(Receiver const& receiver, Transport& transport, RtcpSessionOptions options)
    -> statusbar::StatusValue<std::unique_ptr<RtcpSession>>
{
    auto const rtcp = receiver.rtcp_options(options.dscp);
    if (!rtcp) {
        return statusbar::failure(rtcp.error());
    }
    if (auto const checked = check_options(options); !checked) {
        return statusbar::forward_failure(checked);
    }
    auto port = transport.open_rtcp(*rtcp);
    if (!port) {
        return statusbar::failure(port.error());
    }
    return std::unique_ptr<RtcpSession>{
        new RtcpSession{Role::receiver, nullptr, &receiver, std::move(*port), unicast_peer(*rtcp), std::move(options)}};
}

RtcpSession::RtcpSession(
    Role const role,
    Sender* const sender,
    Receiver const* const receiver,
    std::unique_ptr<RtcpPort> port,
    std::optional<statusbar::ip::IPv4Address> const peer,
    RtcpSessionOptions options)
    : role_{role}
    , sender_{sender}
    , receiver_{receiver}
    , port_{std::move(port)}
    , options_{std::move(options)}
    , sample_rate_{format_for(sender, receiver).sample_rate}
    , minimum_ns_{uint64_t{role == Role::sender ? SENDER_INTERVAL_MS : RECEIVER_INTERVAL_MS} * NS_PER_MS}
    , report_stride_{report_stride(format_for(sender, receiver))}
{
    stats_.peer_address = peer;
    if (ipmx()) {
        hold_ = sender_->hold_reports();
    }
    if ((!ipmx()) && (!options_.cadence)) {
        options_.cadence = default_cadence(format_for(sender, receiver), minimum_ns_, role_ == Role::sender);
    }
    std::random_device random;
    own_ssrc_ = role_ == Role::receiver ? random() : 0;
}

RtcpSession::~RtcpSession()
{
    close();
}

auto RtcpSession::format_for(Sender const* const sender, Receiver const* const receiver) noexcept -> StreamFormat const&
{
    return sender != nullptr ? sender->format() : receiver->format();
}

auto RtcpSession::ssrc() const noexcept -> uint32_t
{
    return role_ == Role::sender ? sender_->ssrc() : own_ssrc_;
}

auto RtcpSession::fd() const noexcept -> int
{
    return port_ ? port_->fd() : -1;
}

void RtcpSession::reset_stats() noexcept
{  // NOLINT(statusbar-block-statements): the counts of the record, zeroed together
    stats_.sr_sent = 0;
    stats_.rr_sent = 0;
    stats_.bye_sent = 0;
    stats_.sr_received = 0;
    stats_.rr_received = 0;
    stats_.bye_received = 0;
    stats_.bad_packets = 0;
    stats_.send_errors = 0;
}

auto RtcpSession::dropped() const noexcept -> uint64_t
{
    return port_ ? port_->dropped() : 0;
}

void RtcpSession::close() noexcept
{
    if (!port_) {
        return;
    }
    notify_sending();
    if (!stopped_bye_) {
        (void)send_bye(ssrc());
    }
    port_.reset();
    hold_ = {};  // an ipmx sender's next run waits for no SR
}

void RtcpSession::notify_sending() noexcept
{
    if (role_ != Role::sender) {
        return;
    }
    // The SSRC last seen sending is gone (stopped, or a new run under a new SSRC): its BYE. A run held for its first
    // SR has sent no packet: not sending.
    SendState const state = sender_->send_state();
    uint32_t const sending = state.sent ? state.ssrc : 0;
    // A fixed SSRC paused resumes under itself: its BYE waits for close(), when the stream ends.
    bool const resumes = (sending == 0) && (sender_->fixed_ssrc() == sending_ssrc_);
    bool const gone = (sending_ssrc_ != 0) && (sending != sending_ssrc_);
    if (gone && (!resumes)) {
        bool const sent = send_bye(sending_ssrc_);
        stats_.bye_sent += sent ? 1 : 0;
        stopped_bye_ = sent && (sending == 0);  // still sending (a new SSRC): close() owes its BYE
    } else if (sending != 0) {
        stopped_bye_ = false;
    }
    sending_ssrc_ = sending;
}

auto RtcpSession::send_bye(uint32_t const ssrc) noexcept -> bool
{
    // RFC 3550 Section 6.1: a compound packet starts with a report; an empty RR needs no clock.
    rtp::RtcpWriter writer{packet_};
    writer.receiver_report(ssrc).sdes(ssrc, options_.cname).bye(ssrc);
    if ((!writer) || (!port_->send(writer.bytes()))) {
        ++stats_.send_errors;
        return false;
    }
    return true;
}

void RtcpSession::tick(uint64_t const now_ns) noexcept
{
    if (!port_) {
        return;
    }
    if (port_->fd() < 0) {
        on_ready(now_ns);
    }
    notify_sending();
    check_peer(now_ns);
    if (ipmx()) {
        send_due_report(now_ns);
    } else {
        schedule_report(now_ns);
    }
}

void RtcpSession::schedule_report(uint64_t const now_ns) noexcept
{
    if (next_report_ns_ == 0) {
        next_report_ns_ = now_ns + options_.cadence->next_interval_ns(true);
        return;
    }
    if ((next_report_ns_ > now_ns) && ((next_report_ns_ - now_ns) > (4 * minimum_ns_))) {
        next_report_ns_ = now_ns + options_.cadence->next_interval_ns(false);  // PTP stepped back
    }
    if (now_ns >= next_report_ns_) {
        role_ == Role::receiver ? send_receiver_report(now_ns) : send_scheduled_sender_report(now_ns);
        next_report_ns_ = now_ns + options_.cadence->next_interval_ns(false);
    }
}

void RtcpSession::send_scheduled_sender_report(uint64_t const now_ns) noexcept
{
    auto const state = sending_state();
    bool const sending = state && state->sent;
    auto const at = sending ? report_time(state->next_index) : std::nullopt;
    if (at) {
        (void)send_sender_report(*state, *at, now_ns);
    }
}

void RtcpSession::send_receiver_report(uint64_t const now_ns) noexcept
{
    rtp::RtcpWriter writer{packet_};
    write_receiver_report(writer, now_ns);
    writer.sdes(own_ssrc_, options_.cname);
    if ((!writer) || (!port_->send(writer.bytes()))) {
        ++stats_.send_errors;
        return;
    }
    ++stats_.rr_sent;
    notify(options_.on_receiver_report);
}

void RtcpSession::send_due_report(uint64_t const now_ns) noexcept
{
    auto const state = sending_state();
    auto const index = state ? due_report(*state) : std::nullopt;
    auto const at = index ? report_time(*index) : std::nullopt;
    if (at && send_sender_report(*state, *at, now_ns)) {
        report_index_ = *index + report_stride_;
    }
}

auto RtcpSession::next_wake_ns(uint64_t const now_ns) const noexcept -> std::optional<uint64_t>
{
    if (!ipmx()) {
        return next_report_ns_ != 0 ? std::optional{next_report_ns_} : std::nullopt;
    }
    auto const state = sending_state();
    if ((!state) || (state->ssrc != report_ssrc_)) {
        return std::nullopt;  // nothing sending, or a run not seen yet: the next tick finds it
    }
    return now_ns + (wake_frames(*state) * mediaclock::PtpMediaClock::NS_PER_SECOND / sample_rate_);
}

auto RtcpSession::wake_frames(SendState const& state) const noexcept -> uint64_t
{
    // Midway through the next SR's window, at the sender's rate: a wake serves every session whose window is open.
    // Past it (the SR could not go), when its packet leaves, or a window on: never now again.
    uint64_t const middle = report_index_ - (report_stride_ / 2);
    uint64_t const ahead = report_index_ > state.next_index ? report_index_ - state.next_index : report_stride_;
    return middle > state.next_index ? middle - state.next_index : ahead;
}

auto RtcpSession::due_report(SendState const& state) noexcept -> std::optional<uint64_t>
{
    if ((state.ssrc != report_ssrc_) || (state.first_index != report_first_)) {  // a new run, or its held packet moved
        report_ssrc_ = state.ssrc;
        report_first_ = report_index_ = state.first_index;
    }
    if (state.next_index > report_index_) {  // its packet left without it: the next on the grid
        report_index_ += ((state.next_index - report_index_ + report_stride_ - 1) / report_stride_) * report_stride_;
    } else if ((report_index_ - state.next_index) > (2 * report_stride_)) {  // the clock went back
        report_index_ = state.next_index + report_stride_;
    }
    // Due before its packet leaves and once the one before it on the grid has (the first: while it is held).
    bool const due = (report_index_ == state.first_index) || ((state.next_index + report_stride_) > report_index_);
    return due ? std::optional{report_index_} : std::nullopt;
}

auto RtcpSession::send_sender_report(SendState const& state, ReportTime const& at, uint64_t const now_ns) noexcept -> bool
{
    rtp::RtcpWriter writer{packet_};
    write_sender_report(writer, state, at, now_ns);
    writer.sdes(state.ssrc, options_.cname);
    if ((!writer) || (!port_->send(writer.bytes()))) {
        ++stats_.send_errors;
        return false;
    }
    ++stats_.sr_sent;
    return true;
}

auto RtcpSession::sending_state() const noexcept -> std::optional<SendState>
{
    SendState const state = sender_->send_state();
    if ((!sender_->configured()) || (state.ssrc != sender_->ssrc())) {
        return std::nullopt;  // not sending, or not since the last configure()
    }
    return state;
}

auto RtcpSession::report_time(uint64_t const index) const noexcept -> std::optional<ReportTime>
{
    auto const clock = mediaclock::PtpMediaClock::make(sample_rate_);
    if (!clock) {
        return std::nullopt;
    }
    if (timebase_ == nullptr) {  // the index is the sender's clock's own: its time, unconverted
        return ReportTime{.index = index, .time_ns = clock->time_for(index), .measured_rate = sample_rate_};
    }
    return domain_report_time(clock->time_for(index), index);
}

auto RtcpSession::domain_report_time(uint64_t const domain_ns, uint64_t const index) const noexcept -> std::optional<ReportTime>
{
    mediaclock::Timebase const timebase = timebase_->load();
    int64_t const ptp_ns = timebase.from_domain(static_cast<int64_t>(domain_ns));
    if ((!timebase.running) || (ptp_ns < 0)) {
        return std::nullopt;  // the domain's outputs are not sending
    }
    return ReportTime{
        .index = index, .time_ns = static_cast<uint64_t>(ptp_ns), .measured_rate = measured_rate(timebase.rate_offset)};
}

auto RtcpSession::measured_rate(double const rate_offset) const noexcept -> uint32_t
{
    // Kept until the rate moves a whole hertz from it, so fit noise does not churn the version.
    double const rate = static_cast<double>(sample_rate_) * (1.0 + rate_offset);
    return ((info_block_rate_ != 0) && (std::fabs(rate - info_block_rate_) < 1.0)) ? info_block_rate_
                                                                                   : static_cast<uint32_t>(std::llround(rate));
}

void RtcpSession::write_sender_report(rtp::RtcpWriter& writer, SendState const& state, ReportTime const& at, uint64_t const now_ns)
{
    auto const truncated = rtp::ptp_truncated_from_ns(at.time_ns);
    rtp::SenderInfo const info{
        .ntp_msw = truncated.seconds,
        .ntp_lsw = truncated.nanoseconds,
        .rtp_timestamp = mediaclock::PtpMediaClock::rtp_timestamp(at.index, 0),
        .packet_count = state.packets,
        .octet_count = state.octets,
    };
    refresh_info_block(at.measured_rate);
    writer.sender_report(state.ssrc, info, {}, info_block_);
    sent_[sent_next_] = {.lsr = rtp::lsr_for(truncated.seconds, truncated.nanoseconds), .sent_ns = now_ns};
    sent_next_ = (sent_next_ + 1) % SR_HISTORY;
}

void RtcpSession::refresh_info_block(uint32_t const measured_sample_rate)
{
    bool const same_inputs = info_block_version_ == sender_->info_block_version();
    if (same_inputs && (info_block_rate_ == measured_sample_rate)) {
        return;
    }
    if (same_inputs) {
        ++rate_changes_;  // TR-10-1 Section 8.7: a new version for any change of the content
    }
    info_block_version_ = sender_->info_block_version();
    info_block_rate_ = measured_sample_rate;
    rebuild_info_block(static_cast<uint8_t>(sender_->info_block_version() + rate_changes_), measured_sample_rate);
}

void RtcpSession::rebuild_info_block(uint8_t const version, uint32_t const measured_sample_rate)
{
    std::string const ts_refclk = ts_refclk_for(sender_->references());
    std::string const mediaclk = sdp::media_clock_value(sender_->media_clock());
    std::string const order = sender_->channel_order();
    rtp::IpmxInfoBlock const block{
        .version = version,
        .ts_refclk = ts_refclk,
        .mediaclk = mediaclk,
        .pcm = pcm_media_info(sender_->format(), order, measured_sample_rate),
    };
    info_block_.assign(rtp::ipmx_info_block_size(block), 0);
    if (!rtp::serialize_ipmx_info_block(block, info_block_)) {
        info_block_.clear();
    }
}

void RtcpSession::write_receiver_report(rtp::RtcpWriter& writer, uint64_t const now_ns) noexcept
{
    ReceiveState const state = receiver_->receive_state();
    if (!state.valid) {
        writer.receiver_report(own_ssrc_);
        return;
    }
    rtp::ReportBlock const block = report_block(state, now_ns);
    writer.receiver_report(own_ssrc_, std::span{&block, 1});
}

auto RtcpSession::report_block(ReceiveState const& state, uint64_t const now_ns) noexcept -> rtp::ReportBlock
{
    int64_t const cumulative = static_cast<int64_t>(state.expected) - static_cast<int64_t>(state.received);
    rtp::ReportBlock block{
        .ssrc = state.ssrc,
        .loss = {},
        .extended_highest_seq = state.extended_max,
        .jitter = state.jitter_x16 >> 4U,
        .lsr = {},
        .dlsr = {},
    };
    block.set_loss(fraction_lost(state), static_cast<int32_t>(std::clamp<int64_t>(cumulative, -0x80'0000, 0x7F'FFFF)));
    bool const sr_from_source = last_sr_ && (last_sr_->ssrc == state.ssrc);
    if (sr_from_source && (now_ns >= last_sr_->arrival_ns)) {
        block.lsr = last_sr_->lsr;
        block.dlsr = rtp::dlsr_from_ns(now_ns - last_sr_->arrival_ns);
    }
    return block;
}

auto RtcpSession::fraction_lost(ReceiveState const& state) noexcept -> uint8_t
{
    bool const restarted = (state.expected < prior_.expected) || (state.received < prior_.received);
    if ((state.ssrc != reported_ssrc_) || restarted) {
        reported_ssrc_ = state.ssrc;  // a new source, or its sequence restarted
        prior_ = {};
    }
    // RFC 3550 Section 6.4.1 and Appendix A.3, from the receiver's cumulative figures.
    uint32_t const expected_interval = state.expected - prior_.expected;
    uint32_t const received_interval = state.received - prior_.received;
    prior_ = {.expected = state.expected, .received = state.received};
    int64_t const lost_interval = static_cast<int64_t>(expected_interval) - static_cast<int64_t>(received_interval);
    return ((expected_interval == 0) || (lost_interval <= 0)) ? 0 : static_cast<uint8_t>((lost_interval << 8) / expected_interval);
}

void RtcpSession::on_ready(uint64_t const now_ns) noexcept
{
    if (!port_) {
        return;
    }
    std::array<Datagram, BATCH> batch{};
    for (size_t round = 0; round < 4; ++round) {
        size_t const n = port_->receive(batch);
        for (size_t i = 0; i < n; ++i) {
            if (from_peer(batch[i].source.address)) {
                handle(batch[i].payload, batch[i].source.address, now_ns);
            }
        }
        if (n < batch.size()) {
            break;
        }
    }
}

auto RtcpSession::from_peer(statusbar::ip::IPv4Address const& source) const noexcept -> bool
{
    if (role_ == Role::sender) {
        return true;  // any receiver of the stream may report on it
    }
    statusbar::ip::IPv4Address const stream_source = receiver_->receive_state().source;
    return (!stream_source.is_unspecified()) && (source == stream_source);
}

void RtcpSession::handle(
    std::span<uint8_t const> const datagram, statusbar::ip::IPv4Address const& source, uint64_t const now_ns) noexcept
{
    auto const compound = rtp::parse_rtcp(datagram);
    bool const reports = compound && (compound->sr || compound->rr);
    if (!reports) {
        ++stats_.bad_packets;
        return;
    }
    uint32_t const reporter = compound->sr ? compound->sr->ssrc : compound->rr->ssrc;
    if (reporter == ssrc()) {
        return;  // our own, looped back by the group
    }
    if (role_ == Role::sender) {
        handle_as_sender(*compound, reporter, source, now_ns);
    } else {
        handle_as_receiver(*compound, now_ns);
    }
}

void RtcpSession::handle_as_sender(
    rtp::RtcpCompound const& compound,
    uint32_t const reporter,
    statusbar::ip::IPv4Address const& source,
    uint64_t const now_ns) noexcept
{
    bool const reported = apply_reports(compound, reporter, now_ns);
    follow_receiver(compound, reporter, source, reported, now_ns);
    bool const remote_sdes = compound.sdes && (compound.sdes->ssrc == stats_.remote_ssrc);
    if (remote_sdes && (reporter == stats_.remote_ssrc)) {
        notify_cname(compound.sdes->cname);
    }
    bool const bye_to_check = (stats_.remote_ssrc != 0) && compound.bye;
    if (bye_to_check && compound.bye->contains(stats_.remote_ssrc)) {
        notify_bye();
    }
    if (reported) {
        notify(options_.on_receiver_report);
    }
}

auto RtcpSession::apply_reports(rtp::RtcpCompound const& compound, uint32_t const reporter, uint64_t const now_ns) noexcept -> bool
{
    uint32_t const own = ssrc();
    bool reported = compound.rr.has_value();
    if (compound.sr) {
        ++stats_.sr_received;
        if (auto const block = compound.sr->blocks.find(own)) {
            notify_report_block(*block, now_ns);
            stats_.remote_ssrc = reporter;
            reported = true;
        }
    }
    if (compound.rr) {
        ++stats_.rr_received;
        if (auto const block = compound.rr->blocks.find(own)) {
            notify_report_block(*block, now_ns);
            stats_.remote_ssrc = reporter;
        }
    }
    return reported;
}

void RtcpSession::notify_report_block(rtp::ReportBlock const& block, uint64_t const now_ns) noexcept
{
    stats_.remote_fraction_lost = block.fraction_lost();
    stats_.remote_cumulative_lost = block.cumulative_lost();
    stats_.remote_jitter = block.jitter.get();
    stats_.remote_jitter_us = static_cast<uint32_t>((uint64_t{block.jitter.get()} * 1'000'000) / sample_rate_);
    stats_.remote_bye = false;
    if (auto const rtt = round_trip_ns(block, now_ns)) {
        stats_.rtt_ns = rtt;
    }
}

auto RtcpSession::round_trip_ns(rtp::ReportBlock const& block, uint64_t const now_ns) const noexcept -> std::optional<uint64_t>
{
    uint32_t const lsr = block.lsr.get();
    if (lsr == 0) {
        return std::nullopt;  // the receiver has received no SR yet
    }
    for (auto const& sent : sent_) {
        if ((sent.sent_ns != 0) && (sent.lsr == lsr)) {
            return rtp::rtt_ns(now_ns, sent.sent_ns, block.dlsr.get());
        }
    }
    return std::nullopt;
}

void RtcpSession::handle_as_receiver(rtp::RtcpCompound const& compound, uint64_t const now_ns) noexcept
{
    ReceiveState const state = receiver_->receive_state();
    // Before the stream's first packet an SR from its source filter's address is the sender's.
    bool const stream_sr = compound.sr && ((!state.valid) || (compound.sr->ssrc == state.ssrc));
    if (stream_sr) {
        notify_stream_sr(*compound.sr, now_ns);
    }
    if (stream_sr && (!compound.bye)) {
        notify_peer(now_ns);  // from_peer(): the stream's source
    }
    if (compound.rr) {
        ++stats_.rr_received;
        notify(options_.on_receiver_report);
    }
    uint32_t const remote = state.valid ? state.ssrc : stats_.remote_ssrc;
    if (remote != 0) {
        notify_remote(compound, remote);
    }
}

void RtcpSession::notify_stream_sr(rtp::RtcpSenderReport const& sr, uint64_t const now_ns) noexcept
{
    ++stats_.sr_received;
    last_sr_ =
        LastSenderReport{.lsr = rtp::lsr_for(sr.info.ntp_msw.get(), sr.info.ntp_lsw.get()), .ssrc = sr.ssrc, .arrival_ns = now_ns};
    stats_.remote_ssrc = sr.ssrc;
    stats_.remote_bye = false;
    notify_sender_report(sr, now_ns);
}

void RtcpSession::notify_remote(rtp::RtcpCompound const& compound, uint32_t const remote)
{
    if (compound.sdes && (compound.sdes->ssrc == remote)) {
        notify_cname(compound.sdes->cname);
    }
    if (compound.bye && compound.bye->contains(remote)) {
        notify_bye();
        leave_peer();
    }
}

void RtcpSession::notify_cname(std::string_view const cname)
{
    if (cname.empty() || (cname == stats_.remote_cname)) {
        return;  // an SDES without a CNAME item says nothing of it
    }
    stats_.remote_cname.assign(cname);
    notify(options_.on_cname_changed);
}

void RtcpSession::notify_bye() noexcept
{
    ++stats_.bye_received;
    stats_.remote_bye = true;
    notify(options_.on_bye);
}

void RtcpSession::follow_receiver(
    rtp::RtcpCompound const& compound,
    uint32_t const reporter,
    statusbar::ip::IPv4Address const& source,
    bool const reported,
    uint64_t const now_ns) noexcept
{
    if (stats_.peer_address != source) {
        return;  // a group's session, or another host
    }
    if (compound.bye) {
        auto const names = [&](uint32_t const ssrc) { return (ssrc != 0) && compound.bye->contains(ssrc); };
        if (names(peer_ssrc_) || names(stats_.remote_ssrc)) {
            set_peer(PeerState::left);
        }
        return;
    }
    if (reported) {
        peer_ssrc_ = reporter;
        notify_peer(now_ns);
    }
}

void RtcpSession::leave_peer() noexcept
{
    if (stats_.peer_address) {
        set_peer(PeerState::left);
    }
}

void RtcpSession::notify_peer(uint64_t const now_ns) noexcept
{
    if (stats_.peer_address) {
        peer_silent_ns_ = 0;
        peer_checked_ns_ = now_ns;
        set_peer(PeerState::present);
    }
}

void RtcpSession::check_peer(uint64_t const now_ns) noexcept
{
    if (!stats_.peer_address) {
        return;  // a group's session has no peer
    }
    // Silence adds up tick by tick, each gap at most MAX_SILENT_STEP_NS: a PTP step (a new grandmaster) is no long one.
    uint64_t const step = now_ns > peer_checked_ns_ ? now_ns - peer_checked_ns_ : 0;
    peer_checked_ns_ = now_ns;
    if ((role_ == Role::sender) && (sending_ssrc_ == 0)) {
        peer_silent_ns_ = 0;  // a sender not sending expects no report
        return;
    }
    peer_silent_ns_ += std::min(step, MAX_SILENT_STEP_NS);
    if ((stats_.peer == PeerState::present) && (peer_silent_ns_ >= PEER_TIMEOUT_NS)) {
        set_peer(PeerState::timed_out);
    }
}

void RtcpSession::set_peer(PeerState const state) noexcept
{
    if (state != stats_.peer) {
        stats_.peer = state;
        notify(options_.on_peer_changed);
    }
}

void RtcpSession::notify_sender_report(rtp::RtcpSenderReport const& sr, uint64_t const now_ns) noexcept
{
    // The Info Block says the time field is the sender's Internal Clock, PTP truncated (VSF TR-10-1 Section 8.7);
    // whether that clock is PTP's is its ts-refclk's to say, which the handler checks.
    auto const block = rtp::parse_ipmx_info_block(sr.extension);
    if (!block) {
        return;
    }
    auto const ptp_ns =
        rtp::ns_from_ptp_truncated({.seconds = sr.info.ntp_msw.get(), .nanoseconds = sr.info.ntp_lsw.get()}, now_ns);
    if (!ptp_ns) {
        return;
    }
    stats_.remote_reference = block->ts_refclk.empty() ? std::nullopt : std::optional{sdp::ts_refclk_reference(block->ts_refclk)};
    stats_.remote_sr = SenderReportTime{.rtp_timestamp = sr.info.rtp_timestamp.get(), .ptp_ns = *ptp_ns, .arrival_ns = now_ns};
    if (options_.on_sender_report) {
        options_.on_sender_report(*stats_.remote_sr);
    }
}

}  // namespace padl::aes67
