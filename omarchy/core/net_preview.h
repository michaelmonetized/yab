#pragma once

#include "net_preview_parse.h"

#include <cstdint>
#include <functional>
#include <string>

#include "include/cef_request_context.h"

namespace qi {

// Fetches lightweight HTML <head> metadata for Yab's Shift+Hover Link Preview Card.
// Runs over Chromium's native CefURLRequest; caps download at 64 KB and caches in memory.
void FetchLinkPreview(const std::string& url,
                      CefRefPtr<CefRequestContext> ctx,
                      std::function<void(const LinkPreviewData&)> callback);

// Streams an OpenAI-compatible chat completion via CefURLRequest.
// API key is injected in C++ and never exposed to JS.
// Returns false synchronously (populating sync_error_out without invoking on_done) if the
// payload, endpoint, env key, or concurrency/duplicate-request gate fails immediately.
bool StartAgentCompletion(uint64_t owner_id,
                          const std::string& request_id,
                          const std::string& body_json,
                          CefRefPtr<CefRequestContext> ctx,
                          std::function<void(const std::string& delta)> on_delta,
                          std::function<void(bool ok, const std::string& error)> on_done,
                          std::string* sync_error_out = nullptr);

// Cancels all in-flight non-ACP completions associated with a QiWindow owner_id.
void CancelAgentCompletionsForOwner(uint64_t owner_id);

// Cancels all in-flight non-ACP completions across all windows (called on shutdown).
void CancelAllAgentCompletions();

}  // namespace qi
