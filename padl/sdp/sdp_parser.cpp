// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/sdp/sdp_session.hpp"
#include "padl/sdp/sdp_text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace padl::sdp {

namespace {

/// Reads the text up to the next `separator` (or all of it) from `rest`.
auto next_field(std::string_view& rest, char const separator) noexcept -> std::string_view
{
    auto const end = rest.find(separator);
    auto const token = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
    return token;
}

template <typename T>
auto parse_number(std::string_view const text) noexcept -> std::optional<T>
{
    T value{};
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if ((error != std::errc{}) || (end != (text.data() + text.size()))) {
        return std::nullopt;
    }
    return value;
}

/// A ptime in milliseconds ("1", "0.125", "0.12") as whole microseconds.
auto parse_ptime_us(std::string_view text) noexcept -> std::optional<uint32_t>
{
    auto const whole = parse_number<uint32_t>(next_field(text, '.'));
    if ((!whole) || (*whole > 1000)) {
        return std::nullopt;
    }
    uint32_t micros = *whole * 1000;
    uint32_t scale = 100;
    for (size_t i = 0; i < text.size(); ++i) {
        char const c = text[i];
        if ((c < '0') || (c > '9')) {
            return std::nullopt;
        }
        auto const digit = static_cast<uint32_t>(c - '0');
        if (scale > 0) {
            micros += digit * scale;
            scale /= 10;
        } else if ((i == 3) && (digit >= 5)) {
            ++micros;  // round on the first digit past microseconds
        }
    }
    return micros;
}

/// `IN IP4 <address>` with the address left in `rest`.
auto parse_network(std::string_view& rest) noexcept -> statusbar::Status
{
    if ((next_field(rest, ' ') != "IN") || (next_field(rest, ' ') != "IP4")) {
        return statusbar::failure(SdpError::unsupported_network);
    }
    return statusbar::success();
}

/// `<sess-id> <sess-version>` into `session`; false when either is not a number.
[[nodiscard]] auto parse_session_id_and_version(std::string_view& rest, Session& session) noexcept -> bool
{
    auto const id = parse_number<uint64_t>(next_field(rest, ' '));
    auto const version = parse_number<uint64_t>(next_field(rest, ' '));
    if ((!id) || (!version)) {
        return false;
    }
    session.session_id = *id;
    session.session_version = *version;
    return true;
}

/// `IN IP4 <address>` into `session.origin_address`: an IPv4 literal or a fully qualified domain name (RFC 8866 Section 5.2).
[[nodiscard]] auto parse_origin_address(std::string_view rest, Session& session) -> statusbar::Status
{
    if (auto const network = parse_network(rest); !network) {
        return network;
    }
    auto const address = next_field(rest, ' ');
    if (address.empty()) {
        return statusbar::failure(SdpError::malformed_line);
    }
    session.origin_address = std::string{address};
    return statusbar::success();
}

/// The `o=` line into `session` (RFC 8866 Section 5.2); `session` may be partly written on failure.
[[nodiscard]] auto parse_origin(std::string_view rest, Session& session) -> statusbar::Status
{
    session.username = next_field(rest, ' ');
    if (!parse_session_id_and_version(rest, session)) {
        return statusbar::failure(SdpError::malformed_line);
    }
    return parse_origin_address(rest, session);
}

/// The `c=` line: `IN IP4 <address>[/<ttl>[/<count>]]`; a count of addresses is not used by AES67 and is ignored.
[[nodiscard]] auto parse_connection(std::string_view rest) noexcept -> statusbar::StatusValue<Connection>
{
    if (auto const network = parse_network(rest); !network) {
        return std::unexpected(network.error());
    }
    auto const address = statusbar::ip::parse_ipv4(next_field(rest, '/'));
    auto const ttl = rest.empty() ? std::optional<uint8_t>{0} : parse_number<uint8_t>(next_field(rest, '/'));
    if ((!address) || (!ttl)) {
        return statusbar::failure(SdpError::malformed_line);
    }
    return Connection{.address = *address, .ttl = *ttl};
}

/// The `[:<domain>]` ending a PTP reference into `clock`: a bare number or `domain-nmbr=`;
/// a `domain-name=` is ignored.
[[nodiscard]] auto parse_ptp_domain(std::string_view rest, PtpReference clock) -> statusbar::StatusValue<PtpReference>
{
    if (rest.empty() || rest.starts_with("domain-name=")) {
        return clock;
    }
    if (rest.starts_with("domain-nmbr=")) {
        rest.remove_prefix(std::string_view{"domain-nmbr="}.size());
    }
    auto const domain = parse_number<uint8_t>(rest);
    if ((!domain) || (*domain > 127)) {
        return statusbar::failure(SdpError::malformed_line);
    }
    clock.domain = *domain;
    return clock;
}

/// The `<gmid>|traceable[:<domain>]` after a PTP reference's version into `clock`.
[[nodiscard]] auto parse_ptp_grandmaster(std::string_view rest, PtpReference clock) -> statusbar::StatusValue<PtpReference>
{
    auto const grandmaster = next_field(rest, ':');
    if (grandmaster == "traceable") {
        clock.traceable = true;
        return clock;
    }
    clock.grandmaster = statusbar::ieee::eui64_from_string(grandmaster);
    if (!clock.grandmaster) {
        return statusbar::failure(SdpError::malformed_line);
    }
    return parse_ptp_domain(rest, clock);
}

/// A `ptp-version` token: RFC 7273's, IEEE1588-2019, and IEEE802.1AS-2020 as IEEE 802.1AS (its unregistered spelling).
[[nodiscard]] auto parse_ptp_version(std::string_view const token) noexcept -> PtpVersion
{
    static constexpr std::array<std::pair<std::string_view, PtpVersion>, 5> VERSIONS{{
        {"IEEE1588-2002", PtpVersion::ieee1588_2002},
        {"IEEE1588-2008", PtpVersion::ieee1588_2008},
        {"IEEE1588-2019", PtpVersion::ieee1588_2019},
        {"IEEE802.1AS-2011", PtpVersion::ieee802_1as},
        {"IEEE802.1AS-2020", PtpVersion::ieee802_1as},
    }};
    auto const* const it = std::ranges::find(VERSIONS, token, &std::pair<std::string_view, PtpVersion>::first);
    return it == VERSIONS.end() ? PtpVersion::other : it->second;
}

/// The text after `ptp=`: `<version>[:<gmid>|:traceable][:<domain>]`; IEEE 802.1AS's domain is 0 whatever is
/// written (AES67-2023 Clause 8.2). Another version is kept unparsed, and a bare one as read: neither fails.
[[nodiscard]] auto parse_ptp_reference(std::string_view const value) -> statusbar::StatusValue<PtpReference>
{
    auto rest = value.substr(4);
    PtpReference clock{.version = parse_ptp_version(next_field(rest, ':'))};
    if ((clock.version == PtpVersion::other) || rest.empty()) {
        clock.text = value;
        return clock;
    }
    auto parsed = parse_ptp_grandmaster(rest, clock);
    if (parsed && (parsed->version == PtpVersion::ieee802_1as)) {
        parsed->domain = 0;
    }
    return parsed;
}

/// Whether `clock` may name a clock (a known version with a grandmaster, or traceable).
[[nodiscard]] auto may_name_a_clock(PtpReference const& clock) noexcept -> bool
{
    return (clock.version != PtpVersion::other) && (clock.grandmaster || clock.traceable);
}

/// `clock` into `clocks`; when full, in place of one that cannot name a clock if it can, else dropped.
void keep_reference(ReferenceClocks& clocks, PtpReference clock)
{
    if ((clocks.ptp.try_push_back(clock) != nullptr) || (!may_name_a_clock(clock))) {
        return;
    }
    auto* const it = std::ranges::find_if(clocks.ptp, [](PtpReference const& r) { return !may_name_a_clock(r); });
    if (it != clocks.ptp.end()) {
        *it = std::move(clock);
    }
}

/// Whether PTP versions `a` and `b` can name one clock: PTPv1 only itself, and IEEE 1588-2008, 1588-2019 and 802.1AS
/// one another (one PTPv2 domain across a boundary clock, AES67-2023 Annex D.1); never another token.
[[nodiscard]] auto same_protocol(PtpVersion const a, PtpVersion const b) noexcept -> bool
{
    if ((a == PtpVersion::other) || (b == PtpVersion::other)) {
        return false;
    }
    return (a == PtpVersion::ieee1588_2002) == (b == PtpVersion::ieee1588_2002);
}

/// The `[=<offset>]` of a direct media clock: 0 when absent.
[[nodiscard]] auto parse_direct_offset(std::string_view const text) noexcept -> statusbar::StatusValue<MediaClock>
{
    if (text.empty()) {
        return MediaClock{.direct_offset = 0};
    }
    auto const offset = parse_number<uint64_t>(text);
    if (!offset) {
        return statusbar::failure(SdpError::malformed_line);
    }
    return MediaClock{.direct_offset = static_cast<uint32_t>(*offset)};
}

/// `direct[=<offset>][ <parameters>]`: a direct clock with its offset (0 if
/// absent); `sender`; any other kind is a media clock that is neither.
[[nodiscard]] auto parse_media_clock(std::string_view rest) noexcept -> statusbar::StatusValue<MediaClock>
{
    auto clock = next_field(rest, ' ');
    auto const kind = next_field(clock, '=');
    if (kind == "sender") {
        return MediaClock::sender();
    }
    if (kind != "direct") {
        return MediaClock{.other = true};
    }
    return parse_direct_offset(clock);
}

/// Parses ` incl IN IP4|*` from `rest`; false for exclusions and for another network or address type
/// (RFC 4570 allows `*` for the address type).
[[nodiscard]] auto parse_ipv4_inclusion(std::string_view& rest) noexcept -> bool
{
    while (rest.starts_with(' ')) {
        rest.remove_prefix(1);
    }
    if ((next_field(rest, ' ') != "incl") || (next_field(rest, ' ') != "IN")) {
        return false;
    }
    auto const address_type = next_field(rest, ' ');
    return (address_type == "IP4") || (address_type == "*");
}

/// A source filter's destination: an empty inner value for `*`; std::nullopt when malformed.
[[nodiscard]] auto parse_filter_destination(std::string_view const text) noexcept
    -> std::optional<std::optional<statusbar::ip::IPv4Address>>
{
    if (text == "*") {
        return std::optional<statusbar::ip::IPv4Address>{};
    }
    auto const address = statusbar::ip::parse_ipv4(text);
    if (!address) {
        return std::nullopt;
    }
    return address;
}

/// ` incl IN IP4|* <destination>|* <source>...`; nullopt for exclusions and for
/// filters on another network or address type (RFC 4570 allows `*` for both).
[[nodiscard]] auto parse_source_filter(std::string_view rest) noexcept -> statusbar::StatusValue<std::optional<SourceFilter>>
{
    if (!parse_ipv4_inclusion(rest)) {
        return std::optional<SourceFilter>{};
    }
    auto const destination = parse_filter_destination(next_field(rest, ' '));
    auto const source = statusbar::ip::parse_ipv4(next_field(rest, ' '));
    if ((!destination) || (!source)) {
        return statusbar::failure(SdpError::malformed_line);
    }
    return std::optional{SourceFilter{.destination = *destination, .source = *source}};
}

/// `<port>[ IN IP4 <address>]` (RFC 3605 Section 2.1).
auto parse_rtcp(std::string_view rest) noexcept -> statusbar::StatusValue<RtcpAttribute>
{
    auto const port = parse_number<uint16_t>(next_field(rest, ' '));
    if ((!port) || (*port == 0)) {
        return statusbar::failure(SdpError::malformed_line);
    }
    RtcpAttribute rtcp{.port = *port, .address = std::nullopt};
    if (!rest.empty()) {
        if (auto network = parse_network(rest); !network) {
            return std::unexpected(network.error());
        }
        rtcp.address = statusbar::ip::parse_ipv4(next_field(rest, ' '));
        if (!rtcp.address) {
            return statusbar::failure(SdpError::malformed_line);
        }
    }
    return rtcp;
}

using detail::equal_ignoring_case;

enum class RtpmapResult
{
    other_payload_type,
    applied,
    unsupported,
};

/// An rtpmap encoding name L16, L24, L32 or AM824 (case-insensitive); std::nullopt for any other.
[[nodiscard]] auto parse_encoding(std::string_view const name) noexcept -> std::optional<Encoding>
{
    static constexpr std::array<std::pair<std::string_view, Encoding>, 4> ENCODINGS{{
        {"L16", Encoding::l16},
        {"L24", Encoding::l24},
        {"L32", Encoding::l32},
        {"AM824", Encoding::am824},
    }};
    for (auto const& [text, encoding] : ENCODINGS) {
        if (equal_ignoring_case(name, text)) {
            return encoding;
        }
    }
    return std::nullopt;
}

/// The `<rate>[/<channels>]` ending an rtpmap, as a format; std::nullopt when either is missing or 0.
[[nodiscard]] auto parse_rate_and_channels(std::string_view rest, uint8_t const payload_type, Encoding const encoding) noexcept
    -> std::optional<PayloadFormat>
{
    auto const rate = parse_number<uint32_t>(next_field(rest, '/'));
    auto const channels = rest.empty() ? std::optional<uint16_t>{1} : parse_number<uint16_t>(rest);
    if ((!rate) || (!channels)) {
        return std::nullopt;
    }
    if ((*rate == 0) || (*channels == 0)) {
        return std::nullopt;
    }
    return PayloadFormat{.payload_type = payload_type, .encoding = encoding, .sample_rate = *rate, .channels = *channels};
}

/// `<encoding>/<rate>[/<channels>]` for an offered payload type, read into `format` when the encoding is supported.
[[nodiscard]] auto parse_offered_rtpmap(uint8_t const payload_type, std::string_view rest, PayloadFormat& format) noexcept
    -> statusbar::StatusValue<RtpmapResult>
{
    auto const encoding = parse_encoding(next_field(rest, '/'));
    if (!encoding) {
        return RtpmapResult::unsupported;
    }
    auto const parsed = parse_rate_and_channels(rest, payload_type, *encoding);
    if (!parsed) {
        return statusbar::failure(SdpError::malformed_line);
    }
    format = *parsed;
    return RtpmapResult::applied;
}

/// `<pt> <encoding>/<rate>[/<channels>]`, read into `format` if the payload type is
/// one the m= line offers and the encoding L16, L24, L32 or AM824 (subtype names are
/// case-insensitive).
[[nodiscard]] auto parse_rtpmap(std::string_view rest, std::span<uint8_t const> const offered, PayloadFormat& format) noexcept
    -> statusbar::StatusValue<RtpmapResult>
{
    auto const payload_type = parse_number<uint8_t>(next_field(rest, ' '));
    if (!payload_type) {
        return statusbar::failure(SdpError::malformed_line);
    }
    if (!std::ranges::contains(offered, *payload_type)) {
        return RtpmapResult::other_payload_type;
    }
    return parse_offered_rtpmap(*payload_type, rest, format);
}

/// One group symbol's channels (SMPTE ST 2110-30:2017 Section 6.2.2, Table 1): M mono, DM dual mono, ST stereo,
/// LtRt matrix stereo, 51 5.1, 71 7.1, 222 22.2, SGRP an SDI audio group, Unn nn undefined (01-64); nullopt for another.
[[nodiscard]] auto group_channels(std::string_view const symbol) noexcept -> std::optional<uint32_t>
{
    static constexpr std::array<std::pair<std::string_view, uint32_t>, 8> GROUPS{
        {{"M", 1}, {"DM", 2}, {"ST", 2}, {"LtRt", 2}, {"51", 6}, {"71", 8}, {"222", 24}, {"SGRP", 4}}};
    auto const* const it = std::ranges::find(GROUPS, symbol, &std::pair<std::string_view, uint32_t>::first);
    if (it != GROUPS.end()) {
        return it->second;
    }
    auto const undefined = (symbol.size() == 3) && (symbol[0] == 'U') ? parse_number<uint32_t>(symbol.substr(1)) : std::nullopt;
    uint32_t const count = undefined.value_or(0);
    return (count >= 1) && (count <= 64) ? undefined : std::nullopt;
}

/// What an fmtp line's `;`-separated parameters (RFC 4855) say, each name in any case: the first well-formed
/// `channel-order=` (ST 2110-30 Section 6.2.2) and whether `IPMX` is declared (VSF TR-10-1 Section 10.1).
struct FormatParameters
{
    std::string_view channel_order;
    bool ipmx{false};
};

/// The next parameter of `parameters`, blanks around it trimmed.
[[nodiscard]] auto next_parameter(std::string_view& parameters) noexcept -> std::string_view
{
    auto parameter = next_field(parameters, ';');
    while (parameter.starts_with(' ')) {
        parameter.remove_prefix(1);
    }
    while (parameter.ends_with(' ')) {
        parameter.remove_suffix(1);
    }
    return parameter;
}

[[nodiscard]] auto format_parameters(std::string_view parameters) noexcept -> FormatParameters
{
    FormatParameters found;
    while (!parameters.empty()) {
        auto value = next_parameter(parameters);
        auto const name = next_field(value, '=');
        bool const first_order = equal_ignoring_case(name, "channel-order") && found.channel_order.empty();
        if (first_order && channel_order_channels(value)) {
            found.channel_order = value;
        }
        found.ipmx = found.ipmx || equal_ignoring_case(name, "IPMX");
    }
    return found;
}

auto parse_direction(std::string_view const name) noexcept -> std::optional<Direction>
{
    if (name == "sendrecv") {
        return Direction::sendrecv;
    }
    if (name == "sendonly") {
        return Direction::sendonly;
    }
    if (name == "recvonly") {
        return Direction::recvonly;
    }
    if (name == "inactive") {
        return Direction::inactive;
    }
    return std::nullopt;
}

class Parser
{
  public:
    auto line(char const type, std::string_view const value) -> statusbar::Status
    {
        if (!seen_version_) {
            if (type != 'v') {
                return statusbar::failure(SdpError::missing_field);
            }
            seen_version_ = true;
            return value == "0" ? statusbar::success() : statusbar::failure(SdpError::unsupported_version);
        }
        switch (type) {
            case 'o':
                seen_origin_ = true;
                return parse_origin(value, session_);
            case 's':
                seen_name_ = true;
                session_.name = value;
                return statusbar::success();
            case 't':
                seen_timing_ = true;
                return statusbar::success();
            case 'i':
                if (!skipping_) {
                    (media_ != nullptr ? media_->information : session_.information) = value;
                }
                return statusbar::success();
            case 'c':
                return connection(value);
            case 'm':
                return media(value);
            case 'a':
                return attribute(value);
            default:
                return statusbar::success();  // b=, k=, r=, z=, ...: nothing a receiver of AES67 needs
        }
    }

