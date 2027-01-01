[← back to module index](README.md)

# ptp

An IEEE 1588-2008 ordinary clock with the end-to-end delay mechanism, over UDP over IPv4:
the PTP that AES67's media profile needs, for devices that have no `ptp4l`. It can follow a
master, be one, and choose between the two.

## Overview

`OrdinaryClock` has neither sockets nor a clock. The caller gives it the packets that come
to ports 319 and 320 with the local time that each arrived, sends what `poll()` returns, and
says when event messages left. In return, `time()` is a `TimeMap` from the caller's local
clock to PTP time, for `mediaclock` to count samples by. It steers nothing.

Local time is a monotonic count of nanoseconds in an `int64_t`. A caller whose timer counts
something else, or wraps, converts and extends it.

How PTP time is worked out from a master's Syncs is the class's template argument:

| Estimator | For | Locks in | Accuracy |
|---|---|---|---|
| `AveragingEstimator` | Timestamps made by hardware or close to it | about a second | about the jitter |
| `EarliestEstimator` | Software timestamps, and networks such as Wi-Fi that delay packets for long | about five seconds on a quiet network, seven or more on another | a small part of the jitter |

## Key types

- `OrdinaryClock<Estimator>` — the clock: `receive()`, `poll()`, `sent()`, `time()`, `configure()`, `restart()`.
- `ClockConfig` — identity, domain, whether it may be a master, and what others rank it by.
- `PortState` — `listening`, `master` or `follower`.
- `TimeMap` — PTP time as a function of local time: `at()`, and `local_at()`, its reverse.
- `AveragingEstimator`, `EarliestEstimator`, and the concept that both meet, `TimeEstimator`.
- `MasterRank`, `CandidateTable` — the data set comparison, and the masters that are not followed.
- `MessageHeader`, `AnnounceMessage`, `TimestampMessage`, `DelayRespMessage` — the wire formats, with `parse_header()` and the rest.

## Quick example

```cpp
#include "padl/ptp/ptp_clock.hpp"

using Clock = padl::ptp::OrdinaryClock<padl::ptp::AveragingEstimator>;

// Called for each packet, and at least every few milliseconds without one.
void run(Clock& clock, Network& network)
{
    while (auto const packet = network.read()) {  // from 224.0.1.129, ports 319 and 320
        clock.receive(packet->bytes, packet->arrival);
    }
    while (auto const message = clock.poll(network.local_time())) {
        auto const departure = network.send(message->bytes(), message->is_event ? padl::ptp::EVENT_PORT : padl::ptp::GENERAL_PORT);
        if (message->is_event && departure) {
            clock.sent(*departure);
        }
    }
    if (auto const time = clock.time(network.local_time())) {
        network.set_media_time(time->at(network.local_time()));
    }
}
```

## Headers

- `padl/ptp/ptp.hpp` — the module header: those below.
- `padl/ptp/ptp_clock.hpp` — `OrdinaryClock`, `ClockConfig`, `PortState`, `OutgoingMessage`.
- `padl/ptp/ptp_estimator.hpp` — the two estimators and their concept.
- `padl/ptp/ptp_time_map.hpp` — `TimeMap`.
- `padl/ptp/ptp_best_master.hpp` — `MasterRank`, `Candidate`, `CandidateTable`.
- `padl/ptp/ptp_message.hpp` — the wire formats, ports and multicast address.
- `padl/ptp/ptp_test_support.hpp` — a simulated network of clocks, for tests.

## Dependencies

- **Statusbar modules:** `buffer`, `ieee`, `seeded_random`, `tsn`.
- **System / external:** none.

## Notes & caveats

- This is not gPTP (IEEE 802.1AS), which Milan uses and `avb`'s `gptp` has: messages with a
  nonzero transportSpecific are ignored. There is no peer delay mechanism, management,
  unicast negotiation or boundary clock.
- On Linux, `ptp4l` with a hardware clock is better; `avb`'s `ptpclient` reads that.
- The path delay of `AveragingEstimator` is an average of the median of the last nine measured, so that
  an answer which a queue held up does not move it. That of `EarliestEstimator` is the least of sixteen.
- The caller sends, so it sets the packets' DSCP and a TTL of 1. AES67-2018 has PTP as EF (46). It also
  corrects its timestamps for any fixed delay between them and the wire.
- Nothing allocates, and all arithmetic is of integers, so that it suits processors without
  an FPU. It is not thread-safe.
- A master is followed from its second Announce within four of its intervals
  (IEEE 1588-2008 Clause 9.3.2.5), and left three intervals after its last. Announce
  intervals of more than 16 s, the longest in the default profile, are read as 1 s. Five candidates
  are kept, the best of those heard, but one that is late with its second Announce gives way.
- Ranking is a single ordering of the data set members, then steps removed, then the
  sender's identity. That is simpler than IEEE 1588-2008 Figures 27 and 28, whose further
  cases are for boundary clocks.
- When its master goes, the clock coasts: `time()` goes on at the rate that was last
  measured, without a limit, and so does this clock's time if it becomes the master. A
  caller that must know looks at `state()`. Lock is lost if the time is stepped, if a master
  that still announces sends no Sync for ten seconds, or on a change of domain.
- A step is believed once three Syncs in a row show it, and fewer are ignored. For
  `EarliestEstimator` a step back needs three seconds of them, as they may only be late, but a
  step forward is believed at once, as no network delivers a Sync early. An error of more than
  2 ms forward, or a third second of one back, loses its lock for that second, and after five
  seconds of either it starts again, at the last rate that was good.
- A Sync and its Follow_Up that come more than half a second apart are not paired, as the master
  may have restarted in between.
- A clock that has settled as the master keeps its own time as a follower-only clock, until a
  master's replaces it, or ten seconds without a Sync from one. A caller that wants no time
  but a master's looks at `state()`.
- As a master it announces itself as a free-running clock of class 248 with priorities of 250 and
  248, so that nearly any other is preferred. Its timescale is announced as
  arbitrary unless `is_ptp_timescale` says that `start_time` is TAI, or the time is that of a master that said so.
- `EarliestEstimator` does not report lock until two round trips have been measured, or eight
  requests have gone unanswered, and it has corrected the map four times. Three are enough on a quiet
  network: one with three Syncs or more in each of the last two seconds, all within 250 us of the map.
- Fuzzing: `ptp_clock_fuzzer` has both kinds of clock receive, poll and be reconfigured.

## Further reading

- IEEE 1588-2008 Clause 9 (the protocol), Clause 11.3 (end-to-end delay), Clause 13 (messages), Annex D (UDP over IPv4).
- AES67-2018 Annex A — the media profile.
- [`mediaclock`](MEDIACLOCK_MODULE.md) — sample indices from PTP time.
