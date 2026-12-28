#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

namespace qi {

inline constexpr size_t kMaxAcpIdBytes = 128;
inline constexpr size_t kMaxAcpModelIdBytes = 256;
inline constexpr size_t kMaxAcpEffortBytes = 64;
inline constexpr size_t kMaxAcpCustomCommandBytes = 1024;
inline constexpr size_t kMaxAcpCustomArgsBytes = 4096;
inline constexpr size_t kMaxAcpCustomArgsCount = 64;
inline constexpr size_t kMaxAcpCustomArgItemBytes = 1024;
inline constexpr size_t kMaxAgentApiKeyBytes = 4096;
inline constexpr size_t kMaxAgentApiKeyCommandBytes = 2048;
inline constexpr int kDefaultAgentApiKeyTimeoutMs = 5000;
inline constexpr size_t kMaxClipboardTextBytes = 1024 * 1024;
inline constexpr int kDefaultClipboardTimeoutMs = 2000;
inline constexpr int kDefaultExternalOpenTimeoutMs = 2000;
inline constexpr size_t kMaxWebUrlBytesLimit = 32768;

struct Config {
  std::string search = "https://duckduckgo.com/?q={}";
  bool sidebar_pinned = true;
  std::string sidebar_mode = "full";  // "full", "icons", "hidden"
  int sidebar_width = 264;
  bool peek_enabled = true;
  bool peek_external_from_pinned = true;
  bool link_preview_cards = true;
  int archive_after_hours = 12;
  bool blocker_enabled = true;
  bool show_sidebar_extensions = true;

  std::string agent_acp_harness;
  std::string agent_acp_model;
  std::string agent_acp_effort;
  std::string agent_acp_custom_command;
  std::string agent_acp_custom_args;
  std::string agent_endpoint = "https://api.openai.com/v1";
  std::string agent_model = "gpt-4o-mini";
  std::string agent_api_key_env = "QI_AGENT_API_KEY";
  std::string agent_api_key_command;
  int agent_max_page_chars = 16000;