    auto finish() -> statusbar::StatusValue<Session>
    {
        if (auto const done = end_media(); !done) {
            return std::unexpected(done.error());
        }
        bool const complete = seen_version_ && seen_origin_ && seen_name_ && seen_timing_;  // RFC 8866 Section 5
        if (!complete) {
            return statusbar::failure(SdpError::missing_field);
        }
        if (session_.media.empty() && unsupported_media_) {
            return statusbar::failure(SdpError::unsupported_encoding);
        }
        for (auto const& m : session_.media) {
            if (!session_.effective_connection(m)) {
                return statusbar::failure(SdpError::missing_field);
            }
        }
        return std::move(session_);
    }

  private:
    auto connection(std::string_view const value) -> statusbar::Status
    {
        if (skipping_) {
            return statusbar::success();
        }
        auto parsed = parse_connection(value);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        (media_ != nullptr ? media_->connection : session_.connection) = *parsed;
        return statusbar::success();
    }

    /// The `m=` line: closes the previous media, and opens an audio one or skips any other.
    auto media(std::string_view rest) -> statusbar::Status
    {
        if (auto const done = end_media(); !done) {
            return done;
        }
        auto const kind = next_field(rest, ' ');
        auto const port = parse_number<uint16_t>(next_port(rest));
        auto const proto = next_field(rest, ' ');
        skipping_ = (kind != "audio") || (proto != "RTP/AVP");
        return skipping_ ? statusbar::success() : begin_audio_media(port, rest);
    }

