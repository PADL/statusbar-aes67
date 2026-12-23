#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// SDP - RFC 8866 session descriptions, the subset AES67 uses: origin, name, IPv4 connection, L16/L24/L32/AM824 audio
/// media, ptime, RFC 7273 clocks, RAVENNA clock-domain, RFC 4570 source filters, the RFC 3605 RTCP port, maxptime and
/// fmtp's channel-order and IPMX, RFC 5888 media grouping (RFC 7104 duplication, SMPTE ST 2110-10 Section 8.5),
/// session-level extension attributes (written only); effective_*() resolve the levels.

#include "padl/sdp/sdp_error.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ip/ip_ipv4_address.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace padl::sdp {

/// The encodings carried: AES67 linear PCM (RFC 3551 L16, RFC 3190 L24), L32
/// (32-bit big-endian PCM, a RAVENNA extension: AES67-2023 mandates only L16/L24)
/// and RAVENNA's AES3 transport, AM824 (IEC 61883-6 32-bit subframes, as ST 2110-31).
enum class Encoding : uint8_t
{
    l16,
    l24,
    am824,
    l32,
};

[[nodiscard]] constexpr auto bytes_per_sample(Encoding const encoding) noexcept -> uint32_t
{
    switch (encoding) {
        case Encoding::l16:
            return 2;
        case Encoding::l24:
            return 3;
        case Encoding::am824:
        case Encoding::l32:
            return 4;
    }
    return 0;
}

/// The rtpmap encoding name
[[nodiscard]] constexpr auto encoding_name(Encoding const encoding) noexcept -> char const*
{
    switch (encoding) {
        case Encoding::l16:
            return "L16";
        case Encoding::l24:
            return "L24";
        case Encoding::am824:
            return "AM824";
        case Encoding::l32:
            return "L32";
    }
    return "";
}

/// `c=IN IP4 <address>[/<ttl>]`
struct Connection
{
    /// The TTL of a group given none (RFC 8866 requires one), outside 224.0.0.0/24.
    static constexpr uint8_t DEFAULT_MULTICAST_TTL = 32;
    /// The TTL of a group in the local network control block, 224.0.0.0/24, never forwarded (RFC 5771 Section 4).
    static constexpr uint8_t LINK_LOCAL_MULTICAST_TTL = 1;

    statusbar::ip::IPv4Address address;
    uint8_t ttl{0};  ///< multicast TTL; 0 when absent (unicast, or a sender that left it out)

    /// The TTL for `group` given none: LINK_LOCAL_MULTICAST_TTL in 224.0.0.0/24, else DEFAULT_MULTICAST_TTL.
    [[nodiscard]] static constexpr auto default_ttl_for_group(statusbar::ip::IPv4Address const group) noexcept -> uint8_t
    {
        bool const link_local = group.octet(0) == 224 && group.octet(1) == 0 && group.octet(2) == 0;
        return link_local ? LINK_LOCAL_MULTICAST_TTL : DEFAULT_MULTICAST_TTL;
    }

    /// `ttl`, or default_ttl_for_group(address) where it is 0.
    [[nodiscard]] constexpr auto effective_ttl() const noexcept -> uint8_t
    {
        return ttl != 0 ? ttl : default_ttl_for_group(address);
    }

    auto operator==(Connection const&) const noexcept -> bool = default;
};

/// The PTP versions RFC 7273 Section 4.8 registers, IEEE1588-2019 (as SMPTE ST 2110-10 writes it), and any
/// other `ptp-version-ext` token; IEEE 802.1AS-2011 and -2020 are one gPTP, domain 0 (AES67-2023 Clause 8.2).
enum class PtpVersion : uint8_t
{
    ieee1588_2002,
    ieee1588_2008,
    ieee1588_2019,
    ieee802_1as,  ///< `IEEE802.1AS-2011`; `IEEE802.1AS-2020` reads as it
    other,        ///< read, never written
};

/// The `ptp-version` token written for `version`; empty for other.
[[nodiscard]] constexpr auto ptp_version_name(PtpVersion const version) noexcept -> std::string_view
{
    switch (version) {
        case PtpVersion::ieee1588_2002:
            return "IEEE1588-2002";
        case PtpVersion::ieee1588_2008:
            return "IEEE1588-2008";
        case PtpVersion::ieee1588_2019:
            return "IEEE1588-2019";
        case PtpVersion::ieee802_1as:
            return "IEEE802.1AS-2011";
        case PtpVersion::other:
            break;
    }
    return {};
}

