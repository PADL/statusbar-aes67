// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

#include "padl/sap/sap_receiver.hpp"

#include "statusbar/net/net_posix_util.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <system_error>
#include <utility>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace padl::sap {

namespace {

constexpr int64_t EXPIRY_PERIOD_NS = 1'000'000'000;

/// `line` without its LF or CR LF.
[[nodiscard]] auto without_line_ending(std::string_view line) noexcept -> std::string_view
{
    if (line.ends_with('\n')) {
        line.remove_suffix(1);
    }
    if (line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    return line;
}

/// An absent payload type, or the SDP MIME type in any case (MIME types are case-insensitive).
[[nodiscard]] auto is_sdp_payload_type(std::string_view const payload_type) noexcept -> bool
{
    return payload_type.empty() || std::ranges::equal(payload_type, SAP_PAYLOAD_TYPE, [](char const a, char const b) {
               return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
           });
}

/// Whether a deletion names `entry`: from the origin that announced it, by its o= line and not older
/// than what was announced, or without one by message id hash (RFC 2974 Section 5; 0 names nothing).
[[nodiscard]] auto deletion_names(
    SapDirectory::Entry const& entry, SapMessage const& message, std::optional<OriginLine> const& line) noexcept -> bool
{
    if (entry.sap_origin != message.origin) {
        return false;
    }
    if (line) {
        return (entry.key == line->key) && (line->version >= entry.session.session_version);
    }
    return (message.message_id_hash != 0) && (entry.message_id_hash == message.message_id_hash);
}

/// A re-announcement of a known entry, from the origin that announced it: an event when its description changed,
/// whatever its version (RFC 2974 Section 5: a change is a new message id hash).
[[nodiscard]] auto update_entry(SapDirectory::Entry& entry, SapMessage const& message, sdp::Session session, int64_t const now_ns)
    -> std::optional<SapDirectory::Event>
{
    if (message.origin != entry.sap_origin) {
        return std::nullopt;
    }
    entry.last_seen_ns = now_ns;
    entry.message_id_hash = message.message_id_hash;
    if (entry.session == session) {
        return std::nullopt;  // a re-announcement
    }
    entry.session = std::move(session);
    return SapDirectory::Event{.kind = SapDirectory::Kind::announced, .entry = entry};
}

/// Sets SO_REUSEADDR and binds `fd` to `port` on every address.
[[nodiscard]] auto bind_shared(int const fd, uint16_t const port) noexcept -> statusbar::Status
{
    if (auto reuse = statusbar::net::set_reuse_addr(fd); !reuse) {
        return reuse;
    }
    sockaddr_in const address = statusbar::net::ipv4_sockaddr_in(statusbar::ip::IPv4Address{}, port);  // INADDR_ANY
    if (::bind(fd, statusbar::net::sockaddr_cast(address), sizeof(address)) != 0) {
        return statusbar::failure(statusbar::net::errno_code());
    }
    return statusbar::success();
}

/// Joins `groups` on the interface; only the first must succeed.
[[nodiscard]] auto join_groups(
    int const fd, std::span<statusbar::ip::IPv4Address const> const groups, unsigned int const interface_index) noexcept
    -> statusbar::Status
{
    // Only the groups joined here, not every group another socket on the host joined.
    if (auto set = statusbar::net::set_multicast_all(fd, false); !set) {
        return set;
    }
    for (size_t i = 0; i < groups.size(); ++i) {
        if (auto joined = statusbar::net::join_group(fd, groups[i], interface_index); (!joined) && (i == 0)) {
            return statusbar::failure(joined.error());
        }
    }
    return statusbar::success();
}

/// A datagram read: its length and IP source address.
struct Received
{
    size_t length{0};
    statusbar::ip::IPv4Address source;
};

/// Reads one datagram from `fd` into `buffer` without waiting; the errno as an error when none is read.
[[nodiscard]] auto receive_from(int const fd, std::span<uint8_t> const buffer) noexcept -> statusbar::StatusValue<Received>
{
    sockaddr_in from{};
    socklen_t length = sizeof(from);
    auto const n = ::recvfrom(fd, buffer.data(), buffer.size(), MSG_DONTWAIT, statusbar::net::sockaddr_cast(from), &length);
    if (n < 0) {
        return statusbar::failure(statusbar::net::errno_code());
    }
    return Received{.length = static_cast<size_t>(n), .source = statusbar::net::ipv4_endpoint(from).address};
}

}  // namespace

auto session_key(sdp::Session const& session) -> SessionKey
{
    return {.username = session.username, .session_id = session.session_id, .address = session.origin_address};
}

auto read_origin_line(std::string_view const sdp) -> std::optional<OriginLine>
{
    auto const line = without_line_ending(origin_line(sdp));
    sdp::Session session;
    if (line.empty() || (!sdp::parse_origin_line(line.substr(2), session))) {
        return std::nullopt;
    }
    return OriginLine{.key = session_key(session), .version = session.session_version};
}

auto announced_from(
    sdp::Session const& session, statusbar::ip::IPv4Address const& sap_origin, statusbar::ip::IPv4Address const& origin) -> bool
{
    return (sap_origin == origin) || (statusbar::ip::parse_ipv4(session.origin_address) == origin);
}

auto subscription_matches(
    sdp::Session const& session,
    statusbar::ip::IPv4Address const& sap_origin,
    std::string_view const name,
    std::string_view const origin) -> bool
{
    if (session.name != name) {
        return false;
    }
    if (origin.empty() || (session.origin_address == origin)) {
        return true;  // unpinned, or pinned by its o= text (a host name too)
    }
    auto const pinned = statusbar::ip::parse_ipv4(origin);
    return pinned && announced_from(session, sap_origin, *pinned);
}

auto SapDirectory::handle(SapMessage const& message, int64_t const now_ns) -> std::optional<Event>
{
    if (!is_sdp_payload_type(message.payload_type)) {
        return std::nullopt;
    }
    return message.deletion ? handle_deletion(message) : handle_announcement(message, now_ns);
}

auto SapDirectory::deleted_entry(SapMessage const& message) -> std::vector<Entry>::iterator
{
    auto const line = read_origin_line(message.sdp);
    if ((!line) && (!origin_line(message.sdp).empty())) {
        return entries_.end();  // an o= line that does not read names nothing
    }
    return std::ranges::find_if(entries_, [&](Entry const& entry) { return deletion_names(entry, message, line); });
}

auto SapDirectory::handle_deletion(SapMessage const& message) -> std::optional<Event>
{
    auto const it = deleted_entry(message);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return Event{.kind = Kind::deleted, .entry = remove_entry(it)};
}

auto SapDirectory::handle_announcement(SapMessage const& message, int64_t const now_ns) -> std::optional<Event>
{
    auto session = sdp::parse(message.sdp);
    if (!session) {
        return std::nullopt;
    }
    auto key = session_key(*session);
    if (auto const it = std::ranges::find(entries_, key, &Entry::key); it != entries_.end()) {
        return update_entry(*it, message, std::move(*session), now_ns);
    }
    return add_entry(std::move(key), std::move(*session), message, now_ns);
}

auto SapDirectory::add_entry(SessionKey key, sdp::Session session, SapMessage const& message, int64_t const now_ns) -> Event
{
    std::optional<Entry> evicted = make_room(message.origin);
    entries_.push_back(Entry{
        .key = std::move(key),
        .session = std::move(session),
        .sap_origin = message.origin,
        .message_id_hash = message.message_id_hash,
        .last_seen_ns = now_ns,
        .first_seen_ns = now_ns});
    return Event{.kind = Kind::announced, .entry = entries_.back(), .evicted = std::move(evicted)};
}

auto SapDirectory::make_room(statusbar::ip::IPv4Address const& origin) -> std::optional<Entry>
{
    bool const own = static_cast<size_t>(std::ranges::count(entries_, origin, &Entry::sap_origin)) >= MAX_SESSIONS_PER_ORIGIN;
    if ((!own) && (entries_.size() < MAX_SESSIONS)) {
        return std::nullopt;
    }
    // One origin cannot flood out the others' sessions: past its share it replaces its own.
    auto const age = [&](Entry const& e) {
        return own && (e.sap_origin != origin) ? std::numeric_limits<int64_t>::max() : e.last_seen_ns;
    };
    return remove_entry(std::ranges::min_element(entries_, {}, age));
}

auto SapDirectory::remove_entry(std::vector<Entry>::iterator const it) -> Entry
{
    Entry entry = std::move(*it);
    entries_.erase(it);
    return entry;
}

auto SapDirectory::admit(std::span<uint8_t const> const packet, statusbar::ip::IPv4Address const& source)
    -> std::optional<SapMessage>
{
    auto message = packet.size() <= MAX_PACKET ? parse_sap_packet(packet) : std::nullopt;
    if ((!message) || (message->origin != source)) {
        return std::nullopt;
    }
    return std::move(message);
}

auto SapDirectory::handle_packet(
    std::span<uint8_t const> const packet, statusbar::ip::IPv4Address const& source, int64_t const now_ns) -> std::optional<Event>
{
    auto const message = admit(packet, source);
    return message ? handle(*message, now_ns) : std::nullopt;
}

auto SapDirectory::expire(int64_t const now_ns) -> std::vector<Event>
{
    std::vector<Event> events;
    std::erase_if(entries_, [&](Entry& entry) {
        if ((now_ns - entry.last_seen_ns) <= timeout_ns_) {
            return false;
        }
        events.push_back(Event{.kind = Kind::timed_out, .entry = std::move(entry)});
        return true;
    });
    return events;
}

auto SapDirectory::find(std::string_view const name, std::string_view const origin) const -> Entry const*
{
    auto const it = std::ranges::find_if(
        entries_, [&](Entry const& entry) { return subscription_matches(entry.session, entry.sap_origin, name, origin); });
    return it == entries_.end() ? nullptr : &*it;
}

auto SapReceiver::open(
    unsigned int const interface_index,
    std::span<statusbar::ip::IPv4Address const> const groups,
    uint16_t const port,
    int64_t const timeout_ns) -> statusbar::StatusValue<std::unique_ptr<SapReceiver>>
{
    auto fd = statusbar::net::make_udp_socket();
    if (!fd) {
        return statusbar::failure(fd.error());
    }
    if (auto bound = bind_shared(fd->get(), port); !bound) {
        return statusbar::failure(bound.error());
    }
    if (auto joined = join_groups(fd->get(), groups, interface_index); !joined) {
        return statusbar::failure(joined.error());
    }
    return std::make_unique<SapReceiver>(std::move(*fd), timeout_ns);
}

SapReceiver::SapReceiver(statusbar::net::FileDescriptor fd, int64_t const timeout_ns) noexcept
    : fd_{std::move(fd)}
    , directory_{timeout_ns}
{}

void SapReceiver::on_ready(int64_t const now_ns)
{
    // A bounded batch per call: a flood must not hold the reactor.
    static constexpr int MAX_BATCH = 64;
    for (int i = 0; i < MAX_BATCH; ++i) {
        if (!receive_one(now_ns)) {
            return;
        }
    }
}

auto SapReceiver::receive_one(int64_t const now_ns) -> bool
{
    auto const received = receive_from(fd_.get(), buffer_);
    if (!received) {
        return received.error() == std::errc::interrupted;  // else EAGAIN, or an error (recvfrom clears it)
    }
    auto const message = SapDirectory::admit(std::span{buffer_}.first(received->length), received->source);
    if (!message) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    deliver(directory_.handle(*message, now_ns));
    return true;
}

void SapReceiver::deliver(std::optional<SapDirectory::Event> const& event)
{
    if ((!event) || (!handler_)) {
        return;
    }
    if (event->evicted) {
        handler_(SapDirectory::Event{.kind = SapDirectory::Kind::evicted, .entry = *event->evicted});
    }
    handler_(*event);
}

void SapReceiver::tick(int64_t const now_ns)
{
    if (now_ns < next_expiry_ns_) {
        return;
    }
    next_expiry_ns_ = now_ns + EXPIRY_PERIOD_NS;
    for (auto const& event : directory_.expire(now_ns)) {
        if (handler_) {
            handler_(event);
        }
    }
}

}  // namespace padl::sap