  std::string ToJson() const;
};

std::string ConfigFilePath();
Config LoadConfig(const std::string& path = "");
bool SaveConfig(const Config& cfg, const std::string& path = "");
const Config& CurrentConfig();
void UpdateConfig(const Config& cfg);
void ResetConfigForTest();

// URL, favicon, config & path validation helpers (pure C++, CEF-free).
bool IsValidSidebarMode(const std::string& mode);
bool IsValidEnvVarName(const std::string& name);
bool NormalizeWebUrl(const std::string& raw,
                     std::string* out = nullptr,
                     bool allow_userinfo = false);
bool IsSafeWebUrl(const std::string& raw, bool allow_userinfo = false);
std::string SanitizeFaviconUrl(const std::string& raw);
bool NormalizeSearchTemplateUrl(const std::string& raw, std::string* out = nullptr);
bool IsSafeSearchTemplateUrl(const std::string& raw);
bool NormalizeAgentEndpointUrl(const std::string& raw, std::string* out = nullptr);
bool IsSafeAgentEndpointUrl(const std::string& raw);
bool IsLoopbackAgentEndpointUrl(const std::string& raw);
std::string BuildAgentCompletionsUrl(const std::string& raw_endpoint);

bool IsSafeInternalQiUrl(const std::string& raw);
bool IsSafeInternalQiPage(const std::string& raw, const std::string& page_filename);
std::string ExtractInternalQiPageName(const std::string& raw);
bool IsSafeChromeUrl(const std::string& raw);
bool IsSafeAboutUrl(const std::string& raw);
bool IsSafeLocalFileUrl(const std::string& raw, bool allow_spaces = true);
bool IsSafeChromeExtensionUrl(const std::string& raw);
bool NormalizeTabUrl(const std::string& raw, std::string* out = nullptr);
bool NormalizePopupUrl(const std::string& raw, std::string* out = nullptr);

// ACP identifier, custom command/args, and path-component validators (shared across config/acp/shell).
bool HasControlOrInvisibleUnicode(const std::string& s);
// Local filesystem path character validator: rejects NUL, ASCII control chars (<0x20, 0x7f),
// C1 controls (U+0080..U+009F), line/para separators (U+2028..U+2029), and bidi overrides/isolates
// while preserving legitimate filename spaces/joiners (U+00A0, U+202F, U+3000, U+200C, U+200D).
bool HasUnsafePathChars(const std::string& s);
bool HasDotOrDotDotComponent(const std::string& path);
bool IsValidAcpIdentifier(const std::string& raw, size_t max_len = kMaxAcpIdBytes);
bool IsValidAcpModelId(const std::string& raw);
bool IsValidAcpEffort(const std::string& raw);
bool IsDisallowedCustomAcpBinaryName(const std::string& name);
bool NormalizeAcpCustomCommand(const std::string& raw,
                               std::string* normalized_out = nullptr,
                               std::string* error_out = nullptr);
bool IsValidAcpCustomCommand(const std::string& raw);
bool ParseAcpCustomArgs(const std::string& raw,
                        std::vector<std::string>* args_out = nullptr,
                        std::string* error_out = nullptr);
bool IsValidAcpCustomArgs(const std::string& raw);

bool ApplyConfigUpdateJson(const Config& base,
                           const std::string& patch_json,
                           Config* out,
                           std::string* error = nullptr,
                           bool* acp_custom_changed = nullptr);

bool IsAllowedTrackedPath(const std::string& requested_path,
                          const std::vector<std::string>& tracked_paths,
                          std::string* matched_canonical_out = nullptr);

// URL & search helpers
bool LooksLikeUrl(const std::string& input);
std::string NormalizeInputToUrl(const std::string& input, const Config& cfg);
std::string UrlEncode(const std::string& s);

// Secret memory zeroization & RAII wrapper.
void SecureZeroBytes(void* data, size_t len);
void SecureZeroString(std::string* s);

struct SecretString {
  std::string value;
  SecretString() = default;
  explicit SecretString(std::string s) : value(std::move(s)) {}
  SecretString(const SecretString&) = delete;
  SecretString& operator=(const SecretString&) = delete;
  SecretString(SecretString&& other) noexcept : value(std::move(other.value)) {
    other.value.clear();
  }
  SecretString& operator=(SecretString&& other) noexcept {
    if (this != &other) {
      SecureZeroString(&value);
      value = std::move(other.value);
      other.value.clear();
    }
    return *this;
  }
  ~SecretString() { SecureZeroString(&value); }
  bool empty() const { return value.empty(); }
  void Clear() { SecureZeroString(&value); }
};

// Shared sanitized child environment builder (strips dynamic-linker, keyring, WAYLAND_SOCKET,
// shell-hook, and runtime-injection variables while preserving desktop/keyring/user vars and clean PATH).
std::vector<std::string> BuildSanitizedChildEnv(char* const* parent_env,
                                                const std::string& child_path);

// Strict allowlist environment builder for wl-copy (preserves ONLY Wayland/XDG/locale/home/PATH).
std::vector<std::string> BuildSanitizedClipboardChildEnv(char* const* parent_env,
                                                         const std::string& child_path);

// Hardened desktop launcher environment builder for xdg-open: built on BuildSanitizedChildEnv
// and additionally scrubs ambient API keys, secrets, tokens, passwords, and caller-specified keys.
std::vector<std::string> BuildSanitizedDesktopChildEnv(
    char* const* parent_env,
    const std::string& child_path,
    const std::vector<std::string>& extra_strip_keys = {});

bool IsExecutablePathSafe(const std::string& path);
bool IsSafeHomeDir(const std::string& path);
std::string BuildCleanBinarySearchPath(const std::string& search_path_override = "");

enum class ExternalOpenKind {
  FileOnly,
  DirectoryOnly,
};

bool ValidateExternalOpenPath(const std::string& raw_path,
                              ExternalOpenKind kind,
                              std::string* canonical_out = nullptr);

// Double-fork detached process launcher with setsid(), /dev/null stdio, FD-3 O_CLOEXEC exec-error
// pipe, close_range(4..~0), immediate intermediate-child reaping (zero zombies), and bounded exec check.
bool SpawnDetachedProcess(const std::string& exec_path,
                          const std::vector<std::string>& argv,
                          const std::vector<std::string>& env_storage,
                          const std::string& work_dir,
                          int exec_wait_ms = kDefaultExternalOpenTimeoutMs,
                          int* err_out = nullptr);

bool OpenExternalPathHardened(const std::string& raw_path,
                              ExternalOpenKind kind,
                              const std::vector<std::string>& extra_strip_keys = {},
                              const std::string& search_path_override = "",
                              int exec_wait_ms = kDefaultExternalOpenTimeoutMs);

// Snapshot wl-copy executable, strict allowlist env, and safe cwd on the calling (UI) thread
// so background clipboard worker threads never touch environ or mutable global config.
bool PrepareWaylandClipboardInvocation(const std::string& search_path_override,
                                       std::string* exec_path_out,
                                       std::vector<std::string>* env_out,
                                       std::string* work_dir_out);

bool CopyTextToWaylandClipboardPrepared(const std::string& text,
                                        const std::string& exec_path,
                                        const std::vector<std::string>& env_storage,
                                        const std::string& work_dir,
                                        int timeout_ms = kDefaultClipboardTimeoutMs,
                                        const std::atomic<bool>* cancel_flag = nullptr);

bool CopyTextToWaylandClipboard(const std::string& text,
                                int timeout_ms = kDefaultClipboardTimeoutMs,
                                const std::string& search_path_override = "",
                                const std::atomic<bool>* cancel_flag = nullptr);

// CEF-free IPC method-to-sender authorization policy (shared by shell.cc and qi-tests).
enum class UiSenderKind {
  Other,
  Sidebar,
  PeekBar,
  Permission,
  Agent,
  SettingsTab,
  ProfilesTab,
  LibraryTab,
  NewtabTab,
};

bool IsUiRpcAuthorized(const std::string& method, UiSenderKind sender_kind);

// Agent API key validation & resolution (never exposed to JS).
bool IsValidAgentApiKeyCommand(const std::string& raw);
bool NormalizeAndValidateAgentApiKey(const std::string& raw, std::string* out = nullptr);

enum class AgentEnvKeyLookup {
  NotSet,
  Found,
  Invalid,
};
AgentEnvKeyLookup ResolveAgentApiKeyFromEnv(const Config& cfg,
                                            bool plaintext_loopback,
                                            std::string* key_out = nullptr);
std::string ResolveAgentApiKeyCommand(const std::string& command,
                                      int timeout_ms = kDefaultAgentApiKeyTimeoutMs,
                                      const std::atomic<bool>* cancel_flag = nullptr);
std::string ResolveAgentApiKey(const Config& cfg,
                               int timeout_ms = kDefaultAgentApiKeyTimeoutMs,
                               const std::atomic<bool>* cancel_flag = nullptr);
std::string ResolveAgentApiKeyForEndpoint(const Config& cfg,
                                          const std::string& endpoint_url,
                                          int timeout_ms = kDefaultAgentApiKeyTimeoutMs,
                                          const std::atomic<bool>* cancel_flag = nullptr);
// In-process check only (never forks/execs external commands on the UI thread).
bool HasAgentApiKey(const Config& cfg);

}  // namespace qi
