#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "keyring_dbus.h"

#include <dlfcn.h>

#include <atomic>
#include <cstring>

namespace qi {
namespace {

constexpr const char* kChromiumAppName = "chromium";
constexpr const char* kChromiumKeyName = "Chromium Safe Storage";
constexpr const char* kChromiumKWalletFolder = "Chromium Keys";
constexpr const char* kBlockedMember = "QiBlockedKeyringWrite";

bool StrEq(const char* a, const char* b) noexcept {
  return a && b && std::strcmp(a, b) == 0;
}

bool StartsWith(const char* s, const char* prefix) noexcept {
  if (!s || !prefix) return false;
  return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool IsKWalletDest(const char* dest) noexcept {
  return StrEq(dest, "org.kde.kwalletd") || StrEq(dest, "org.kde.kwalletd5") ||
         StrEq(dest, "org.kde.kwalletd6");
}

bool IsSecretServiceScope(const char* dest, const char* path, const char* iface) noexcept {
  if (StartsWith(path, "/org/freedesktop/secrets")) return true;
  if (StartsWith(iface, "org.freedesktop.Secret.")) return true;
  if (StrEq(dest, "org.freedesktop.secrets")) return true;
  return false;
}

bool IsKWalletScope(const char* dest, const char* path, const char* iface) noexcept {
  if (StrEq(iface, "org.kde.KWallet")) return true;
  if (IsKWalletDest(dest) && StartsWith(path, "/modules/kwalletd")) return true;
  return false;
}

bool IsCommonReadOnlyDbusCall(const char* iface, const char* member) noexcept {
  if (StrEq(iface, "org.freedesktop.DBus.Properties")) {
    return StrEq(member, "Get") || StrEq(member, "GetAll");
  }
  if (StrEq(iface, "org.freedesktop.DBus.Introspectable")) {
    return StrEq(member, "Introspect");
  }
  if (StrEq(iface, "org.freedesktop.DBus.Peer")) {
    return StrEq(member, "Ping") || StrEq(member, "GetMachineId");
  }
  return false;
}

bool IsAllowedSecretServiceReadOnly(const char* iface, const char* member) noexcept {
  if (IsCommonReadOnlyDbusCall(iface, member)) return true;
  if (StrEq(iface, "org.freedesktop.Secret.Service")) {
    return StrEq(member, "OpenSession") || StrEq(member, "ReadAlias") ||
           StrEq(member, "Unlock") || StrEq(member, "GetSecrets");
  }
  if (StrEq(iface, "org.freedesktop.Secret.Session")) {
    return StrEq(member, "Close");
  }
  if (StrEq(iface, "org.freedesktop.Secret.Prompt")) {
    return StrEq(member, "Prompt") || StrEq(member, "Dismiss");
  }
  if (StrEq(iface, "org.freedesktop.Secret.Item")) {
    return StrEq(member, "GetSecret");
  }
  return false;
}

bool IsAllowedKWalletReadOnly(const char* iface, const char* member) noexcept {
  if (IsCommonReadOnlyDbusCall(iface, member)) return true;
  if (StrEq(iface, "org.kde.KWallet")) {
    return StrEq(member, "isEnabled") || StrEq(member, "networkWallet") ||
           StrEq(member, "localWallet") || StrEq(member, "open") ||
           StrEq(member, "openAsync") || StrEq(member, "isOpen") ||
           StrEq(member, "close");
  }
  return false;
}

void CopyMessageFlags(DBusMessage* dst, DBusMessage* src) noexcept {
  dbus_message_set_no_reply(dst, dbus_message_get_no_reply(src));
  dbus_message_set_auto_start(dst, dbus_message_get_auto_start(src));
  dbus_message_set_allow_interactive_authorization(
      dst, dbus_message_get_allow_interactive_authorization(src));
}

DBusMessage* MakeBlockedWriteMessage(DBusMessage* orig) noexcept {
  const char* dest = dbus_message_get_destination(orig);
  const char* path = dbus_message_get_path(orig);
  const char* iface = dbus_message_get_interface(orig);
  if (!path) return nullptr;
  // Argument-free call to a non-existent member: strips any secret payload so
  // zero secret bytes touch the wire, while the daemon replies UnknownMethod
  // cleanly on the caller's real DBusPendingCall.
  DBusMessage* blocked = dbus_message_new_method_call(dest, path, iface, kBlockedMember);
  if (!blocked) return nullptr;
  CopyMessageFlags(blocked, orig);
  return blocked;
}

DBusMessage* RewriteSecretSearchItems(DBusMessage* orig,
                                      const char* target_app,
                                      DbusRewriteAction* action_out) noexcept {
  const char* sig = dbus_message_get_signature(orig);
  if (!StrEq(sig, "a{ss}")) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  DBusMessageIter root;
  if (!dbus_message_iter_init(orig, &root) ||
      dbus_message_iter_get_arg_type(&root) != DBUS_TYPE_ARRAY) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  // First pass: check whether application == "chromium" is present.
  bool needs_rewrite = false;
  DBusMessageIter arr;
  dbus_message_iter_recurse(&root, &arr);
  while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter entry;
    dbus_message_iter_recurse(&arr, &entry);
    if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
      const char* k = nullptr;
      dbus_message_iter_get_basic(&entry, &k);
      if (dbus_message_iter_next(&entry) &&
          dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
        const char* v = nullptr;
        dbus_message_iter_get_basic(&entry, &v);
        if (StrEq(k, "application") && StrEq(v, kChromiumAppName)) {
          needs_rewrite = true;
          break;
        }
      }
    }
    dbus_message_iter_next(&arr);
  }

