// Pure CEF-free HTML metadata parsing, SSRF-safe URL validation, and non-ACP Agent HTTP
// payload/SSE/concurrency helpers shared by Qi core and qi-tests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace qi {

inline constexpr size_t kMaxAgentSendBodyBytes = 256 * 1024;
inline constexpr size_t kMaxAgentSendParamsBytes = 512 * 1024;
inline constexpr size_t kMaxAgentSendMessages = 256;
inline constexpr size_t kMaxConcurrentAgentCompletions = 4;
inline constexpr size_t kMaxAgentResponseBytes = 4 * 1024 * 1024;
inline constexpr size_t kMaxAgentDeltaBytes = 2 * 1024 * 1024;
inline constexpr size_t kMaxAgentSseLineBytes = 512 * 1024;
inline constexpr size_t kMaxAgentSseEvents = 16384;
inline constexpr size_t kMaxAgentErrorBodyBytes = 16 * 1024;
inline constexpr size_t kMaxAgentErrorMsgBytes = 512;
inline constexpr int kAgentCompletionIdleTimeoutMs = 30000;
inline constexpr int kAgentCompletionTotalTimeoutMs = 90000;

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
// compatible/translated/NAT64, single-label/*.localhost/*.local/*.internal/
// *.localdomain/*.home.arpa/metadata.goog, and non-canonical IPv4 obfuscations).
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

// Validates non-ACP `agent.send` IPC parameters (reqId + JSON object payload bounds).
bool ValidateAgentSendRequest(const std::string& req_id,
                              const std::string& body_json,
                              std::string* error_out = nullptr);

// Returns true if a Chromium net error code indicates a TLS/certificate verification failure.
bool IsChromiumTlsError(int net_error);

// Redacts API keys / auth headers / known provider token prefixes BEFORE stripping control
// chars and truncating to kMaxAgentErrorMsgBytes.
std::string SanitizeAgentErrorMessage(const std::string& raw,
                                      const std::string& secret_key = "");

// Pure CEF-free bounded OpenAI-compatible SSE + JSON response parser.
class AgentSseStreamParser {
 public:
  enum class FeedResult {
    Ok,
    ErrorBodyCapped,
    LimitExceeded,
    RedirectRejected,
  };

  FeedResult Feed(int http_status,
                  const std::string& mime_type,
                  const void* data,
                  size_t len,
                  const std::function<void(const std::string&)>& on_delta,
                  std::string* error_out = nullptr);

  bool Finish(int http_status,
              int net_error,
              bool request_succeeded,
              const std::string& secret_key,
              const std::function<void(const std::string&)>& on_delta,
              std::string* error_out = nullptr);

  void Reset();

  size_t TotalDownloadedBytes() const { return total_bytes_; }
  size_t TotalDeltaBytes() const { return total_delta_bytes_; }
  size_t SseEventCount() const { return sse_events_; }

 private:
  enum class Mode { Unknown, Sse, Json };

  FeedResult ProcessSseLine(std::string line,
                            const std::function<void(const std::string&)>& on_delta,
                            std::string* error_out);

  Mode mode_ = Mode::Unknown;
  int non_2xx_status_ = 0;
  std::string line_buf_;
  std::string raw_;
  std::string error_buf_;
  size_t total_bytes_ = 0;
  size_t total_delta_bytes_ = 0;
  size_t sse_events_ = 0;
  bool got_stream_ = false;
  bool saw_done_ = false;
};

// Thread-safe, ABA-safe, deadlock-free concurrency & per-owner cancellation registry
// for in-flight non-ACP agent HTTP completions.
class AgentCompletionRegistry {
 public:
  explicit AgentCompletionRegistry(size_t max_concurrent = kMaxConcurrentAgentCompletions);

  // Returns monotonic non-zero token on success, or 0 if capacity reached or duplicate active
  // (owner_id, req_id).
  uint64_t TryRegister(uint64_t owner_id,
                       const std::string& req_id,
                       std::function<void()> cancel_fn,
                       std::string* error_out = nullptr);
  bool Unregister(uint64_t token);
  void CancelOwner(uint64_t owner_id);
  void CancelAll();
  size_t ActiveCount() const;

 private:
  struct Entry {
    uint64_t token = 0;
    uint64_t owner_id = 0;
    std::string req_id;
    std::function<void()> cancel_fn;
  };

  size_t max_concurrent_ = kMaxConcurrentAgentCompletions;
  mutable std::mutex mu_;
  uint64_t next_token_ = 1;
  std::vector<Entry> entries_;
};

}  // namespace qi