    /// The port of an `m=` line read from `rest`; a "/<count>" of ports is ignored.
    [[nodiscard]] static auto next_port(std::string_view& rest) noexcept -> std::string_view
    {
        auto port_field = next_field(rest, ' ');
        return next_field(port_field, '/');
    }

    /// Opens an audio media section offering the payload types listed in `rest`.
    auto begin_audio_media(std::optional<uint16_t> const port, std::string_view const rest) -> statusbar::Status
    {
        bool const offered = parse_offered(rest) && (!offered_.empty());
        if ((!offered) || (!port)) {
            return statusbar::failure(SdpError::malformed_line);
        }
        if (session_.media.size() >= Session::MAX_MEDIA) {
            return statusbar::failure(SdpError::too_many_media);
        }
        open_media(*port);
        return statusbar::success();
    }

    /// A new audio media section at `port`, its primary payload type the first offered.
    void open_media(uint16_t const port)
    {
        media_ = &session_.media.emplace_back(Media{.port = port, .payload_type = offered_.front()});
        rtpmap_ = RtpmapResult::other_payload_type;
        formats_.clear();
        parameters_.clear();
    }

    /// The payload types an `m=` line offers, in order of preference (RFC 8866 Section 5.14), into `offered_`;
    /// false when one is not a number up to 127.
    [[nodiscard]] auto parse_offered(std::string_view rest) -> bool
    {
        offered_.clear();
        while (!rest.empty()) {
            auto const payload_type = parse_number<uint8_t>(next_field(rest, ' '));
            if ((!payload_type) || (*payload_type > 127)) {
                return false;
            }
            offered_.push_back(*payload_type);
        }
        return true;
    }

