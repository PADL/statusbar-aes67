// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// libFuzzer harness for ptp::OrdinaryClock with either estimator. The input is a series of actions on a
/// clock: packets, polls and the passing of time. None may crash or overflow, whatever is sent is valid,
/// and the rate of any time that is given is one that TimeMap allows.

#include "padl/ptp/ptp.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace padl::ptp;

namespace {

void require(bool const condition)
{
    if (!condition) {
        std::abort();
    }
}

template <typename Estimator>
void check_sent(OrdinaryClock<Estimator>& clock, OutgoingMessage const& message, int64_t const now)
{
    auto const header = parse_header(message.bytes());
    require(header.has_value());
    require(header && (header->message_length.get() == message.size) && (header->domain.get() == clock.domain()));
    if (message.is_event) {
        clock.sent(now);
    }
}

template <typename Estimator>
void exercise(std::span<uint8_t const> input)
{
    constexpr ClockIdentity SELF{1, 2, 3, 4, 5, 6, 7, 8};
    int64_t now = NS_PER_SECOND;
    OrdinaryClock<Estimator> clock{ClockConfig{.identity = SELF}, now};
    while (input.size() >= 3) {
        now += int64_t{input[1]} * input[1] * 1'000'000;  // up to 65 s
        size_t const size = std::min<size_t>(input[2] % 80, input.size() - 3);
        if ((input[0] % 16) == 0) {
            clock.configure(input[0] >> 7, (input[0] & 0x40) != 0, now);
        } else if ((input[0] % 4) != 0) {
            clock.receive(input.subspan(3, size), now);
        }
        for (int i = 0; i < 4; ++i) {
            if (auto const message = clock.poll(now)) {
                check_sent(clock, *message, now);
            }
        }
        if (auto const time = clock.time(now)) {
            require((time->rate <= TimeMap::MAX_RATE) && (time->rate >= -TimeMap::MAX_RATE));
            (void)time->local_at(time->at(now));
        }
        input = input.subspan(3 + size);
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(uint8_t const* data, size_t size)
{
    std::span<uint8_t const> const input{data, size};
    exercise<AveragingEstimator>(input);
    exercise<EarliestEstimator>(input);
    return 0;
}
