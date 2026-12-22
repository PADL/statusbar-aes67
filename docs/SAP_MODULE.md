[← back to module index](README.md)

# sap

RFC 2974 Session Announcement Protocol: packet build and parse, `SapAnnouncer` for the
sessions this host sends, and `SapDirectory` / `SapReceiver` for the sessions others
announce, so a receiver can subscribe to a stream by its session name.

## Overview

Dante and other AES67 devices discover streams by SAP on 239.255.255.255:9875, the
administratively scoped SAP group. `SapAnnouncer` announces each session there on the
first tick and every 30 s after, and sends a deletion when it is withdrawn.
`SapDirectory` is the listening side's session table; it is pure (the caller gives the
time), so it is tested with crafted packets and a fake clock. `SapReceiver` joins the SAP
groups on one interface and feeds the directory, handing each event to a handler. Both
`SapAnnouncer` and `SapReceiver` are `net::Pollable`s for the caller's reactor (control)
thread.

## Key types

- `SapHeader`, `serialize_sap_packet()` / `parse_sap_packet()` and `SapMessage` — the RFC 2974 Section 3 packet: version 1, IPv4 origin, no authentication, encryption or compression; written into a caller's buffer, read through `buffer`.
- `SapAnnouncer` — announces sessions under caller-chosen keys; `announce()`, `withdraw()`, `withdraw_all()`.
- `SapDirectory` — the announced sessions, keyed by `SessionKey`; `handle()` / `handle_packet()` yield `Event`s (`announced`, `deleted`, `timed_out`, `evicted`), `expire()`, `find(name, origin)`.
- `SapReceiver` — the socket and the directory on a reactor; `set_handler()`.
- `origin_line()`, the raw o= line a deletion carries, and `read_origin_line()`, it parsed.
- `SessionKey`, `session_key()`, `subscription_matches()` — a session's identity and the subscription rule.

## Quick example

```cpp
#include "padl/sap/sap_receiver.hpp"

using namespace statusbar;

auto watch(unsigned int interface_index) -> StatusValue<std::unique_ptr<sap::SapReceiver>>
{
    auto receiver = sap::SapReceiver::open(interface_index);
    if (!receiver) {
        return forward_failure(receiver);
    }
    (*receiver)->set_handler([](sap::SapDirectory::Event const& event) {
        if (event.kind == sap::SapDirectory::Kind::announced) {
            // event.entry.session is the new or changed session
        }
    });
    return receiver;  // add it to the reactor
}
```

## Headers

- `padl/sap/sap.hpp` — the module header: the three below.
- `padl/sap/sap_packet.hpp` — `SapHeader`, `serialize_sap_packet()`, `parse_sap_packet()`, `SapMessage`, `origin_line()`.
- `padl/sap/sap_announcer.hpp` — `SapAnnouncer`.
- `padl/sap/sap_receiver.hpp` — `SessionKey`, `read_origin_line()`, `SapDirectory`, `SapReceiver`.
- `padl/sap/sap_test_support.hpp` — `make_sap_packet()`, a packet as a vector, for listeners' tests.

## Dependencies

- **Statusbar modules:** [`sdp`](SDP_MODULE.md), `buffer`, `ieee`, `ip`, `net` (`Pollable`, sockets, group joins), `status`.
- **System / external:** `<vector>`, `<string>`, `<functional>`.

## Notes & caveats

- A changed session is announced again under a new message id hash, with no deletion
  first (RFC 2974 Section 5); the new hash always differs from the old, and is never 0, which
  RFC 2974 reserves for "no hash".
- `SapAnnouncer::open()` binds its socket to the origin, so its packets leave from the
  address their origin field names, which listeners require.
- Each announcement and deletion is sent with its session's TTL (RFC 2974 Section 3): its
  group's `sdp::Connection::effective_ttl()`, the one given or that of the group's scope, or
  `open()`'s `ttl` (32 by default) for a session without a group. One socket sends every
  session, so `send()` sets `IP_MULTICAST_TTL` before each packet.
- `withdraw()` sends the deletion at once, not at the next tick, so a caller shutting
  down may withdraw and close straight away. A deletion carries only the o= line. The
  announcer writes into a buffer of `MAX_SAP_PACKET` octets, so `announce()` refuses a
  description longer than a listener reads (`message_size`), leaving what was announced
  under the key as it was. `serialize_sap_packet()` writes only the version and message type
  bits it is given (`SapHeader::SENT_FLAGS`).
- A session is known by its SDP origin (o= username, session id and address: RFC 8866
  Section 5.2's globally unique identifier). An announcement of a new session, or of a known one
  whose SDP changed (a new o= version, say), is `announced`; an unchanged
  re-announcement only refreshes it.
- `handle_packet()` is given the packet's IP source address, and `admit()` refuses a packet
  whose SAP origin field names another host (RFC 2974 Section 6: the originating source), one
  longer than `MAX_PACKET` (4096 octets: room for a large ST 2110-30 or ST 2022-7
  description sent fragmented; RFC 2974 Section 6 only recommends under 1 KB), or one that is not
  SAP. `SapReceiver` reads with `recvfrom()` into a buffer one octet longer and counts what
  `admit()` refuses in `dropped()`, so an announcement from the wrong host shows.
- A deletion counts only from the SAP origin that announced the session, and not for an
  older version than the one announced: a sender that deleted a session before
  announcing its change, and a late copy of that deletion, must not remove it. A deletion
  without an o= line names the announcement by origin and message id hash (RFC 2974 Section 5);
  an o= line that does not read names nothing.
- A re-announcement likewise counts only from the announcing origin, whatever its
  version: a device whose version counter restarted is read at once.
- Timeout: RFC 2974 Section 3.1 says ten of the sender's intervals or an hour, whichever is
  more. A source that is gone should show as gone within minutes, so the timeout is fixed,
  by default 15 minutes: two of the RFC's slowest starting intervals (300 s, plus up to a
  third of jitter), and thirty of AES67 devices' usual 30 s.
- Compressed and encrypted packets, payload types other than `application/sdp` (compared
  case-insensitively), and SDP the parser refuses are ignored (`sdp::parse()` reads at most
  `Session::MAX_MEDIA` audio sections). Once `MAX_SESSIONS` are known, a new session
  evicts the one announced least recently, and an origin holding `MAX_SESSIONS_PER_ORIGIN`
  (128) evicts its own, so one host cannot flood out the others' sessions. The announced
  `Event` carries the evicted entry in `evicted`, and `SapReceiver` hands it to its handler
  first as a `Kind::evicted` event.
- `SapReceiver` joins the administratively scoped group (AES67's) first and must succeed
  there; the organisation-local and global groups are best effort. The handler runs
  inside `on_ready()` and `tick()`: it may read `directory()` but must not destroy the
  receiver or replace the handler.
- Fuzzing: `sap_directory_fuzzer` feeds packets through `SapDirectory::handle_packet()` (with
  `sdp::parse()`, `origin_line()`, `read_origin_line()` and `sdp::to_string()` on what parses); its seeds are in
  `fuzz/seeds/sap_directory_fuzzer/` (`sap_directory_fuzzer fuzz/seeds/sap_directory_fuzzer`).

## Further reading

- RFC 2974 Section 3, Section 3.1, Section 5, Section 6.
- AES67-2023 Clause 9 — discovery.
- [`sdp`](SDP_MODULE.md) — the payload.
