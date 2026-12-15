/*
 * Copyright 2026 p7cq <707c71@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace util {

// "ETS Root E1" -> "ets-root-e1": lowercase, spaces turned into hyphens.
std::string slug(const std::string &name);

// The form two CNs are compared in: ASCII letters in lowercase, no leading
// or trailing space, one space for a run of them - what RFC 5280 7.1 asks
// of a name comparison, for ASCII. Other bytes are kept as they are.
std::string cn_key(std::string_view cn);

// A file name stem for a comparison key, the same on every filesystem:
// bytes in [a-z0-9._-] as they are, any other as %xx, a leading '.' or '-'
// too. Over app::artifact_stem_max it is cut and ends in '~' and 16 hex
// digits of the SHA-256 of the key; '~' appears in no other stem.
std::string artifact_stem(std::string_view key);

// Parses a dotted IPv4 string into a host-order uint32; nullopt if malformed.
std::optional<uint32_t> parse_ipv4(const std::string &s);

// Parses "<N><s|m|h|d>" (positive integer, single unit, e.g. "30m", "1h") into
// seconds; nullopt if malformed.
std::optional<std::chrono::seconds> parse_duration(const std::string &s);

// DNS host name (RFC 1123): dot-separated labels of [A-Za-z0-9-], 1..63 chars
// each, no leading/trailing hyphen, at most 253 chars. Notably no underscore -
// resolvers reject it, and repository_host goes verbatim into the AIA/CDP URLs.
bool valid_hostname(std::string_view s);

// True if `s` may be a dNSName SAN: a valid_hostname, optionally under one
// leading "*." wildcard label, whose last label is not all digits (RFC 3696
// 2 - which also keeps IPv4 literals out; they belong in an IP SAN).
// dNSName SANs are IA5String (ASCII); IDN hosts must be given in punycode.
bool dns_safe(const std::string &s);

// True if `s` holds an ASCII control character (below 0x20, or 0x7F).
bool has_control(std::string_view s);

// The number of characters in UTF-8 `s`: every byte that is not a
// continuation byte starts one.
std::size_t utf8_chars(std::string_view s);

// True if `s` is non-empty, all printable ASCII (0x21..0x7E) - IA5-safe.
bool ascii_graphic(const std::string &s);

// True if `s` is a printable-ASCII absolute URI: an RFC 3986 scheme
// (ALPHA *( ALPHA / DIGIT / "+" / "-" / "." )) followed by ':' and a
// non-empty remainder. uniformResourceIdentifier SANs are IA5String and
// RFC 5280 requires them absolute; reserved characters and non-ASCII
// must arrive percent-encoded.
bool uri_safe(const std::string &s);

// True if `s` is a valid SPIFFE ID (spiffe://<trust-domain>[/<path>]),
// per the SPIFFE-ID standard: lowercase trust domain of [a-z0-9.-_] with
// no userinfo or port, path segments of [a-zA-Z0-9.-_] that are neither
// empty nor relative modifiers ('.', '..'), no trailing '/', no query or
// fragment, and the length caps in app.h.
bool spiffe_id_safe(const std::string &s);

// Whole days in seconds, for the seconds-based X.509 validity APIs.
constexpr uint32_t days_to_seconds(int days) {
  return static_cast<uint32_t>(days) * 24u * 60u * 60u;
}

} // namespace util