  if (!needs_rewrite) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  const char* dest = dbus_message_get_destination(orig);
  const char* path = dbus_message_get_path(orig);
  const char* iface = dbus_message_get_interface(orig);
  const char* member = dbus_message_get_member(orig);
  DBusMessage* out = dbus_message_new_method_call(dest, path, iface, member);
  if (!out) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  CopyMessageFlags(out, orig);

  DBusMessageIter out_root;
  DBusMessageIter out_arr;
  dbus_message_iter_init_append(out, &out_root);
  if (!dbus_message_iter_open_container(&out_root, DBUS_TYPE_ARRAY, "{ss}", &out_arr)) {
    dbus_message_unref(out);
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  dbus_message_iter_init(orig, &root);
  dbus_message_iter_recurse(&root, &arr);
  bool ok = true;
  while (ok && dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter entry;
    dbus_message_iter_recurse(&arr, &entry);
    const char* k = nullptr;
    const char* v = nullptr;
    if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
      dbus_message_iter_get_basic(&entry, &k);
      if (dbus_message_iter_next(&entry) &&
          dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
        dbus_message_iter_get_basic(&entry, &v);
      }
    }
    if (!k || !v) {
      ok = false;
      break;
    }
    const char* new_v = (StrEq(k, "application") && StrEq(v, kChromiumAppName)) ? target_app : v;
    DBusMessageIter out_entry;
    if (!dbus_message_iter_open_container(&out_arr, DBUS_TYPE_DICT_ENTRY, nullptr, &out_entry) ||
        !dbus_message_iter_append_basic(&out_entry, DBUS_TYPE_STRING, &k) ||
        !dbus_message_iter_append_basic(&out_entry, DBUS_TYPE_STRING, &new_v) ||
        !dbus_message_iter_close_container(&out_arr, &out_entry)) {
      ok = false;
      break;
    }
    dbus_message_iter_next(&arr);
  }

  if (!ok || !dbus_message_iter_close_container(&out_root, &out_arr)) {
    dbus_message_unref(out);
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  if (action_out) *action_out = DbusRewriteAction::Rewritten;
  return out;
}

DBusMessage* RewriteKWalletRead(DBusMessage* orig,
                                const char* target_folder,
                                const char* target_key,
                                bool has_key_arg,
                                DbusRewriteAction* action_out) noexcept {
  const char* expected_sig = has_key_arg ? "isss" : "iss";
  if (!StrEq(dbus_message_get_signature(orig), expected_sig)) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  DBusMessageIter it;
  if (!dbus_message_iter_init(orig, &it) ||
      dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_INT32) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  dbus_int32_t handle = 0;
  dbus_message_iter_get_basic(&it, &handle);

  if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  const char* folder = nullptr;
  dbus_message_iter_get_basic(&it, &folder);

  const char* key = nullptr;
  if (has_key_arg) {
    if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) {
      if (action_out) *action_out = DbusRewriteAction::PassThrough;
      return nullptr;
    }
    dbus_message_iter_get_basic(&it, &key);
  }

