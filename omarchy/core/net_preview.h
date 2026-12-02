#pragma once

#include <functional>
#include <string>

#include "include/cef_request_context.h"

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

// Fetches lightweight HTML <head> metadata for Yab's Shift+Hover Link Preview Card.
// Runs over Chromium's native CefURLRequest; caps download at 64 KB and caches in memory.
void FetchLinkPreview(const std::string& url,
                      CefRefPtr<CefRequestContext> ctx,
                      std::function<void(const LinkPreviewData&)> callback);

// Streams an OpenAI-compatible chat completion via CefURLRequest.
// API key is injected in C++ and never exposed to JS.
void StartAgentCompletion(const std::string& request_id,
                          const std::string& body_json,
                          CefRefPtr<CefRequestContext> ctx,
                          std::function<void(const std::string& delta)> on_delta,
                          std::function<void(bool ok, const std::string& error)> on_done);

}  // namespace qi