/// `a=ts-refclk:ptp=<version>:<grandmaster>[:<domain>]` or `ptp=<version>:traceable` (RFC 7273 Section 4.8).
/// The domain is read bare, as `domain-nmbr=`, or absent (0), and written bare, except for IEEE 802.1AS,
/// which has none (AES67-2023 Clause 8.2); another version, or a bare one, is kept and written as read (`text`).
struct PtpReference
{
    PtpVersion version{PtpVersion::ieee1588_2008};
    std::optional<statusbar::ieee::Eui64> grandmaster;  ///< nullopt when not given, or traceable
    bool traceable{false};
    uint8_t domain{0};  ///< 0-127; always 0 for IEEE 802.1AS
    std::string text;   ///< the value as read ("ptp=..."), for a reference with no canonical form; else empty

    /// The reference naming `grandmaster` in `domain` under `version` (no domain for IEEE 802.1AS).
    [[nodiscard]] static auto naming(
        statusbar::ieee::Eui64 const& grandmaster, uint8_t const domain, PtpVersion const version = PtpVersion::ieee1588_2008)
        -> PtpReference
    {
        return {.version = version, .grandmaster = grandmaster, .domain = version == PtpVersion::ieee802_1as ? uint8_t{0} : domain};
    }

    /// Whether this names the clock `other` does: one grandmaster in one domain, an IEEE 802.1AS reference and an
    /// IEEE 1588-2008/2019 one in domain 0 being the same (AES67-2023 Clause 8.2, Annex D.1). Never for traceable.
    [[nodiscard]] auto same_clock(PtpReference const& other) const noexcept -> bool;

    auto operator==(PtpReference const&) const noexcept -> bool = default;
};

/// The ts-refclk lines of one level, all equivalent (RFC 7273 Section 4.8): up to MAX PTP references (those that can
/// name a clock kept first) and up to MAX of other sources, kept as read.
struct ReferenceClocks
{
    static constexpr size_t MAX = 4;

    statusbar::sg14::inplace_vector<PtpReference, MAX> ptp;
    statusbar::sg14::inplace_vector<std::string, MAX> other;  ///< `localmac=...`, `ntp=...`, ...: the values as read

    /// A level naming `reference` alone; none when nullopt.
    [[nodiscard]] static auto of(std::optional<PtpReference> const& reference) -> ReferenceClocks
    {
        ReferenceClocks clocks;
        if (reference) {
            clocks.ptp.push_back(*reference);
        }
        return clocks;
    }

    /// Whether the level gives any ts-refclk at all.
    [[nodiscard]] auto given() const noexcept -> bool { return !ptp.empty() || !other.empty(); }

    auto operator==(ReferenceClocks const&) const noexcept -> bool = default;
};

/// `a=source-filter: incl IN IP4 <destination> <source>` (RFC 4570), first source
struct SourceFilter
{
    std::optional<statusbar::ip::IPv4Address> destination;  ///< nullopt for `*`: every connection address
    statusbar::ip::IPv4Address source;

    auto operator==(SourceFilter const&) const noexcept -> bool = default;
};

/// The kinds of `a=mediaclk:` told apart (RFC 7273 Section 5).
enum class MediaClockKind : uint8_t
{
    direct,  ///< `direct[=<offset>]`: the reference clock itself, offset
    sender,  ///< `sender`: the sender's own clock, not derived from the reference
    other,   ///< any other kind (`IEEE1722=<stream id>`, ...): read, written as `sender`
};

/// `a=mediaclk:` (RFC 7273 Section 5): `direct[=<offset>]` is the PTP clock itself, offset by `<offset>`
/// (0 when absent); any other kind is a clock not derived from PTP. Media level overrides session.
struct MediaClock
{
    std::optional<uint32_t> direct_offset;  ///< nullopt for a media clock that is not direct
    bool other{false};                      ///< not direct: a kind other than `sender`