  if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  const char* app_id = nullptr;
  dbus_message_iter_get_basic(&it, &app_id);

  const bool rewrite_folder =
      target_folder && target_folder[0] && StrEq(folder, kChromiumKWalletFolder);
  const bool rewrite_key =
      has_key_arg && target_key && target_key[0] && StrEq(key, kChromiumKeyName);
  if (!rewrite_folder && !rewrite_key) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  const char* new_folder = rewrite_folder ? target_folder : folder;
  const char* new_key = rewrite_key ? target_key : key;

  DBusMessage* out = dbus_message_new_method_call(dbus_message_get_destination(orig),
                                                  dbus_message_get_path(orig),
                                                  dbus_message_get_interface(orig),
                                                  dbus_message_get_member(orig));
  if (!out) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  CopyMessageFlags(out, orig);

  DBusMessageIter out_it;
  dbus_message_iter_init_append(out, &out_it);
  bool ok = dbus_message_iter_append_basic(&out_it, DBUS_TYPE_INT32, &handle) &&
            dbus_message_iter_append_basic(&out_it, DBUS_TYPE_STRING, &new_folder);
  if (ok && has_key_arg) {
    ok = dbus_message_iter_append_basic(&out_it, DBUS_TYPE_STRING, &new_key);
  }
  if (ok) {
    ok = dbus_message_iter_append_basic(&out_it, DBUS_TYPE_STRING, &app_id);
  }
  if (!ok) {
    dbus_message_unref(out);
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }

  if (action_out) *action_out = DbusRewriteAction::Rewritten;
  return out;
}

DBusMessage* RewriteWithRawConfig(DBusMessage* msg,
                                  const char* app_name,
                                  const char* key_name,
                                  const char* kwallet_folder,
                                  DbusRewriteAction* action_out) noexcept {
  if (action_out) *action_out = DbusRewriteAction::PassThrough;
  if (!msg || !app_name || !app_name[0] || StrEq(app_name, kChromiumAppName)) {
    return nullptr;
  }
  if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
    return nullptr;
  }

  const char* dest = dbus_message_get_destination(msg);
  const char* path = dbus_message_get_path(msg);
  const char* iface = dbus_message_get_interface(msg);
  const char* member = dbus_message_get_member(msg);
  if (!member) return nullptr;

  // Never touch XDG Secret portal (honors Flatpak/Snap sandbox isolation).
  if (StrEq(dest, "org.freedesktop.portal.Desktop") ||
      StrEq(iface, "org.freedesktop.portal.Secret")) {
    return nullptr;
  }

  // Already rewritten into a blocked sentinel (idempotent across re-entrant PLT calls).
  if (StrEq(member, kBlockedMember)) {
    return nullptr;
  }

  // 1. Freedesktop Secret Service (default-deny for foreign roots).
  if (IsSecretServiceScope(dest, path, iface)) {
    if ((StrEq(iface, "org.freedesktop.Secret.Collection") ||
         StrEq(iface, "org.freedesktop.Secret.Service")) &&
        StrEq(member, "SearchItems")) {
      return RewriteSecretSearchItems(msg, app_name, action_out);
    }
    if (IsAllowedSecretServiceReadOnly(iface, member)) {
      return nullptr;
    }
    DBusMessage* blocked = MakeBlockedWriteMessage(msg);
    if (action_out) *action_out = DbusRewriteAction::Blocked;
    return blocked;
  }

  // 2. KWallet (default-deny for foreign roots).
  if (IsKWalletScope(dest, path, iface)) {
    if (StrEq(iface, "org.kde.KWallet")) {
      if (StrEq(member, "hasFolder")) {
        return RewriteKWalletRead(msg, kwallet_folder, key_name, false, action_out);
      }
      if (StrEq(member, "hasEntry") || StrEq(member, "readPassword")) {
        return RewriteKWalletRead(msg, kwallet_folder, key_name, true, action_out);
      }
    }
    if (IsAllowedKWalletReadOnly(iface, member)) {
      return nullptr;
    }
    DBusMessage* blocked = MakeBlockedWriteMessage(msg);
    if (action_out) *action_out = DbusRewriteAction::Blocked;
    return blocked;
  }

  return nullptr;
}

}  // namespace