    /// Close the current audio media: kept with a supported rtpmap, dropped if it offers only other
    /// encodings or only static payload types (RFC 3551 Section 6), an error for a dynamic one without rtpmap.
    auto end_media() -> statusbar::Status
    {
        auto* const closing = std::exchange(media_, nullptr);
        if (closing == nullptr) {
            return statusbar::success();
        }
        if (!formats_.empty()) {
            // RFC 8866 Section 5.14: the m= line's order is the order of preference
            auto const rank = [this](PayloadFormat const& f) {
                return std::ranges::find(offered_, f.payload_type) - offered_.begin();
            };
            std::ranges::stable_sort(formats_, {}, rank);
            closing->set_format(formats_.front());
            for (auto const& f : std::span{formats_}.subspan(1)) {
                (void)closing->add_alternative(f);  // beyond the capacity, ignored
            }
            set_primary_parameters(*closing);
            return statusbar::success();
        }
        bool const all_static = std::ranges::all_of(offered_, [](uint8_t const pt) { return pt < 96; });
        if ((rtpmap_ == RtpmapResult::unsupported) || all_static) {
            unsupported_media_ = true;
            session_.media.pop_back();
            return statusbar::success();
        }
        return statusbar::failure(SdpError::missing_field);
    }

    /// The channel order and IPMX declaration the fmtp of `media`'s primary payload type gave, if any.
    void set_primary_parameters(Media& media) const
    {
        auto const it = std::ranges::find(parameters_, media.payload_type, &PayloadParameters::payload_type);
        if (it != parameters_.end()) {
            media.channel_order = it->order;
            media.ipmx = it->ipmx;
        }
    }