    /// `direct=<offset>`.
    [[nodiscard]] static constexpr auto direct(uint32_t const offset = 0) noexcept -> MediaClock
    {
        return MediaClock{.direct_offset = offset};
    }
    /// `sender`.
    [[nodiscard]] static constexpr auto sender() noexcept -> MediaClock { return MediaClock{}; }

    [[nodiscard]] constexpr auto kind() const noexcept -> MediaClockKind
    {
        return direct_offset ? MediaClockKind::direct : other ? MediaClockKind::other : MediaClockKind::sender;
    }

    auto operator==(MediaClock const&) const noexcept -> bool = default;
};

enum class Direction : uint8_t
{
    sendrecv,
    sendonly,
    recvonly,
    inactive,
};

/// `a=rtcp:<port>[ IN IP4 <address>]` (RFC 3605), media level: where the stream's RTCP goes when
/// not to the media's address at its port + 1.
struct RtcpAttribute
{
    uint16_t port{0};
    std::optional<statusbar::ip::IPv4Address> address;  ///< nullopt: the media's connection address

    auto operator==(RtcpAttribute const&) const noexcept -> bool = default;
};

/// One payload type's rtpmap: `a=rtpmap:<pt> <encoding>/<rate>/<channels>`
struct PayloadFormat
{
    uint8_t payload_type{0};
    Encoding encoding{Encoding::l24};
    uint32_t sample_rate{48000};
    uint16_t channels{1};

    auto operator==(PayloadFormat const&) const noexcept -> bool = default;
};

/// One `m=audio <port> RTP/AVP <pt>...` section
struct Media
{
    /// Supported formats a media may offer beside its primary one.
    static constexpr size_t MAX_ALTERNATIVES = 3;

    uint16_t port{0};
    uint8_t payload_type{0};  ///< the primary format: the first on the m= line with a supported rtpmap
    Encoding encoding{Encoding::l24};
    uint32_t sample_rate{48000};
    uint16_t channels{1};
    std::array<PayloadFormat, MAX_ALTERNATIVES> alternatives{};  ///< further offered formats, in m= line order
    uint8_t alternative_count{0};
    uint32_t packet_time_us{1000};               ///< a=ptime; AES67's default is 1 ms
    std::optional<uint32_t> max_packet_time_us;  ///< a=maxptime (RFC 8866 Section 6.5), when given
    std::string information;                     ///< i=
    std::optional<Direction> direction;
    std::optional<Connection> connection;
    ReferenceClocks clocks;  ///< a=ts-refclk
    std::optional<MediaClock> media_clock;
    std::optional<SourceFilter> source_filter;
    std::optional<uint8_t> clock_domain;  ///< a=clock-domain (see Session::effective_clock_domain())
    std::optional<RtcpAttribute> rtcp;    ///< a=rtcp
    bool rtcp_mux{false};                 ///< a=rtcp-mux (RFC 5761) was given; read, never written
    /// The primary format's `a=fmtp:<pt> channel-order=` (ST 2110-30 Section 6.2.2), e.g. "SMPTE2110.(ST)": read and
    /// written only in the form channel_order_channels() counts; empty when absent.
    std::string channel_order;
    /// The primary format's fmtp declares `IPMX` (VSF TR-10-1 Section 10.1): read, and written as that fmtp's last parameter.
    bool ipmx{false};
    /// `a=mid:` (RFC 5888 Section 4), the tag a Group names this media by; empty when absent. A tag that is not a token
    /// is neither read nor written.
    std::string mid;

    /// The primary format.
    [[nodiscard]] constexpr auto format() const noexcept -> PayloadFormat
    {
        return {.payload_type = payload_type, .encoding = encoding, .sample_rate = sample_rate, .channels = channels};
    }

    /// Make `f` the primary format (its alternatives are unchanged).
    constexpr void set_format(PayloadFormat const& f) noexcept
    {
        payload_type = f.payload_type;
        encoding = f.encoding;
        sample_rate = f.sample_rate;
        channels = f.channels;
    }

    /// The offered formats other than the primary one.
    [[nodiscard]] constexpr auto other_formats() const noexcept -> std::span<PayloadFormat const>
    {
        return std::span{alternatives}.first(std::min<size_t>(alternative_count, MAX_ALTERNATIVES));
    }