DBusMessage* RewriteKeyringDbusMessage(DBusMessage* msg,
                                       const KeyringRemapConfig& cfg,
                                       DbusRewriteAction* action_out) noexcept {
  if (!cfg.active) {
    if (action_out) *action_out = DbusRewriteAction::PassThrough;
    return nullptr;
  }
  return RewriteWithRawConfig(msg,
                              cfg.app_name.c_str(),
                              cfg.key_name.c_str(),
                              cfg.kwallet_folder.c_str(),
                              action_out);
}

}  // namespace qi

#ifdef QI_KEYRING_INTERPOSER

namespace {

using SendFn = dbus_bool_t (*)(DBusConnection*, DBusMessage*, dbus_uint32_t*);
using SendWithReplyFn = dbus_bool_t (*)(DBusConnection*, DBusMessage*, DBusPendingCall**, int);
using SendWithReplyBlockFn = DBusMessage* (*)(DBusConnection*, DBusMessage*, int, DBusError*);

SendFn g_real_send = nullptr;
SendWithReplyFn g_real_send_with_reply = nullptr;
SendWithReplyBlockFn g_real_send_with_reply_and_block = nullptr;

// Fixed-size immutable buffers published via release/acquire atomic gate.
// Zero allocations, zero locks on the D-Bus hot path.
char g_app_name[64] = {};
char g_key_name[128] = {};
char g_kwallet_folder[128] = {};
std::atomic<bool> g_active{false};
thread_local bool g_in_hook = false;
thread_local int g_bypass_depth = 0;

void* ResolveDbusSymbol(const char* name) noexcept {
  void* fn = dlvsym(RTLD_NEXT, name, "LIBDBUS_1_3");
  if (!fn) fn = dlsym(RTLD_NEXT, name);
  if (!fn) {
    void* handle = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_NOLOAD);
    if (!handle) handle = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (handle) {
      fn = dlvsym(handle, name, "LIBDBUS_1_3");
      if (!fn) fn = dlsym(handle, name);
    }
  }
  return fn;
}

__attribute__((constructor)) void InitRealDbusSymbols() noexcept {
  g_real_send = reinterpret_cast<SendFn>(ResolveDbusSymbol("dbus_connection_send"));
  g_real_send_with_reply =
      reinterpret_cast<SendWithReplyFn>(ResolveDbusSymbol("dbus_connection_send_with_reply"));
  g_real_send_with_reply_and_block = reinterpret_cast<SendWithReplyBlockFn>(
      ResolveDbusSymbol("dbus_connection_send_with_reply_and_block"));
}

void CopyBounded(char* dst, size_t cap, const char* src) noexcept {
  if (!cap) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t n = std::strlen(src);
  if (n >= cap) n = cap - 1;
  std::memcpy(dst, src, n);
  dst[n] = '\0';
}

}  // namespace

