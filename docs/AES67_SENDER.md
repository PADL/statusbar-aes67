[← back to docs index](README.md)

# AES67 senders

How the `aes67` module's `Sender` frames, times and describes a stream; the module overview is
[AES67_MODULE.md](AES67_MODULE.md).

## Sender

- When a packet is due, which run it belongs to and its sequence number and timestamp are a
  `PacketSchedule`'s (the grid, the due rule, the resynchronisation below, a held start, each
  run's SSRC and sequence); the `Sender` keeps the session and SDP, the grandmaster, report
  holds, counters and rendering. `configure()` opens the transport with a `SendPlan`, which names
  the grandmaster known then (`set_grandmaster()`; one learnt later reaches a plan at the next
  `configure()`, as the sender reopens nothing for it). Over a
  frame port ([AES67_TRANSPORTS.md](AES67_TRANSPORTS.md)) the frames are written at their
  indices and the port's own schedule, given the `SendRun`, sends them.
- Packet times (AES67-2023 Clause 7.2): a sender sends any whole number of frames per
  packet whose payload fits `MAX_PAYLOAD`, 1440 octets (Clause 6.3); larger fails
  `packet_too_large`. That covers 125 us, 250 us, 333 us, 1 ms and 4 ms (Clauses 7.2.1 and
  7.2.2; 6, 12, 16, 48 and 192 frames at 48 kHz), 4 ms only for few channels (2 of L24 at
  48 kHz). The packet time is fixed per `configure()`.
- Packets lie on a grid of `frames_per_packet`: packet k carries indices
  `[k * fpp + phase, (k + 1) * fpp + phase)`. Its RTP timestamp is
  `PtpMediaClock::rtp_timestamp(first index, 0)`, so the SDP says `mediaclk:direct=0` and
  receivers on the same grandmaster place every sample exactly.
