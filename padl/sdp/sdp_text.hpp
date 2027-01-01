#pragma once

// Copyright 2026 PADL Software Pty Ltd
// SPDX-License-Identifier: MIT

/// Text helpers sdp_parser.cpp and sdp_writer.cpp share; internal to the module, so not in sdp.hpp.

#include <algorithm>
#include <cctype>
#include <string_view>

namespace padl::sdp::detail {

/// Whether `a` and `b` are the same text but for the case of their ASCII letters.
[[nodiscard]] inline auto equal_ignoring_case(std::string_view const a, std::string_view const b) noexcept -> bool
{
    return std::ranges::equal(a, b, [](char const x, char const y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

/// A token-char (RFC 8866 Section 9): a visible ASCII character other than `"(),/:;<=>?@[\]`.
[[nodiscard]] constexpr auto is_token_char(char const c) noexcept -> bool
{
    constexpr std::string_view excluded{"\"(),/:;<=>?@[\\]"};
    auto const u = static_cast<unsigned char>(c);
    return (u > ' ') && (u < 0x7F) && (excluded.find(c) == std::string_view::npos);
}

/// Whether `text` is a token (RFC 8866 Section 9), as an attribute name (Section 5.13) and a media's identification
/// tag (RFC 5888 Section 4) must be.
[[nodiscard]] constexpr auto is_sdp_token(std::string_view const text) noexcept -> bool
{
    return (!text.empty()) && std::ranges::all_of(text, is_token_char);
}

}  // namespace padl::sdp::detail
