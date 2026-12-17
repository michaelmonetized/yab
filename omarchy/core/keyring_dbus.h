// Process-local D-Bus keyring identity mapper for foreign Chromium-family roots
// (Google Chrome, Chrome Beta, Brave) under CEF's FreedesktopSecretKeyProvider.
//
// Strictly read-only for foreign roots: rewrites read lookups (Secret Service
// SearchItems and KWallet hasFolder/hasEntry/readPassword) and blocks all
// keyring writes so Qi can never overwrite another browser's Safe Storage key.
// Never inspects GetSecrets or replies, and never logs secret values.
#pragma once

#include <dbus/dbus.h>

#include <string>

namespace qi {

struct KeyringRemapConfig {
  std::string app_name;        // e.g. "chrome", "brave"
  std::string key_name;        // e.g. "Chrome Safe Storage", "Brave Safe Storage"
  std::string kwallet_folder;  // e.g. "Chrome Keys", "Brave Keys"
  bool active = false;
};

enum class DbusRewriteAction {
  PassThrough,
  Rewritten,
  Blocked,
};

// Pure D-Bus message rewriter (testable offline in qi-tests without a daemon).
// Returns nullptr for PassThrough (caller sends original msg unchanged).
// Returns a newly allocated DBusMessage* (caller must dbus_message_unref) for
// Rewritten or Blocked.
DBusMessage* RewriteKeyringDbusMessage(DBusMessage* msg,
                                       const KeyringRemapConfig& cfg,
                                       DbusRewriteAction* action_out = nullptr) noexcept;

}  // namespace qi

extern "C" {
// Called once in RunBrowser() (after CefExecuteProcess() < 0, before CefInitialize())
// to activate strictly read-only keyring lookup remapping for a foreign browser root.
// Passing empty/null app_name keeps the interposer in zero-cost pass-through mode.
void qi_keyring_configure(const char* app_name,
                          const char* key_name,
                          const char* kwallet_folder) noexcept;
int qi_keyring_is_active(void) noexcept;
// Thread-local bypass for internal Qi probes (e.g. ProbeKeyringStatus) so
// runtime status checks for inactive roots are never rewritten by the active shim.
void qi_keyring_set_thread_bypass(int bypass) noexcept;
}