    /// An `a=` line's handler, and whether it applies only within a media section.
    struct AttributeHandler
    {
        std::string_view name;
        bool media_only;
        auto (Parser::*parse)(std::string_view) -> statusbar::Status;
    };
    static std::array<AttributeHandler, 12> const ATTRIBUTES;

    /// An `a=` line: a direction, or one of ATTRIBUTES; any other is ignored.
    auto attribute(std::string_view rest) -> statusbar::Status
    {
        if (skipping_) {
            return statusbar::success();
        }
        auto const name = next_field(rest, ':');
        if (auto const direction = parse_direction(name)) {
            (media_ != nullptr ? media_->direction : session_.direction) = direction;
            return statusbar::success();
        }
        auto const* const handler = std::ranges::find(ATTRIBUTES, name, &AttributeHandler::name);
        bool const applies = (handler != ATTRIBUTES.end()) && ((!handler->media_only) || (media_ != nullptr));
        if (!applies) {
            return statusbar::success();
        }
        return (this->*handler->parse)(rest);
    }

    /// `a=ts-refclk:`: every reference kept (RFC 7273 Section 4.8), those beyond ReferenceClocks::MAX as keep_reference() says.
    auto ts_refclk_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto& clocks = media_ != nullptr ? media_->clocks : session_.clocks;
        if (!rest.starts_with("ptp=")) {
            (void)clocks.other.try_push_back(std::string{rest});  // beyond ReferenceClocks::MAX, ignored
            return statusbar::success();
        }
        auto clock = parse_ptp_reference(rest);
        if (!clock) {
            return std::unexpected(clock.error());
        }
        keep_reference(clocks, std::move(*clock));
        return statusbar::success();
    }