extern "C" {

__attribute__((visibility("default"))) void qi_keyring_configure(
    const char* app_name,
    const char* key_name,
    const char* kwallet_folder) noexcept {
  // Disable before updating buffers; called single-threaded in RunBrowser()
  // prior to CefInitialize(). On disable, only clear g_active without touching
  // buffers so any in-flight reader on another thread cannot observe a torn write.
  g_active.store(false, std::memory_order_release);
  if (!app_name || !app_name[0] || std::strcmp(app_name, "chromium") == 0) {
    return;
  }
  CopyBounded(g_app_name, sizeof(g_app_name), app_name);
  CopyBounded(g_key_name, sizeof(g_key_name), key_name);
  CopyBounded(g_kwallet_folder, sizeof(g_kwallet_folder), kwallet_folder);
  g_active.store(true, std::memory_order_release);
}

__attribute__((visibility("default"))) int qi_keyring_is_active(void) noexcept {
  return g_active.load(std::memory_order_acquire) ? 1 : 0;
}

__attribute__((visibility("default"))) void qi_keyring_set_thread_bypass(int bypass) noexcept {
  if (bypass) {
    ++g_bypass_depth;
  } else if (g_bypass_depth > 0) {
    --g_bypass_depth;
  }
}

__attribute__((visibility("default"))) dbus_bool_t dbus_connection_send(
    DBusConnection* connection,
    DBusMessage* message,
    dbus_uint32_t* client_serial) noexcept {
  if (!g_real_send) {
    g_real_send = reinterpret_cast<SendFn>(ResolveDbusSymbol("dbus_connection_send"));
    if (!g_real_send) return FALSE;
  }
  // Check atomic g_active first so inactive processes avoid TLS lookup on the hot path.
  if (!g_active.load(std::memory_order_acquire) || g_in_hook || g_bypass_depth > 0) {
    return g_real_send(connection, message, client_serial);
  }
  g_in_hook = true;
  qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
  // Note: when rewritten, libdbus assigns the wire serial to replacement; callers
  // track pending calls / client_serial rather than message's original serial.
  DBusMessage* replacement =
      qi::RewriteWithRawConfig(message, g_app_name, g_key_name, g_kwallet_folder, &act);
  if (act == qi::DbusRewriteAction::Blocked && !replacement) {
    g_in_hook = false;
    return FALSE;  // Fail closed if sentinel allocation failed.
  }
  dbus_bool_t rc = g_real_send(connection, replacement ? replacement : message, client_serial);
  if (replacement) dbus_message_unref(replacement);
  g_in_hook = false;
  return rc;
}

__attribute__((visibility("default"))) dbus_bool_t dbus_connection_send_with_reply(
    DBusConnection* connection,
    DBusMessage* message,
    DBusPendingCall** pending_return,
    int timeout_milliseconds) noexcept {
  if (!g_real_send_with_reply) {
    g_real_send_with_reply =
        reinterpret_cast<SendWithReplyFn>(ResolveDbusSymbol("dbus_connection_send_with_reply"));
    if (!g_real_send_with_reply) return FALSE;
  }
  if (!g_active.load(std::memory_order_acquire) || g_in_hook || g_bypass_depth > 0) {
    return g_real_send_with_reply(connection, message, pending_return, timeout_milliseconds);
  }
  g_in_hook = true;
  qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
  DBusMessage* replacement =
      qi::RewriteWithRawConfig(message, g_app_name, g_key_name, g_kwallet_folder, &act);
  if (act == qi::DbusRewriteAction::Blocked && !replacement) {
    if (pending_return) *pending_return = nullptr;
    g_in_hook = false;
    return FALSE;  // Fail closed if sentinel allocation failed.
  }
  dbus_bool_t rc = g_real_send_with_reply(
      connection, replacement ? replacement : message, pending_return, timeout_milliseconds);
  if (replacement) dbus_message_unref(replacement);
  g_in_hook = false;
  return rc;
}

__attribute__((visibility("default"))) DBusMessage* dbus_connection_send_with_reply_and_block(
    DBusConnection* connection,
    DBusMessage* message,
    int timeout_milliseconds,
    DBusError* error) noexcept {
  if (!g_real_send_with_reply_and_block) {
    g_real_send_with_reply_and_block = reinterpret_cast<SendWithReplyBlockFn>(
        ResolveDbusSymbol("dbus_connection_send_with_reply_and_block"));
    if (!g_real_send_with_reply_and_block) return nullptr;
  }
  if (!g_active.load(std::memory_order_acquire) || g_in_hook || g_bypass_depth > 0) {
    return g_real_send_with_reply_and_block(connection, message, timeout_milliseconds, error);
  }
  g_in_hook = true;
  qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
  DBusMessage* replacement =
      qi::RewriteWithRawConfig(message, g_app_name, g_key_name, g_kwallet_folder, &act);
  if (act == qi::DbusRewriteAction::Blocked && !replacement) {
    if (error && !dbus_error_is_set(error)) {
      dbus_set_error_const(error, DBUS_ERROR_ACCESS_DENIED,
                           "Qi blocked a write to a foreign browser keyring");
    }
    g_in_hook = false;
    return nullptr;  // Fail closed if sentinel allocation failed.
  }
  DBusMessage* reply = g_real_send_with_reply_and_block(
      connection, replacement ? replacement : message, timeout_milliseconds, error);
  if (replacement) dbus_message_unref(replacement);
  g_in_hook = false;
  return reply;
}

}  // extern "C"

#else

extern "C" {
void qi_keyring_configure(const char*, const char*, const char*) noexcept {}
int qi_keyring_is_active(void) noexcept { return 0; }
void qi_keyring_set_thread_bypass(int) noexcept {}
}

#endif  // QI_KEYRING_INTERPOSER