- The send offset gates sending: a packet goes out on the first tick at
  which its last frame's index is `send_offset()` or more behind the current index. A
  network source delivers frames after their index: an AES67 packet `[n, n + 48)` arrives
  no earlier than `(n + 48) / fs` plus its latency. `default_send_offset()` is one 125 µs
  tick, for a provider whose frames are there by their index (generated, captured
  locally, or placed ahead of time); a receiver then sees the packet about a packet time
  after its RTP timestamp (1.125 ms for 1 ms packets at 48 kHz). The lower the send offset, the
  more of a receiver's latency budget is left (a Dante receiver at its 1 ms setting is
  already late with 1 ms packets), but a provider whose frames land later than that has
  them counted lost; one fed from the network (an AES67 receiver's frames) wants about a
  packet plus two ticks. A changed send offset applies from the next
  tick: a longer one waits, a shorter one catches up, up to `MAX_BURST` packets.
- Send phase stagger: with every 1 ms output on phase 0, all of them send on the same
  tick in eight, and that burst, not the mean load, sets the ceiling. Give the kth sender
  `stagger_phase(format, k)`, (k mod 8) ticks modulo the packet (0, 6, ... 42 frames for
  1 ms at 48 kHz), before `configure()`. The phase adds no latency and leaves the
  timestamps on the index grid.
- The SSRC is random per `configure()`, the sequence starts at a random value and counts
  up, and the marker is never set. `set_fixed_ssrc()`, before `configure()` (refused,
  `Aes67Error::configured`, after), fixes the SSRC instead and numbers from the index: wherever a
  run starts or resynchronises its sequence is `index / frames_per_packet` mod 2^16, counting on by
  one a packet in between, so two senders with the same format, phase and SSRC send identical RTP
  headers on two networks (SMPTE ST 2022-7 Clause 6) or in two devices. A frame port's run carries
  the rule (`SendRun::index_numbered`) and its engine's schedule renumbers as the packet path does.
  A pause keeps the SSRC, and its RTCP session says no BYE until it closes, since the stream
  resumes under it. `stable_ssrc(key)` derives one from a key every copy of the stream shares (a
  pair's slot, or a key two devices are given alike), never one leg's interface or address. A
  random start (RFC 3550 Section 5.1) guards encrypted streams against known-plaintext attack,
  which AES67 does not use.
- Frames the provider does not have (`Supply::missing`) are sent as silence and counted
  lost, or with `set_withhold_missing()` the packet is withheld instead (`Counters::withheld`,
  its sequence number spent): a copy of a stream a 2022-7 receiver merges must never carry
  silence where another copy carries audio (SMPTE ST 2022-7 Clause 7 merges on presence); with no provider (`Supply::none`) silence is sent and nothing is counted. Silence
  is the encoding's (`fill_silence()`): zero bytes for L16/L24/L32, and for AM824 the
  word 0x40000000 per sample (MBLA label, zero sample), since a zero word is IEC 60958
  data. A packet that is not all `Supply::frames` is silence throughout. More
  than `MAX_BURST` packets behind, the sender skips ahead and counts the skipped frames
  lost. After a backward step of the clock it sends nothing until now catches up with
  what it has sent, so no index goes out twice, unless the step exceeds `MAX_BURST`
  packets, when it resynchronises.
- A packet port that gathers its packets' frames elsewhere (`SendPort::gather_from()`) has each
  packet counted sent as its sender hands it over, so packets its run there never sent are
  counted as sent; the frames it found missing are lost (`lost_elsewhere()`).
- Payloads are rendered in place: `tick()` hands the provider the payload span of the
  transport's next TX buffer through `SendPort::send_rendered()`, so the frames are copied
  once, provider to wire buffer. When the transport has no buffer to give (counted
  dropped), the frames are pulled into a staging buffer instead, so a missing pull is
  counted lost all the same; when the transport refuses the packet after rendering, the
  frames were already pulled and the packet is counted dropped without a second pull.
- A sender is in `State::error` while its transport reports `send_error()`, or its frame port
  `FrameSend::error()` (a run the port refused or stopped and will not retry unasked), checked
  every tick and at `pause()`, and returns to ready when it clears.
- `session()` gives origin the transport's interface address, the group with its TTL, the
  encoding, channels, rate and ptime, `ts-refclk:ptp=IEEE1588-2008:<EUI-64>:<domain>` and
  `clock-domain:PTPv2 <domain>` from `set_grandmaster()`, the latter at session level too, where RAVENNA
  defines it (none set: `ts-refclk:localmac=` with
  `Transport::local_mac()`, the sender's own clock, VSF TR-10-1 Section 10.4; `references()`), `mediaclk:direct=0`, a source
  filter naming this host for a multicast group, and `a=recvonly`, as AES67's examples and
  Dante write it. A `Grandmaster` whose `version` is `ieee802_1as` is written
  `ts-refclk:ptp=IEEE802.1AS-2011:<EUI-64>` with no domain and no `clock-domain`
  (AES67-2023 Clause 8.2, Example 3); the IPMX Info Block's `ts-refclk` follows it. A
  `traceable` grandmaster (its timeTraceable flag) adds a second, equivalent line,
  `ts-refclk:ptp=<version>:traceable` (RFC 7273 Section 4.8; AES67-2023 Clause 8.2,
  Example 2), so a receiver on another traceable grandmaster can connect too; the Info
  Block keeps the grandmaster's line.
- Session id and version: a receiver (Dante Controller, say) keys a session on the o=
  session id and origin, so a new id each start leaves stale sessions behind. The id is
  stable across restarts: `set_session_id()`, or by default `stable_session_id()`
  (FNV-1a) of the origin address and the name, so two senders on one host with the same
  name need ids of their own. The version starts at the wall clock's seconds (RFC 8866's
  suggestion, so it grows across restarts too) and goes up by one with each
  `configure()`, grandmaster change (`traceable` included), rename and change of attributes. Ids and versions are kept
  to 63 bits. `continue_from()` carries the id and version (and the send offset, grandmaster, media
  clock, name and attributes) to a replacement sender, so its next `configure()` announces the same
  session one version on. A duplicated session (`sdp::duplicated_session()`) announces the primary's version alone:
  `set_version_leader(&primary)` on the secondary moves the primary's version on with each of the secondary's, so a
  change to the secondary leg alone (its grandmaster, its IPMX declaration) is a new version of the pair. A change
  made to both legs then moves it by two. `continue_from()` does not carry the leader.
- `set_attributes()` gives `session()` session-level attributes the caller interprets (`sdp::Attribute`, such as
  an `x-` extension naming the stream in a control protocol), written after the sender's own, in order.
- `set_st2110(true)` gives `session()` ST 2110-30's form (Section 6.2): the channel order as an fmtp
  (`a=fmtp:<pt> channel-order=`, `channel_order()`: the one set, or undefined groups) and `a=maxptime`, the packet
  time. Off by default, so an AES67 receiver sees AES67's attributes alone. A change, and a channel order changed
  while it is on, bumps the session version.
- While an ipmx `RtcpSession` holds the sender (a `Sender::ReportHold` from `hold_reports()`, which the session owns
  while open; the holds are counted, so one session closing lifts no other's), `session()` declares IPMX in
  the fmtp (`a=fmtp:<pt> IPMX`, after any channel order; VSF TR-10-1 Section 10.1): its SRs then follow Section 8.10.1. The
  declaration appearing or going bumps the session version. Without a session the SDP is AES67's alone.
- A clock domain other than PTP: the caller ticks the sender with the domain's index
  (`PtpMediaClock::index_at(timebase.to_domain(ptp_now))`, `mediaclock::Timebase`), which
  advances 5 to 7 frames a tick at 48 kHz for a domain within 100s of ppm; `tick()` needs no
  change and sends every packet once, 0, 1 or 2 a tick. `set_sender_clock(true)` makes the
  SDP say `mediaclk:sender` (RFC 7273 Section 5) instead of `direct=0`, which would claim the RTP
  timestamps are PTP time; `ts-refclk` and `clock-domain` still name the grandmaster, the
  reference the sender reports are in. Such a stream needs its `RtcpSession` with
  `set_timebase()`: the SR is the only statement of its clock.
- Who accepts a `mediaclk:sender` stream: RAVENNA and IPMX receivers that follow its sender
  reports (their asynchronous case), and a `Receiver` with `set_sender_clock(true)`. Dante
  in AES67 mode expects `direct=0` on its PTP and refuses or drifts; nothing beyond the SDP
  telling the truth prevents it listing the announcement.
