// Pure CEF-free HTML metadata parsing and SSRF-safe URL validation for Link Preview Cards.
#pragma once

#include <cstddef>
#include <string>

namespace qi {

struct LinkPreviewData {
  std::string url;
  std::string title;
  std::string description;
  std::string site_name;
  std::string image;
  bool ok = false;
  std::string ToJson() const;
};

// Returns true iff url is a safe public http:// or https:// URL suitable for
// headless Shift+Hover link preview fetching (rejects non-http(s) schemes,
// control chars/whitespace, backslashes, authority userinfo, loopback,
// unspecified, RFC 1918, CGNAT, link-local/metadata, multicast, IPv6 ULA/mapped/
// compatible/translated/NAT64, single-label/*.localhost/*.local/*.internal,
// and non-canonical IPv4 obfuscations).
bool IsSafeLinkPreviewUrl(const std::string& url);

// Resolves an HTTP 3xx Location header against base_url (handles absolute URLs,
// protocol-relative //host/path, root-relative /path, query-relative ?q, and
// path-relative targets). Returns "" if invalid.
std::string ResolveRedirectUrl(const std::string& base_url, const std::string& location);

// Single-pass HTML entity decoder (named + safe numeric entities, no double-decode)
// with whitespace collapsing.
std::string DecodeHtmlEntities(const std::string& s);

// Truncates UTF-8 string to at most max_bytes without splitting multi-byte sequences.
std::string TruncateUtf8(const std::string& s,
                         size_t max_bytes,
                         const std::string& suffix = "...");

// Parses <title> and OpenGraph/Twitter/standard <meta> tags from an HTML head snippet.
LinkPreviewData ParseHtmlMetadata(const std::string& url, const std::string& html);

}  // namespace qi