    /// Add a format offered beside the primary one; false if there is no room.
    [[nodiscard]] constexpr auto add_alternative(PayloadFormat const& f) noexcept -> bool
    {
        if (alternative_count >= MAX_ALTERNATIVES) {
            return false;
        }
        alternatives[alternative_count++] = f;
        return true;
    }

    /// Make the first offered format with `encoding` the primary one, swapping it
    /// with the old primary; false, and unchanged, if none is offered.
    [[nodiscard]] constexpr auto prefer(Encoding const wanted) noexcept -> bool
    {
        if (encoding == wanted) {
            return true;
        }
        for (auto& alternative : std::span{alternatives}.first(other_formats().size())) {
            if (alternative.encoding == wanted) {
                auto const primary = format();
                set_format(alternative);
                alternative = primary;
                return true;
            }
        }
        return false;
    }

    /// Bytes in one frame: one sample of every channel.
    [[nodiscard]] constexpr auto frame_bytes() const noexcept -> uint32_t { return channels * bytes_per_sample(encoding); }

    /// Frames in one packet, from ptime rounded to whole frames (a sender may
    /// write 125 us as 0.12).
    [[nodiscard]] constexpr auto frames_per_packet() const noexcept -> uint32_t
    {
        return static_cast<uint32_t>(((uint64_t{packet_time_us} * sample_rate) + 500'000) / 1'000'000);
    }

    auto operator==(Media const&) const noexcept -> bool = default;
};

/// The attribute names this module writes or parse() reads, and those AES67, RAVENNA and ST 2022-7 senders give beside
/// them (framecount, mid, group, ssrc): an Attribute with one of these names, in any case, is not written, so an
/// extension never overrides the session's own attributes.
inline constexpr std::array<std::string_view, 19> RESERVED_ATTRIBUTES{
    "sendrecv",  "sendonly",      "recvonly", "inactive", "ts-refclk", "mediaclk", "clock-domain",
    "sync-time", "source-filter", "rtpmap",   "rtcp",     "rtcp-mux",  "ptime",    "maxptime",
    "fmtp",      "framecount",    "mid",      "group",    "ssrc",
};

/// Whether `name` is one of RESERVED_ATTRIBUTES, compared without regard to case.
[[nodiscard]] auto is_reserved_attribute(std::string_view name) noexcept -> bool;

/// `a=<name>:<value>` (RFC 8866 Section 5.13), or `a=<name>` without a value: a session-level attribute this module
/// does not interpret, such as an `x-` extension. Written, never read: parse() ignores attributes it does not know.
struct Attribute
{
    std::string name;   ///< an RFC 8866 Section 9 token, not reserved; to_string() leaves out any other
    std::string value;  ///< written as a byte-string (NUL dropped, CR and LF as spaces); empty: the property form, `a=<name>`

    auto operator==(Attribute const&) const noexcept -> bool = default;
};

/// `a=group:<semantics> <mid>...` (RFC 5888 Section 5), session level: media sections, named by their `a=mid` tags,
/// that belong together. A tag that is not a token, or beyond MAX_TAGS, is neither read nor written.
struct Group
{
    static constexpr size_t MAX_TAGS = 16;

    std::string semantics;  ///< a token: DUPLICATION for RFC 7104's
    statusbar::sg14::inplace_vector<std::string, MAX_TAGS> mids;

    auto operator==(Group const&) const noexcept -> bool = default;
};

/// RFC 7104 Section 3's semantics: the grouped media are one RTP stream sent more than once (SMPTE ST 2022-7).
inline constexpr std::string_view DUPLICATION = "DUP";
/// The tags a duplicated stream's two media sections carry, as SMPTE ST 2110-10 Annex B writes them.
inline constexpr std::string_view PRIMARY_TAG = "primary";
inline constexpr std::string_view SECONDARY_TAG = "secondary";

/// A session description
struct Session
{
    /// The most audio media sections parse() reads; a description with more fails too_many_media.
    static constexpr size_t MAX_MEDIA = 16;
    /// The most groups parse() reads; further ones are ignored.
    static constexpr size_t MAX_GROUPS = 4;

    std::string username{"-"};
    uint64_t session_id{0};
    uint64_t session_version{0};
    std::string origin_address{"0.0.0.0"};  ///< o= unicast-address: an IPv4 literal or a host name
    std::string name{"-"};                  ///< s=; RFC 8866 requires one, "-" when there is nothing to say
    std::string information;
    std::optional<Direction> direction;
    std::optional<Connection> connection;
    ReferenceClocks clocks;  ///< a=ts-refclk
    std::optional<MediaClock> media_clock;
    std::optional<SourceFilter> source_filter;
    std::optional<uint8_t> clock_domain;                        ///< a=clock-domain (see effective_clock_domain())
    statusbar::sg14::inplace_vector<Group, MAX_GROUPS> groups;  ///< a=group, session level only, in order
    std::vector<Attribute> attributes;  ///< written after the other session attributes, in order; parse() leaves it empty
    std::vector<Media> media;

    [[nodiscard]] auto effective_direction(Media const& m) const noexcept -> Direction
    {
        return m.direction.value_or(direction.value_or(Direction::sendrecv));
    }
    [[nodiscard]] auto effective_connection(Media const& m) const noexcept -> std::optional<Connection>
    {
        return m.connection ? m.connection : connection;
    }
    /// The ts-refclk PTP references in force for `m`: the media level's when it gives any ts-refclk, else the
    /// session's (RFC 7273 Section 4.8); empty when the level in force names no PTP clock.
    [[nodiscard]] auto effective_clocks(Media const& m) const noexcept -> std::span<PtpReference const>
    {
        return effective_references(m).ptp;
    }
    /// Every ts-refclk in force for `m`, of any source: the media level's when it gives any, else the session's.
    [[nodiscard]] auto effective_references(Media const& m) const noexcept -> ReferenceClocks const&
    {
        return m.clocks.given() ? m.clocks : clocks;
    }
    /// Whether one of `m`'s references (effective_clocks()) names the clock `reference` does (PtpReference::same_clock()).
    [[nodiscard]] auto names_clock(Media const& m, PtpReference const& reference) const noexcept -> bool
    {
        return std::ranges::any_of(effective_clocks(m), [&](PtpReference const& r) { return r.same_clock(reference); });
    }
    [[nodiscard]] auto effective_source_filter(Media const& m) const noexcept -> std::optional<SourceFilter>
    {
        return m.source_filter ? m.source_filter : source_filter;
    }
    /// `a=clock-domain:PTPv2 <domain>` in force for `m` (media level over session level), as
    /// RAVENNA and Dante write beside ts-refclk; it duplicates PtpReference::domain, and writers set both.
    [[nodiscard]] auto effective_clock_domain(Media const& m) const noexcept -> std::optional<uint8_t>
    {
        return m.clock_domain ? m.clock_domain : clock_domain;
    }
    /// The media clock in force for `m` (media level over session level), nullopt when none is given.
    [[nodiscard]] auto effective_media_clock(Media const& m) const noexcept -> std::optional<MediaClock>
    {
        return m.media_clock ? m.media_clock : media_clock;
    }
    /// The direct media clock offset in force for `m`, or nullopt when no media
    /// clock was given or the one in force (media level over session level) is
    /// not direct: the stream's timestamps are then not PTP-locked.
    [[nodiscard]] auto effective_media_clock_offset(Media const& m) const noexcept -> std::optional<uint32_t>
    {
        auto const& clock = m.media_clock ? m.media_clock : media_clock;
        return clock ? clock->direct_offset : std::nullopt;
    }

    auto operator==(Session const&) const -> bool = default;
};

/// The channels an ST 2110-30 Section 6.2.2 channel order names ("SMPTE2110.(51,ST)" is 8): the sum of its groups,
/// M 1, DM, ST and LtRt 2, 51 6, 71 8, 222 24, SGRP 4, Unn nn (01-64); nullopt for any other form.
[[nodiscard]] auto channel_order_channels(std::string_view order) noexcept -> std::optional<uint32_t>;

/// The media one stream is sent on more than once (RFC 7104): the indices into `session.media` of the first DUPLICATION
/// group's tags, in its order, each the first media with that mid; empty unless two or more name media read.
[[nodiscard]] auto duplicated_media(Session const& session) -> statusbar::sg14::inplace_vector<size_t, Group::MAX_TAGS>;

/// `session` with media `media` alone and no group: one leg of a duplicated session (RFC 7104), as a single-leg receiver
/// or sender reads it. `media` must index `session.media`.
[[nodiscard]] auto leg_session(Session const& session, size_t media) -> Session;

/// Whether `references` name grandmasters alone: at least one, and none `traceable` (RFC 7273 Section 4.8).
[[nodiscard]] auto names_grandmasters_alone(std::span<PtpReference const> references) noexcept -> bool;

/// Whether two legs' ts-refclk references may name one timeline (SMPTE ST 2110-10 Section 8.2): false only when both
/// name grandmasters alone and no two name the same clock. A leg naming no PTP clock, or `traceable`, is left to the
/// receiver's check of its own network's grandmaster.
[[nodiscard]] auto related_clocks(std::span<PtpReference const> a, std::span<PtpReference const> b) noexcept -> bool;

/// Whether media `a` and `b` of `session` describe one stream (SMPTE ST 2022-7 Clause 6): one format, channel order,
/// frames per packet (Media::frames_per_packet(): 0.12 and 0.125 ms alike) and media clock. Both must index
/// `session.media`.
[[nodiscard]] auto same_stream(Session const& session, size_t a, size_t b) noexcept -> bool;

/// One SMPTE ST 2110-10 Section 8.5 description of `primary` and `secondary`, the first media of each tagged PRIMARY_TAG
/// and SECONDARY_TAG and grouped DUPLICATION; with only one leg's media, that leg's session. `primary`'s origin and
/// version: the caller moves the primary's version on a change of either (SDP_MODULE.md, "Grouping").
[[nodiscard]] auto duplicated_session(Session const& primary, Session const& secondary) -> Session;

/// Parse a session description (CRLF or LF). Fails without v=0, an IN IP4 origin, s=, t= and a
/// connection for every audio media kept; unsupported_encoding when none is kept, missing_field for
/// a dynamic payload type without an rtpmap. The primary format is the first with a supported rtpmap.
[[nodiscard]] auto parse(std::string_view text) -> statusbar::StatusValue<Session>;

/// Read the value of an `o=` line ("<username> <sess-id> <sess-version> IN
/// IP4 <address>") into `session`'s origin fields, as parse() does: for a SAP
/// deletion, which may carry only that line. On failure `session` is unchanged.
[[nodiscard]] auto parse_origin_line(std::string_view value, Session& session) -> statusbar::Status;

/// The clock an `a=ts-refclk:` value (after the colon) names, as parse() reads a `ptp=` one (RFC 7273 Section 4.8);
/// another source (`localmac=`, `ntp=`) or a malformed `ptp=` value names none: PtpVersion::other, kept as `text`.
[[nodiscard]] auto ts_refclk_reference(std::string_view value) -> PtpReference;

/// The text an `a=ts-refclk:` line carries for `clock` ("ptp=IEEE1588-2008:<EUI-64>:<domain>",
/// "ptp=IEEE802.1AS-2011:<EUI-64>" or "ptp=<version>:traceable"), as to_string() writes it; a reference with no
/// canonical form (another version, no grandmaster) as read (`text`); empty when it has neither.
[[nodiscard]] auto ts_refclk_value(PtpReference const& clock) -> std::string;

/// The `a=ts-refclk:` value naming the sender's own clock by `mac` (RFC 7273 Section 4.8): "localmac=00-20-FC-32-2F-40".
[[nodiscard]] auto localmac_value(statusbar::ieee::Eui48 const& mac) -> std::string;

/// Every `a=ts-refclk:` value `clocks` gives, as to_string() writes them, space separated; "no ts-refclk" for none.
[[nodiscard]] auto ts_refclk_text(ReferenceClocks const& clocks) -> std::string;

/// The text an `a=mediaclk:` line carries for `clock` ("direct=<offset>", else "sender").
[[nodiscard]] auto media_clock_value(MediaClock const& clock) -> std::string;

/// Write a session description, CRLF line endings, fields in RFC 8866 order, sanitised so the
/// output always parses: a PtpReference with neither grandmaster nor traceable, a unicast connection's TTL and an
/// Attribute whose name is not a token or is reserved are not written. Every media should have an effective connection.
[[nodiscard]] auto to_string(Session const& session) -> std::string;

}  // namespace padl::sdp