    /// `a=mediaclk:`; a level that names both a direct clock and another keeps the direct one.
    auto mediaclk_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto const clock = parse_media_clock(rest);
        if (!clock) {
            return std::unexpected(clock.error());
        }
        auto& slot = media_ != nullptr ? media_->media_clock : session_.media_clock;
        bool const holds_direct = slot && slot->direct_offset;
        if ((!holds_direct) || clock->direct_offset) {
            slot = *clock;
        }
        return statusbar::success();
    }

    /// `a=clock-domain:PTPv2 <domain>`; another clock kind, or a domain out of range, is ignored.
    auto clock_domain_attribute(std::string_view const rest) -> statusbar::Status
    {
        static constexpr std::string_view PTPV2 = "PTPv2 ";
        if (!rest.starts_with(PTPV2)) {
            return statusbar::success();
        }
        auto const domain = parse_number<uint8_t>(rest.substr(PTPV2.size()));
        if (domain && (*domain <= 127)) {
            (media_ != nullptr ? media_->clock_domain : session_.clock_domain) = domain;
        }
        return statusbar::success();
    }

    /// `a=source-filter:` (RFC 4570); exclusions and other address types are ignored.
    auto source_filter_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto const filter = parse_source_filter(rest);
        if (!filter) {
            return std::unexpected(filter.error());
        }
        if (*filter) {
            (media_ != nullptr ? media_->source_filter : session_.source_filter) = *filter;
        }
        return statusbar::success();
    }

    /// `a=rtpmap:`; every offered payload type with a usable rtpmap is kept (the first map of each).
    auto rtpmap_attribute(std::string_view const rest) -> statusbar::Status
    {
        PayloadFormat format;
        auto const result = parse_rtpmap(rest, offered_, format);
        if (!result) {
            return std::unexpected(result.error());
        }
        if (*result == RtpmapResult::applied) {
            add_format(format);
        } else if (*result == RtpmapResult::unsupported) {
            rtpmap_ = *result;
        }
        return statusbar::success();
    }

    /// Keeps `format` unless its payload type already has one.
    void add_format(PayloadFormat const& format)
    {
        if (std::ranges::none_of(formats_, [&](PayloadFormat const& f) { return f.payload_type == format.payload_type; })) {
            formats_.push_back(format);
        }
    }

    /// `a=rtcp:` (RFC 3605).
    auto rtcp_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto rtcp = parse_rtcp(rest);
        if (!rtcp) {
            return std::unexpected(rtcp.error());
        }
        media_->rtcp = *rtcp;
        return statusbar::success();
    }

    /// `a=rtcp-mux` (RFC 5761).
    auto rtcp_mux_attribute(std::string_view /*rest*/) -> statusbar::Status
    {
        media_->rtcp_mux = true;
        return statusbar::success();
    }

    /// One payload type's channel order and IPMX declaration, as its fmtp gives them.
    struct PayloadParameters
    {
        uint8_t payload_type{0};
        std::string order;
        bool ipmx{false};
    };

    /// `a=fmtp:<pt> <parameters>`: an offered payload type's first well-formed channel order (channel_order_channels())
    /// and an IPMX declaration on any of its lines; another parameter, or a malformed order or line, is ignored.
    auto fmtp_attribute(std::string_view rest) -> statusbar::Status
    {
        auto const payload_type = parse_number<uint8_t>(next_field(rest, ' '));
        if ((!payload_type) || (!std::ranges::contains(offered_, *payload_type))) {
            return statusbar::success();
        }
        merge(parameters_for(*payload_type), format_parameters(rest));
        return statusbar::success();
    }

    /// `found` into a payload type's `parameters`: its first channel order kept, IPMX from any line.
    static void merge(PayloadParameters& parameters, FormatParameters const& found)
    {
        parameters.order = parameters.order.empty() ? std::string{found.channel_order} : parameters.order;
        parameters.ipmx = parameters.ipmx || found.ipmx;
    }

    /// The fmtp parameters gathered for `payload_type`, an empty entry when none yet.
    auto parameters_for(uint8_t const payload_type) -> PayloadParameters&
    {
        auto const it = std::ranges::find(parameters_, payload_type, &PayloadParameters::payload_type);
        return it != parameters_.end() ? *it : parameters_.emplace_back(PayloadParameters{.payload_type = payload_type});
    }

    /// `a=ptime:` in milliseconds; 0 is refused.
    auto ptime_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto const ptime = parse_ptime_us(rest);
        if ((!ptime) || (*ptime == 0)) {
            return statusbar::failure(SdpError::malformed_line);
        }
        media_->packet_time_us = *ptime;
        return statusbar::success();
    }

    /// `a=maxptime:` in milliseconds (RFC 8866 Section 6.5); informative, so a malformed one or 0 is ignored.
    auto maxptime_attribute(std::string_view const rest) -> statusbar::Status
    {
        auto const ptime = parse_ptime_us(rest);
        if (ptime && (*ptime != 0)) {
            media_->max_packet_time_us = ptime;
        }
        return statusbar::success();
    }

    /// `a=mid:` (RFC 5888 Section 4): the media's tag when it is a token, else none.
    auto mid_attribute(std::string_view const rest) -> statusbar::Status
    {
        if (detail::is_sdp_token(rest)) {
            media_->mid = rest;
        }
        return statusbar::success();
    }

    /// `a=group:<semantics> <mid>...` (RFC 5888 Section 5), session level: kept while there is room, its tags that are
    /// tokens up to Group::MAX_TAGS; one without a token for its semantics is ignored, as is one at media level.
    auto group_attribute(std::string_view rest) -> statusbar::Status
    {
        Group group{.semantics = std::string{next_field(rest, ' ')}};
        if (media_ != nullptr) {
            return statusbar::success();
        }
        if ((!detail::is_sdp_token(group.semantics)) || (session_.groups.size() >= Session::MAX_GROUPS)) {
            return statusbar::success();
        }
        while (!rest.empty()) {
            auto const tag = next_field(rest, ' ');
            if (detail::is_sdp_token(tag)) {
                (void)group.mids.try_push_back(std::string{tag});  // beyond MAX_TAGS, ignored
            }
        }
        session_.groups.push_back(std::move(group));
        return statusbar::success();
    }

    Session session_;
    Media* media_{nullptr};
    std::vector<PayloadParameters> parameters_;              ///< the current media's, by payload type
    std::vector<uint8_t> offered_;                           ///< the current media's payload types, from its m= line
    RtpmapResult rtpmap_{RtpmapResult::other_payload_type};  ///< unsupported once an offered map is unusable
    std::vector<PayloadFormat> formats_;                     ///< the current media's usable maps
    bool seen_version_{false};
    bool seen_origin_{false};
    bool seen_name_{false};
    bool seen_timing_{false};
    bool skipping_{false};
    bool unsupported_media_{false};
};

std::array<Parser::AttributeHandler, 12> const Parser::ATTRIBUTES{{
    {.name = "ts-refclk", .media_only = false, .parse = &Parser::ts_refclk_attribute},
    {.name = "mediaclk", .media_only = false, .parse = &Parser::mediaclk_attribute},
    {.name = "clock-domain", .media_only = false, .parse = &Parser::clock_domain_attribute},
    {.name = "source-filter", .media_only = false, .parse = &Parser::source_filter_attribute},
    {.name = "rtpmap", .media_only = true, .parse = &Parser::rtpmap_attribute},
    {.name = "rtcp", .media_only = true, .parse = &Parser::rtcp_attribute},
    {.name = "rtcp-mux", .media_only = true, .parse = &Parser::rtcp_mux_attribute},
    {.name = "ptime", .media_only = true, .parse = &Parser::ptime_attribute},
    {.name = "maxptime", .media_only = true, .parse = &Parser::maxptime_attribute},
    {.name = "fmtp", .media_only = true, .parse = &Parser::fmtp_attribute},
    {.name = "mid", .media_only = true, .parse = &Parser::mid_attribute},
    {.name = "group", .media_only = false, .parse = &Parser::group_attribute},
}};

/// Whether `references` name grandmasters alone: at least one, and none `traceable` (RFC 7273 Section 4.8).
[[nodiscard]] auto names_grandmasters_alone(std::span<PtpReference const> const references) noexcept -> bool
{
    auto const named = [](PtpReference const& r) { return r.grandmaster.has_value() && (!r.traceable); };
    return (!references.empty()) && std::ranges::all_of(references, named);
}

}  // namespace

auto PtpReference::same_clock(PtpReference const& other) const noexcept -> bool
{
    return grandmaster && other.grandmaster && (*grandmaster == *other.grandmaster) && (domain == other.domain) &&
        same_protocol(version, other.version);
}

auto duplicated_media(Session const& session) -> statusbar::sg14::inplace_vector<size_t, Group::MAX_TAGS>
{
    statusbar::sg14::inplace_vector<size_t, Group::MAX_TAGS> found;
    auto const* const group =
        std::ranges::find_if(session.groups, [](Group const& g) { return detail::equal_ignoring_case(g.semantics, DUPLICATION); });
    if (group == session.groups.end()) {
        return found;
    }
    for (auto const& tag : group->mids) {
        auto const media = std::ranges::find(session.media, tag, &Media::mid);
        auto const index = static_cast<size_t>(media - session.media.begin());
        if ((media != session.media.end()) && (!std::ranges::contains(found, index))) {
            found.push_back(index);
        }
    }
    if (found.size() < 2) {
        found.clear();  // one copy is no duplication
    }
    return found;
}

auto leg_session(Session const& session, size_t const media) -> Session
{
    auto one = session;
    one.groups = {};
    one.media = {session.media[media]};
    return one;
}

auto related_clocks(std::span<PtpReference const> const a, std::span<PtpReference const> const b) noexcept -> bool
{
    if ((!names_grandmasters_alone(a)) || (!names_grandmasters_alone(b))) {
        return true;
    }
    return std::ranges::any_of(
        a, [b](PtpReference const& x) { return std::ranges::any_of(b, [&x](PtpReference const& y) { return x.same_clock(y); }); });
}

auto same_stream(Session const& session, size_t const a, size_t const b) noexcept -> bool
{
    auto const& x = session.media[a];
    auto const& y = session.media[b];
    bool const timed_alike =
        (x.frames_per_packet() == y.frames_per_packet()) && (session.effective_media_clock(x) == session.effective_media_clock(y));
    return (x.format() == y.format()) && (x.channel_order == y.channel_order) && timed_alike;
}

auto channel_order_channels(std::string_view order) noexcept -> std::optional<uint32_t>
{
    constexpr std::string_view PREFIX = "SMPTE2110.(";
    bool const wrapped = order.starts_with(PREFIX) && order.ends_with(')');
    if ((!wrapped) || order.ends_with(",)")) {
        return std::nullopt;
    }
    auto groups = order.substr(PREFIX.size(), order.size() - PREFIX.size() - 1);
    uint32_t channels = 0;
    do {
        auto const count = group_channels(next_field(groups, ','));
        if (!count) {
            return std::nullopt;
        }
        channels += *count;
    } while (!groups.empty());
    return channels;
}

auto parse(std::string_view text) -> statusbar::StatusValue<Session>
{
    Parser parser;
    while (!text.empty()) {
        auto line = next_field(text, '\n');
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }
        if ((line.size() < 2) || (line[1] != '=')) {
            return statusbar::failure(SdpError::malformed_line);
        }
        if (auto const status = parser.line(line[0], line.substr(2)); !status) {
            return std::unexpected(status.error());
        }
    }
    return parser.finish();
}

auto parse_origin_line(std::string_view const value, Session& session) -> statusbar::Status
{
    Session parsed = session;
    if (auto const status = parse_origin(value, parsed); !status) {
        return status;  // `session` untouched
    }
    session = std::move(parsed);
    return statusbar::success();
}

auto ts_refclk_reference(std::string_view const value) -> PtpReference
{
    if (value.starts_with("ptp=")) {
        if (auto parsed = parse_ptp_reference(value)) {
            return std::move(*parsed);  // a canonical one keeps no text: nothing allocated
        }
    }
    return PtpReference{.version = PtpVersion::other, .text = std::string{value}};
}

}  // namespace padl::sdp
