#include "acp.h"
#include "blocker.h"
#include "config.h"
#include "keyring_dbus.h"
#include "mini_json.h"
#include "net_preview_parse.h"
#include "paths.h"
#include "permissions.h"
#include "profile_compat.h"
#include "qi_features.h"
#include "safety.h"
#include "shortcuts.h"
#include "theme.h"
#include "workspace.h"

#include <dbus/dbus.h>
#include <fcntl.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern char** environ;
namespace fs = std::filesystem;

namespace {

int g_passed = 0;

struct CheckFailure : public std::runtime_error {
  using std::runtime_error::runtime_error;
};

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::ostringstream _oss;                                                          \
      _oss << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " #expr;                   \
      throw CheckFailure(_oss.str());                                                   \
    }                                                                                   \
    ++g_passed;                                                                         \
  } while (0)

struct TestSandbox {
  fs::path root;
  std::vector<pid_t> children;

  TestSandbox() {
    std::string tmpl = "/tmp/qi-profile-test-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* dir = ::mkdtemp(buf.data());
    if (!dir) throw std::runtime_error("mkdtemp failed");
    root = dir;
    fs::create_directories(root / "home" / ".config");
    fs::create_directories(root / "home" / ".local" / "share");
    fs::create_directories(root / "home" / ".local" / "state");
    fs::create_directories(root / "home" / ".cache");
    fs::create_directories(root / "run");
    ::chmod((root / "run").c_str(), 0700);

    ::setenv("HOME", (root / "home").c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", (root / "home" / ".config").c_str(), 1);
    ::setenv("XDG_DATA_HOME", (root / "home" / ".local" / "share").c_str(), 1);
    ::setenv("XDG_STATE_HOME", (root / "home" / ".local" / "state").c_str(), 1);
    ::setenv("XDG_CACHE_HOME", (root / "home" / ".cache").c_str(), 1);
    ::setenv("XDG_RUNTIME_DIR", (root / "run").c_str(), 1);
    ::unsetenv("XDG_CURRENT_DESKTOP");
    ::unsetenv("DESKTOP_SESSION");
    ::unsetenv("DBUS_SESSION_BUS_ADDRESS");
    ::unsetenv("GNOME_KEYRING_CONTROL");
    ::unsetenv("MISE_DATA_DIR");
    ::unsetenv("QI_AGENT_API_KEY");
    ::unsetenv("OMAWEB_AGENT_API_KEY");
    ::unsetenv("OPENAI_API_KEY");
    ::unsetenv("XAI_API_KEY");
    // Scan environ and unset all QI_KEYRING_* variables.
    std::vector<std::string> keyring_vars;
    for (size_t i = 0; environ && environ[i]; ++i) {
      std::string entry(environ[i]);
      if (entry.rfind("QI_KEYRING_", 0) == 0) {
        auto eq = entry.find('=');
        keyring_vars.push_back(eq == std::string::npos ? entry : entry.substr(0, eq));
      }
    }
    for (const auto& k : keyring_vars) ::unsetenv(k.c_str());
  }

  pid_t SpawnSleeper() {
    pid_t pid = ::fork();
    if (pid == 0) {
      ::pause();
      ::_exit(0);
    }
    if (pid > 0) children.push_back(pid);
    return pid;
  }

  void KillChild(pid_t pid) {
    if (pid <= 0) return;
    ::kill(pid, SIGKILL);
    int st = 0;
    ::waitpid(pid, &st, 0);
    for (auto it = children.begin(); it != children.end(); ++it) {
      if (*it == pid) {
        children.erase(it);
        break;
      }
    }
  }

  ~TestSandbox() {
    qi::CleanupSqliteSnapshotCache();
    qi::Workspace::ResetStore();
    qi::ResetConfigForTest();
    qi::ResetSafetyStateForTest();
    qi::ResetBlockedDirsForTest();
    auto remaining = children;
    children.clear();
    for (pid_t pid : remaining) {
      if (pid > 0) {
        ::kill(pid, SIGKILL);
        int st = 0;
        ::waitpid(pid, &st, 0);
      }
    }
    // Restore u+rwx on any 0500 test directories (without following symlinks) before remove_all.
    std::error_code ec;
    if (!root.empty() && fs::exists(root, ec)) {
      ::chmod(root.c_str(), 0700);
      for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied,
                                               ec),
           end;
           !ec && it != end; it.increment(ec)) {
        std::error_code st_ec;
        auto st = fs::symlink_status(it->path(), st_ec);
        if (!st_ec && fs::is_directory(st) && !fs::is_symlink(st)) {
          ::chmod(it->path().c_str(), 0700);
        }
      }
      ec.clear();
      fs::remove_all(root, ec);
    }
  }
};

std::string ReadAllStr(const fs::path& p) {
  std::ifstream in(p);
  return std::string((std::istreambuf_iterator<char>(in)), {});
}

void ExecSql(sqlite3* db, const char* sql) {
  char* err = nullptr;
  int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  if (err) sqlite3_free(err);
  CHECK(rc == SQLITE_OK);
}

void CreateSyntheticCookiesDb(const fs::path& db_path,
                              int schema_ver,
                              int compat_ver,
                              const std::vector<std::pair<int64_t, std::string>>& blobs,
                              bool wal_mode = false) {
  fs::create_directories(db_path.parent_path());
  sqlite3* db = nullptr;
  CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
  if (wal_mode) ExecSql(db, "PRAGMA journal_mode=WAL;");
  ExecSql(db, "CREATE TABLE meta(key LONGVARCHAR NOT NULL UNIQUE PRIMARY KEY, value LONGVARCHAR);");
  ExecSql(db,
          "CREATE TABLE cookies(creation_utc INTEGER NOT NULL, host_key TEXT NOT NULL, "
          "name TEXT NOT NULL, value TEXT NOT NULL, encrypted_value BLOB);");
  {
    sqlite3_stmt* st = nullptr;
    CHECK(sqlite3_prepare_v2(db, "INSERT INTO meta(key,value) VALUES(?1,?2);", -1, &st, nullptr) ==
          SQLITE_OK);
    sqlite3_bind_text(st, 1, "version", -1, SQLITE_STATIC);
    std::string sv = std::to_string(schema_ver);
    sqlite3_bind_text(st, 2, sv.c_str(), -1, SQLITE_TRANSIENT);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_reset(st);
    sqlite3_bind_text(st, 1, "last_compatible_version", -1, SQLITE_STATIC);
    std::string cv = std::to_string(compat_ver);
    sqlite3_bind_text(st, 2, cv.c_str(), -1, SQLITE_TRANSIENT);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
  }
  {
    sqlite3_stmt* st = nullptr;
    CHECK(sqlite3_prepare_v2(
              db,
              "INSERT INTO cookies(creation_utc,host_key,name,value,encrypted_value) "
              "VALUES(?1,'example.test','sid','',?2);",
              -1, &st, nullptr) == SQLITE_OK);
    for (const auto& [ts, blob] : blobs) {
      sqlite3_bind_int64(st, 1, ts);
      if (blob == "__NULL__") {
        sqlite3_bind_null(st, 2);
      } else {
        sqlite3_bind_blob(st, 2, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
      }
      CHECK(sqlite3_step(st) == SQLITE_DONE);
      sqlite3_reset(st);
    }
    sqlite3_finalize(st);
  }
  sqlite3_close(db);
}

DBusMessage* MakeSearchItemsMsg(const char* dest,
                                const char* path,
                                const char* iface,
                                const std::vector<std::pair<std::string, std::string>>& attrs) {
  DBusMessage* m = dbus_message_new_method_call(dest, path, iface, "SearchItems");
  CHECK(m != nullptr);
  DBusMessageIter root, arr;
  dbus_message_iter_init_append(m, &root);
  CHECK(dbus_message_iter_open_container(&root, DBUS_TYPE_ARRAY, "{ss}", &arr));
  for (const auto& [k, v] : attrs) {
    DBusMessageIter ent;
    const char* ks = k.c_str();
    const char* vs = v.c_str();
    CHECK(dbus_message_iter_open_container(&arr, DBUS_TYPE_DICT_ENTRY, nullptr, &ent));
    CHECK(dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &ks));
    CHECK(dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &vs));
    CHECK(dbus_message_iter_close_container(&arr, &ent));
  }
  CHECK(dbus_message_iter_close_container(&root, &arr));
  return m;
}

std::vector<std::pair<std::string, std::string>> ReadSearchItemsAttrs(DBusMessage* m) {
  // Marshal & demarshal roundtrip to prove wire validity!
  dbus_message_set_serial(m, 1);
  char* raw = nullptr;
  int len = 0;
  CHECK(dbus_message_marshal(m, &raw, &len));
  CHECK(raw != nullptr && len > 0);
  DBusError err;
  dbus_error_init(&err);
  DBusMessage* round = dbus_message_demarshal(raw, len, &err);
  dbus_free(raw);
  CHECK(!dbus_error_is_set(&err) && round != nullptr);

  std::vector<std::pair<std::string, std::string>> out;
  DBusMessageIter root, arr;
  CHECK(dbus_message_iter_init(round, &root));
  CHECK(dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY);
  dbus_message_iter_recurse(&root, &arr);
  while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter ent;
    dbus_message_iter_recurse(&arr, &ent);
    const char* k = nullptr;
    const char* v = nullptr;
    dbus_message_iter_get_basic(&ent, &k);
    CHECK(dbus_message_iter_next(&ent));
    dbus_message_iter_get_basic(&ent, &v);
    out.emplace_back(k ? k : "", v ? v : "");
    dbus_message_iter_next(&arr);
  }
  dbus_message_unref(round);
  return out;
}

DBusMessage* MakeKWalletMsg(const char* dest,
                            const char* path,
                            const char* member,
                            dbus_int32_t handle,
                            const std::vector<std::string>& str_args) {
  DBusMessage* m = dbus_message_new_method_call(dest, path, "org.kde.KWallet", member);
  CHECK(m != nullptr);
  DBusMessageIter it;
  dbus_message_iter_init_append(m, &it);
  CHECK(dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &handle));
  for (const auto& s : str_args) {
    const char* cs = s.c_str();
    CHECK(dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &cs));
  }
  return m;
}

std::vector<std::string> ReadKWalletStrings(DBusMessage* m, dbus_int32_t* handle_out) {
  dbus_message_set_serial(m, 1);
  char* raw = nullptr;
  int len = 0;
  CHECK(dbus_message_marshal(m, &raw, &len));
  DBusError err;
  dbus_error_init(&err);
  DBusMessage* round = dbus_message_demarshal(raw, len, &err);
  dbus_free(raw);
  CHECK(!dbus_error_is_set(&err) && round != nullptr);
  DBusMessageIter it;
  CHECK(dbus_message_iter_init(round, &it));
  CHECK(dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32);
  dbus_int32_t h = 0;
  dbus_message_iter_get_basic(&it, &h);
  if (handle_out) *handle_out = h;
  std::vector<std::string> out;
  while (dbus_message_iter_next(&it)) {
    CHECK(dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING);
    const char* s = nullptr;
    dbus_message_iter_get_basic(&it, &s);
    out.emplace_back(s ? s : "");
  }
  dbus_message_unref(round);
  return out;
}

void RunAllTests(TestSandbox& sb) {
  const fs::path tmp = sb.root / "work";
  fs::create_directories(tmp);

  // 1. Theme hex normalization, mixing, luminance & colors.toml parsing
  CHECK(qi::NormalizeHex("0xAABBCC") == "#aabbcc");
  CHECK(qi::NormalizeHex("#abc") == "#aabbcc");
  CHECK(qi::NormalizeHex("#11223344") == "#112233");
  CHECK(qi::NormalizeHex("not-a-color").empty());
  CHECK(qi::LuminanceHex("#000000") < 0.01);
  CHECK(qi::LuminanceHex("#ffffff") > 0.99);
  CHECK(qi::ContrastHex("#ffffff", "#000000") > 20.0);

  {
    std::ofstream out(tmp / "colors.toml");
    out << "mode = \"dark\"\n"
        << "accent = \"#89b4fa\"\n"
        << "background = \"#1e1e2e\"\n"
        << "foreground = \"#cdd6f4\"\n";
  }
  auto theme = qi::LoadThemeFromDir(tmp.string());
  CHECK(theme.dark);
  CHECK(theme.Color("accent") == "#89b4fa");
  CHECK(theme.Color("background") == "#1e1e2e");
  CHECK(!theme.Color("dark_background").empty());
  CHECK(!theme.Color("on_accent").empty());
  CHECK(theme.ToJson().find("#89b4fa") != std::string::npos);

  // Light mode from light.mode marker
  {
    std::ofstream out(tmp / "colors.toml");
    out << "background = \"#eff1f5\"\nforeground = \"#4c4f69\"\n";
    std::ofstream lm(tmp / "light.mode");
    lm << "";
  }
  auto ltheme = qi::LoadThemeFromDir(tmp.string());
  CHECK(!ltheme.dark);

  // 2. Config round-trip preserving comments
  fs::path cfg_path = tmp / "config.toml";
  {
    std::ofstream out(cfg_path);
    out << "# Keep this comment\n"
        << "search = \"https://kagi.com/search?q={}\"\n"
        << "sidebar_width = 280\n";
  }
  auto cfg = qi::LoadConfig(cfg_path.string());
  CHECK(cfg.search == "https://kagi.com/search?q={}");
  CHECK(cfg.sidebar_width == 280);
  cfg.sidebar_width = 300;
  cfg.peek_enabled = false;
  cfg.agent_acp_harness = "codex-acp";
  cfg.agent_acp_model = "gpt-6-luna";
  cfg.agent_acp_effort = "high";
  cfg.agent_acp_custom_command = "/usr/local/bin/custom-acp";
  cfg.agent_acp_custom_args = "--acp --verbose";
  CHECK(qi::SaveConfig(cfg, cfg_path.string()));
  auto cfg2 = qi::LoadConfig(cfg_path.string());
  CHECK(cfg2.sidebar_width == 300);
  CHECK(!cfg2.peek_enabled);
  CHECK(cfg2.agent_acp_harness == "codex-acp");
  CHECK(cfg2.agent_acp_model == "gpt-6-luna");
  CHECK(cfg2.agent_acp_effort == "high");
  CHECK(cfg2.agent_acp_custom_command == "/usr/local/bin/custom-acp");
  CHECK(cfg2.agent_acp_custom_args == "--acp --verbose");
  CHECK(ReadAllStr(cfg_path).find("# Keep this comment") != std::string::npos);

  // 3. URL & search normalization
  CHECK(qi::LooksLikeUrl("github.com"));
  CHECK(qi::LooksLikeUrl("localhost:3000"));
  CHECK(qi::LooksLikeUrl("chrome://extensions"));
  CHECK(!qi::LooksLikeUrl("how to center a div"));
  CHECK(qi::NormalizeInputToUrl("github.com", cfg2) == "https://github.com");
  CHECK(qi::NormalizeInputToUrl("localhost:8080", cfg2) == "http://localhost:8080");
  CHECK(qi::NormalizeInputToUrl("arch linux", cfg2) == "https://kagi.com/search?q=arch+linux");

  // 4. Blocker & hidden element store
  auto& blocker = qi::Blocker::Instance();
  blocker.Load((tmp / "data").string());
  CHECK(blocker.ShouldBlock("https://pagead2.googlesyndication.com/ad.js", "example.com"));
  CHECK(!blocker.ShouldBlock("https://example.com/app.js", "example.com"));
  blocker.SetSiteAllowed("example.com", true);
  CHECK(!blocker.ShouldBlock("https://pagead2.googlesyndication.com/ad.js", "example.com"));
  blocker.SetSiteAllowed("example.com", false);
  blocker.AddHiddenSelector("news.ycombinator.com", ".ad-banner");
  CHECK(blocker.HiddenSelectorsFor("news.ycombinator.com").size() == 1);
  blocker.ClearHiddenSelectors("news.ycombinator.com");
  CHECK(blocker.HiddenSelectorsFor("news.ycombinator.com").empty());

  // 5. Feature flag merging
  std::string ov = qi::WithOverlayScrollbars("Foo");
  CHECK(ov.find("OverlayScrollbar") != std::string::npos);
  CHECK(qi::WithOverlayScrollbars(ov) == ov);

  // 6. Standalone JSON parser & serializer
  {
    qi::JsonValue parsed;
    std::string err;
    CHECK(qi::ParseJson(
        R"({"id":7,"ok":true,"arr":[1,"hi\u0021",null],"nested":{"k":"v"}})", &parsed, &err));
    CHECK(parsed.GetInt("id") == 7);
    CHECK(parsed.GetBool("ok"));
    CHECK(parsed.Find("arr")->arr_val.size() == 3);
    CHECK(parsed.Find("arr")->arr_val[1].str_val == "hi!");
    CHECK(parsed.Find("nested")->GetString("k") == "v");
    qi::JsonValue roundtrip;
    CHECK(qi::ParseJson(parsed.Dump(), &roundtrip));
    CHECK(roundtrip.GetInt("id") == 7);
  }

  // 7. Official ACP discovery
  {
    fs::path fake_home = tmp / "fake-home";
    fs::path fake_bin = fake_home / ".local" / "bin";
    fs::path fake_mise = fake_home / ".local" / "share" / "mise" / "installs";
    fs::create_directories(fake_bin);
    fs::create_directories(fake_mise / "claude" / "2.1.0");
    fs::create_directories(fake_mise / "codex" / "0.170.0" / "bin");

    auto make_exec = [](const fs::path& p, const std::string& body) {
      std::ofstream out(p);
      out << body;
      out.close();
      ::chmod(p.c_str(), 0755);
    };
    make_exec(fake_bin / "agy", "#!/bin/sh\nexit 0\n");
    make_exec(fake_bin / "npx", "#!/bin/sh\nexit 0\n");
    make_exec(fake_bin / "claude",
              "#!/bin/bash\nmise use -g --quiet \"claude\" || exit 1\nexec mise x \"claude\" -- \"claude\" \"$@\"\n");
    make_exec(fake_bin / "codex",
              "#!/bin/bash\nmise use -g --quiet \"codex\" || exit 1\nexec mise x \"codex\" -- \"codex\" \"$@\"\n");
    make_exec(fake_bin / "copilot",
              "#!/bin/bash\nmise use -g --quiet \"copilot\" || exit 1\nexec mise x \"copilot\" -- \"copilot\" \"$@\"\n");
    make_exec(fake_mise / "claude" / "2.1.0" / "claude", "#!/bin/sh\nexit 0\n");
    make_exec(fake_mise / "codex" / "0.170.0" / "bin" / "codex", "#!/bin/sh\nexit 0\n");
    make_exec(fake_bin / "my-custom-acp", "#!/bin/sh\nexit 0\n");

    qi::AcpDiscoveryEnv env{fake_home.string(), fake_bin.string(), fake_mise.string()};
    qi::Config dcfg;
    dcfg.agent_acp_custom_command = (fake_bin / "my-custom-acp").string();
    dcfg.agent_acp_custom_args = "--acp";
    auto found = qi::DiscoverAcpHarnesses(dcfg, &env);

    auto find_h = [&](const std::string& id) -> const qi::AcpHarness* {
      for (const auto& h : found)
        if (h.id == id) return &h;
      return nullptr;
    };
    CHECK(find_h("antigravity-acp") && find_h("antigravity-acp")->installed);
    CHECK(find_h("antigravity-acp")->transport == "native");
    CHECK(find_h("claude-acp") && find_h("claude-acp")->installed);
    CHECK(find_h("claude-acp")->transport == "npx");
    CHECK(find_h("codex-acp") && find_h("codex-acp")->installed);
    CHECK(find_h("codex-acp")->transport == "npx");
    CHECK(find_h("github-copilot-cli") && !find_h("github-copilot-cli")->installed);
    CHECK(find_h("custom") && find_h("custom")->installed);
  }

  // 8. ACP session capability parsing & mock stdio JSON-RPC session
  {
    const char* codex_json = R"JSON({
      "sessionId": "s1",
      "configOptions": [{
        "id": "model", "category": "model", "type": "select", "currentValue": "gpt-6.1-sol",
        "options": [{"value": "gpt-6.1-sol", "name": "6.1 Sol"}, {"value": "gpt-6-luna", "name": "6 Luna"}]
      }],
      "models": {
        "currentModelId": "gpt-6.1-sol[xhigh]",
        "availableModels": [
          {"modelId": "gpt-6-luna[low]", "name": "6 Luna (low)"},
          {"modelId": "gpt-6-luna[high]", "name": "6 Luna (high)"},
          {"modelId": "gpt-6-luna[xhigh]", "name": "6 Luna (xhigh)"}
        ]
      }
    })JSON";
    qi::JsonValue codex_init;
    CHECK(qi::ParseJson(codex_json, &codex_init));
    qi::AcpSessionState st;
    qi::ParseAcpSessionCapabilities(codex_init, &st);
    CHECK(st.model_config_id == "model");
    CHECK(st.current_model == "gpt-6.1-sol");
    CHECK(st.models.size() == 2);
    CHECK(st.effort_mode == qi::AcpEffortMode::BracketModelId);
    CHECK(st.current_effort == "xhigh");
    CHECK(st.efforts.size() == 3);

    const char* err_json =
        R"JSON({"code":-32603,"message":"Internal error","data":{"message":"Quota exceeded"}})JSON";
    qi::JsonValue rpc_err;
    CHECK(qi::ParseJson(err_json, &rpc_err));
    CHECK(qi::ExtractAcpRpcError(rpc_err) == "Quota exceeded");

    fs::path mock_acp = tmp / "mock-acp.py";
    {
      std::ofstream out(mock_acp);
      out << R"PY(#!/usr/bin/env python3
import json, sys
cur_model = "model-a"
cur_effort = "medium"
def config_opts():
    effs = [{"value":"low","name":"Low"},{"value":"medium","name":"Medium"},{"value":"high","name":"High"}]
    if cur_model == "model-b":
        effs.append({"value":"xhigh","name":"Extra High"})
    return [
        {"id":"model","name":"Model","category":"model","type":"select","currentValue":cur_model,
         "options":[{"value":"model-a","name":"Model A"},{"value":"model-b","name":"Model B"}]},
        {"id":"effort","name":"Effort","category":"thought_level","type":"select","currentValue":cur_effort,
         "options":effs}
    ]
for line in sys.stdin:
    line = line.strip()
    if not line: continue
    msg = json.loads(line)
    m = msg.get("method")
    mid = msg.get("id")
    if m == "initialize":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"protocolVersion":1,"agentInfo":{"name":"MockACP","version":"1.0.0"}}}), flush=True)
    elif m == "session/new":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"sessionId":"sess-mock","configOptions":config_opts()}}), flush=True)
    elif m == "session/set_config_option":
        cid = msg["params"]["configId"]
        val = msg["params"]["value"]
        if cid == "model": cur_model = val
        elif cid == "effort": cur_effort = val
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"configOptions":config_opts()}}), flush=True)
    elif m == "session/prompt":
        print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"sess-mock","update":{"sessionUpdate":"agent_thought_chunk","content":{"type":"text","text":"thinking..."}}}}), flush=True)
        print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"sess-mock","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":f"reply:{cur_model}:{cur_effort}"}}}}), flush=True)
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
)PY";
    }
    ::chmod(mock_acp.c_str(), 0755);

    qi::AcpManager mgr((tmp / "acp-prefs.json").string(), tmp.string());
    std::string streamed_text, streamed_thought;
    qi::AcpCallbacks cbs;
    cbs.on_delta = [&](const std::string&, const std::string& d) { streamed_text += d; };
    cbs.on_thought = [&](const std::string&, const std::string& d) { streamed_thought += d; };
    mgr.SetCallbacks(std::move(cbs));

    qi::AcpHarness mh;
    mh.id = "mock";
    mh.name = "Mock ACP";
    mh.installed = true;
    mh.transport = "native";
    mh.command = mock_acp.string();

    std::string err;
    CHECK(mgr.ConnectSync(mh, "", "", &err));
    auto s1 = mgr.SessionSnapshot();
    CHECK(s1.status == "ready");
    CHECK(s1.agent_version == "1.0.0");
    CHECK(s1.current_model == "model-a");
    CHECK(s1.efforts.size() == 3);
    CHECK(mgr.SetModelSync("model-b", &err));
    auto s2 = mgr.SessionSnapshot();
    CHECK(s2.current_model == "model-b");
    CHECK(s2.efforts.size() == 4);
    CHECK(mgr.SetEffortSync("xhigh", &err));
    auto s3 = mgr.SessionSnapshot();
    CHECK(s3.current_effort == "xhigh");
    std::string stop_reason;
    CHECK(mgr.PromptSync("r1", "hello", &stop_reason, &err));
    CHECK(stop_reason == "end_turn");
    CHECK(streamed_thought == "thinking...");
    CHECK(streamed_text == "reply:model-b:xhigh");
    mgr.Shutdown();
  }

  // 9. Multi-window workspace round-trip, merge, and clean-exit marker
  {
    auto has_url = [](const qi::Workspace& w, const std::string& url) {
      for (const auto& t : w.Tabs())
        if (t.url == url) return true;
      return false;
    };
    auto fav_urls = [](const qi::Workspace& w) {
      std::vector<std::string> urls;
      for (const auto& f : w.Favorites()) urls.push_back(f.url);
      return urls;
    };

    fs::path round = tmp / "ws-round";
    fs::create_directories(round);
    qi::Workspace::ResetStore();
    {
      qi::Workspace a;
      a.Load(round.string(), "Default", "win-a");
      auto& ta = a.AddTab(a.ActiveSpaceId(), "https://a.example/", "A");
      a.SetActiveTab(ta.id);
      a.PushClosedTab("https://closed.example/", "Closed", a.ActiveSpaceId());
      qi::Workspace b;
      b.Load(round.string(), "Default", "win-b");
      auto& tb = b.AddTab(b.ActiveSpaceId(), "https://b.example/", "B");
      b.SetActiveTab(tb.id);
      b.SetSplitRatio(0.35);
      a.Save();
    }
    qi::Workspace::ResetStore();
    {
      qi::Workspace a;
      a.Load(round.string(), "Default", "win-a");
      CHECK(a.WindowId() == "win-a");
      CHECK(a.Tabs().size() == 1);
      CHECK(has_url(a, "https://a.example/"));
      qi::ClosedTab closed;
      CHECK(a.PopClosedTab(&closed));
      CHECK(closed.url == "https://closed.example/");
      qi::Workspace b;
      b.Load(round.string(), "Default", "win-b");
      CHECK(b.SplitRatio() > 0.34 && b.SplitRatio() < 0.36);
      CHECK(qi::Workspace::SessionWindowIds().size() == 2);
    }

    fs::path merge = tmp / "ws-merge";
    fs::create_directories(merge);
    qi::Workspace::ResetStore();
    std::string kept_fav;
    {
      qi::Workspace a;
      a.Load(merge.string(), "Default", "win-a");
      a.AddTab(a.ActiveSpaceId(), "https://a.example/", "A");
      kept_fav = a.AddFavorite("https://fav.example/", "Fav").id;
      qi::Workspace b;
      b.Load(merge.string(), "Default", "win-b");
      b.AddTab(b.ActiveSpaceId(), "https://b.example/", "B");
      a.Save();
    }
    qi::Workspace::ResetStore();
    {
      qi::Workspace a;
      a.Load(merge.string(), "Default", "win-a");
      qi::JsonValue root;
      CHECK(qi::ParseJson(ReadAllStr(merge / "workspace.json"), &root));
      qi::JsonValue fav = qi::JsonValue::Object();
      fav.obj_val["id"] = qi::JsonValue::String("fav-ext");
      fav.obj_val["url"] = qi::JsonValue::String("https://ext.example/");
      fav.obj_val["title"] = qi::JsonValue::String("Ext");
      fav.obj_val["favicon"] = qi::JsonValue::String("");
      root.obj_val["favorites"].arr_val.push_back(fav);
      qi::JsonValue win = qi::JsonValue::Object();
      win.obj_val["id"] = qi::JsonValue::String("win-c");
      win.obj_val["active_space_id"] = qi::JsonValue::String(a.ActiveSpaceId());
      win.obj_val["active_tab_id"] = qi::JsonValue::String("tab-c");
      win.obj_val["split_tab_id"] = qi::JsonValue::String("");
      win.obj_val["split_ratio"] = qi::JsonValue::Number(0.5);
      qi::JsonValue ids = qi::JsonValue::Array();
      ids.arr_val.push_back(qi::JsonValue::String("tab-c"));
      win.obj_val["tab_ids"] = ids;
      root.obj_val["windows"].arr_val.push_back(win);
      qi::JsonValue tab = qi::JsonValue::Object();
      tab.obj_val["id"] = qi::JsonValue::String("tab-c");
      tab.obj_val["space_id"] = qi::JsonValue::String(a.ActiveSpaceId());
      tab.obj_val["url"] = qi::JsonValue::String("https://c.example/");
      tab.obj_val["title"] = qi::JsonValue::String("C");
      tab.obj_val["pinned"] = qi::JsonValue::Bool(false);
      root.obj_val["tabs"].arr_val.push_back(tab);
      std::ofstream(merge / "workspace.json", std::ios::trunc) << root.Dump() << "\n";
      a.AddTab(a.ActiveSpaceId(), "https://a2.example/", "A2");
      CHECK(a.RemoveFavorite(kept_fav));
    }
    qi::Workspace::ResetStore();
    {
      qi::Workspace a;
      a.Load(merge.string(), "Default", "win-a");
      CHECK(a.Tabs().size() == 2);
      CHECK(has_url(a, "https://a.example/"));
      CHECK(has_url(a, "https://a2.example/"));
      qi::Workspace b;
      b.Load(merge.string(), "Default", "win-b");
      CHECK(has_url(b, "https://b.example/"));
      qi::Workspace c;
      c.Load(merge.string(), "Default", "win-c");
      CHECK(has_url(c, "https://c.example/"));
      auto urls = fav_urls(a);
      bool saw_ext = false, saw_old = false;
      for (const auto& u : urls) {
        if (u == "https://ext.example/") saw_ext = true;
        if (u == "https://fav.example/") saw_old = true;
      }
      CHECK(saw_ext && !saw_old);
      CHECK(qi::Workspace::SessionWindowIds().size() == 3);
      b.DropWindow();
      b.Save();
    }
    qi::Workspace::ResetStore();
    {
      CHECK(qi::Workspace::SessionWindowIds().empty());
      qi::Workspace::PrepareSession(merge.string(), "Default");
      auto ids = qi::Workspace::SessionWindowIds();
      bool saw_a = false, saw_b = false, saw_c = false;
      for (const auto& id : ids) {
        if (id == "win-a") saw_a = true;
        if (id == "win-b") saw_b = true;
        if (id == "win-c") saw_c = true;
      }
      CHECK(saw_a && saw_c && !saw_b);
    }

    fs::path legacy = tmp / "ws-legacy";
    fs::create_directories(legacy);
    std::ofstream(legacy / "workspace.json")
        << R"({"active_space_id":"space-personal","active_tab_id":"tab-old","spaces":[{"id":"space-personal","name":"Personal","icon":"P","color_key":"accent","profile":"Default"}],"favorites":[],"folders":[],"tabs":[{"id":"tab-old","space_id":"space-personal","url":"https://old.example/","title":"Old","pinned":false,"last_active":10},{"id":"tab-old-2","space_id":"space-personal","url":"https://old2.example/","title":"Old 2","pinned":false,"last_active":11}],"archive":[]})";
    qi::Workspace::ResetStore();
    CHECK(qi::Workspace::PrepareSession(legacy.string(), "Default"));
    auto legacy_ids = qi::Workspace::SessionWindowIds();
    CHECK(legacy_ids.size() == 1 && legacy_ids[0] == "win-1");
    {
      qi::Workspace w;
      w.Load(legacy.string(), "Default", "win-1");
      CHECK(w.Tabs().size() == 2 && has_url(w, "https://old.example/") && w.ActiveTabId() == "tab-old");
      w.Save();
    }

    fs::path clean = tmp / "ws-clean";
    fs::create_directories(clean);
    std::ofstream(clean / "workspace.json") << "{\"clean_exit\":true,\"windows\":[]}\n";
    std::ofstream(clean / "clean-exit") << "1\n";
    qi::Workspace::ResetStore();
    CHECK(!qi::Workspace::PrepareSession(clean.string(), "Default"));
    CHECK(!fs::exists(clean / "clean-exit"));

    fs::path fresh = tmp / "ws-fresh";
    fs::create_directories(fresh);
    qi::Workspace::ResetStore();
    CHECK(!qi::Workspace::PrepareSession(fresh.string(), "Default"));
    CHECK(qi::Workspace::SessionWindowIds().empty());
    qi::Workspace::ResetStore();
  }

  // 10. Root aliases, keyring identity, flags discovery & shell-word parser, spawn env
  {
    CHECK(qi::CanonicalBrowserRootId("chrome") == "google-chrome");
    CHECK(qi::CanonicalBrowserRootId("google-chrome-stable") == "google-chrome");
    CHECK(qi::CanonicalBrowserRootId("CHROME-BETA") == "google-chrome-beta");
    CHECK(qi::CanonicalBrowserRootId("brave-browser") == "brave");
    CHECK(qi::CanonicalBrowserRootId("vivaldi-stable") == "vivaldi");
    CHECK(qi::CanonicalBrowserRootId("chromium") == "chromium");
    CHECK(qi::CanonicalBrowserRootId("qi") == "qi");
    CHECK(qi::CanonicalBrowserRootId("unknown-browser").empty());

    CHECK(qi::ValidateProfileFolderName("Default"));
    CHECK(qi::ValidateProfileFolderName("Profile 1"));
    CHECK(!qi::ValidateProfileFolderName(""));
    CHECK(!qi::ValidateProfileFolderName("."));
    CHECK(!qi::ValidateProfileFolderName(".."));
    CHECK(!qi::ValidateProfileFolderName("../x"));
    CHECK(!qi::ValidateProfileFolderName("a/b"));
    CHECK(!qi::ValidateProfileFolderName("a\\b"));

    CHECK(qi::IsFlatpakOrSnapPath("/home/u/.var/app/com.google.Chrome/config/google-chrome"));
    CHECK(qi::IsFlatpakOrSnapPath("/home/u/snap/chromium/common/chromium"));
    CHECK(!qi::IsFlatpakOrSnapPath("/home/u/.config/google-chrome"));
    CHECK(!qi::IsFlatpakOrSnapPath("/tmp/work/snap/google-chrome"));

    auto chrome_id = qi::KeyringIdentityForRoot("google-chrome", "/home/u/.config/google-chrome");
    CHECK(chrome_id.needs_remap());
    CHECK(chrome_id.app_name == "chrome");
    CHECK(chrome_id.key_name == "Chrome Safe Storage");
    CHECK(chrome_id.kwallet_folder == "Chrome Keys");

    auto beta_id = qi::KeyringIdentityForRoot("google-chrome-beta", "");
    CHECK(beta_id.needs_remap() && beta_id.app_name == "chrome");

    auto brave_id = qi::KeyringIdentityForRoot("brave", "");
    CHECK(brave_id.needs_remap());
    CHECK(brave_id.app_name == "brave");
    CHECK(brave_id.key_name == "Brave Safe Storage");
    CHECK(brave_id.kwallet_folder == "Brave Keys");

    auto chrom_id = qi::KeyringIdentityForRoot("chromium", "");
    CHECK(!chrom_id.needs_remap() && chrom_id.app_name == "chromium");

    auto viv_id = qi::KeyringIdentityForRoot("vivaldi", "");
    CHECK(!viv_id.needs_remap());

    auto custom_chrome = qi::KeyringIdentityForRoot("custom", "/tmp/x/google-chrome");
    CHECK(custom_chrome.needs_remap() && custom_chrome.app_name == "chrome");

    auto custom_brave =
        qi::KeyringIdentityForRoot("custom", "/tmp/x/BraveSoftware/Brave-Browser");
    CHECK(custom_brave.needs_remap() && custom_brave.app_name == "brave");

    auto override_brave = qi::KeyringIdentityForRoot("custom", "/tmp/x/other", "brave");
    CHECK(override_brave.needs_remap() && override_brave.app_name == "brave");

    auto override_chrom = qi::KeyringIdentityForRoot("google-chrome", "", "chromium");
    CHECK(!override_chrom.needs_remap() && override_chrom.app_name == "chromium");

    // Flags file fallback discovery + ExtractPasswordStoreFromFlagsFile (including symlinked dotfiles)
    fs::path fcfg = tmp / "fcfg";
    fs::create_directories(fcfg);
    std::ofstream(fcfg / "brave-browser-flags.conf") << "--password-store=gnome-libsecret\n";
    CHECK(qi::ResolveFlagsFilePath("brave", fcfg.string()) ==
          (fcfg / "brave-browser-flags.conf").string());
    CHECK(qi::ExtractPasswordStoreFromFlagsFile((fcfg / "brave-browser-flags.conf").string()) ==
          "gnome-libsecret");
    std::ofstream(fcfg / "brave-flags.conf") << "--password-store=basic\n";
    CHECK(qi::ResolveFlagsFilePath("brave", fcfg.string()) ==
          (fcfg / "brave-flags.conf").string());
    fs::path sym_flags = fcfg / "chrome-flags.conf";
    ::symlink((fcfg / "brave-browser-flags.conf").c_str(), sym_flags.c_str());
    CHECK(qi::ExtractPasswordStoreFromFlagsFile(sym_flags.string()) == "gnome-libsecret");

    // Shell-word flags parser
    const std::string flags_txt =
        "# Leading comment\r\n"
        "--ozone-platform=wayland --password-store=\"gnome-libsecret\" # trailing comment\r\n"
        "--enable-wayland-ime --disable-features='Foo,Bar#keep'\n"
        "--load-extension=\"/path/with spaces/ext\"\n"
        "--bad=\"unclosed quote\n"
        "--enable-features=Alpha,Beta\n";
    auto parsed = qi::ParseFlagsFileText(flags_txt);
    CHECK(parsed.size() == 6);
    CHECK(parsed[0].key == "ozone-platform" && parsed[0].value == "wayland");
    CHECK(parsed[1].key == "password-store" && parsed[1].value == "gnome-libsecret");
    CHECK(parsed[2].key == "enable-wayland-ime" && !parsed[2].has_value);
    CHECK(parsed[3].key == "disable-features" && parsed[3].value == "Foo,Bar#keep");
    CHECK(parsed[4].key == "load-extension" && parsed[4].value == "/path/with spaces/ext");
    CHECK(parsed[5].key == "enable-features" && parsed[5].value == "Alpha,Beta");
    CHECK(qi::IsAllowedBrowserFlag("password-store"));
    CHECK(!qi::IsAllowedBrowserFlag("ozone-platform"));
    CHECK(qi::MergeCommaFeatureList("A,B", "B,C,A") == "A,B,C");

    // BuildSpawnEnv strips QI_KEYRING_* and preserves everything else
    std::string e1 = "HOME=/home/test";
    std::string e2 = "QI_KEYRING_APP=chrome";
    std::string e3 = "WAYLAND_DISPLAY=wayland-1";
    std::string e4 = "QI_KEYRING_DEBUG=1";
    std::string e5 = "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/bus";
    char* raw_env[] = {e1.data(), e2.data(), e3.data(), e4.data(), e5.data(), nullptr};
    auto clean = qi::BuildSpawnEnv(raw_env);
    CHECK(clean.size() == 3);
    for (const auto& s : clean) {
      CHECK(s.rfind("QI_KEYRING_", 0) != 0);
    }
  }

  // 11. InspectProfileCrypto on synthetic SQLite DBs & Local State (non-mutating!)
  {
    fs::path pbase = tmp / "probe-base";
    fs::create_directories(pbase);

    // 11a. v11 Cookies in Default/Cookies + backdated mtime check
    fs::path u1 = tmp / "prof-v11";
    fs::path c1 = u1 / "Default" / "Cookies";
    CreateSyntheticCookiesDb(c1, 24, 24, {{100, "v10old"}, {200, "v11secretblob"}});
    struct utimbuf backdate {std::time(nullptr) - 60, std::time(nullptr) - 60};
    CHECK(::utime(c1.c_str(), &backdate) == 0);
    struct stat before_st {};
    CHECK(::stat(c1.c_str(), &before_st) == 0);

    auto info1 = qi::InspectProfileCrypto(u1.string(), "Default", 156, pbase.string());
    CHECK(info1.has_cookies_db && info1.has_v11 && info1.has_v10);
    CHECK(!info1.schema_too_new && !info1.unknown && !info1.is_portal_isolated());
    CHECK(info1.cookie_schema_version == 24 && info1.cookie_last_compatible_version == 24);

    struct stat after_st {};
    CHECK(::stat(c1.c_str(), &after_st) == 0);
    CHECK(before_st.st_mtime == after_st.st_mtime && before_st.st_size == after_st.st_size);
    CHECK(!fs::exists(u1 / "Default" / "Cookies-shm"));
    CHECK(!fs::exists(u1 / "Default" / "Cookies-wal"));

    // 11b. Network/Cookies v10 + short/NULL blobs + Login Data v11
    fs::path u2 = tmp / "prof-login-v11";
    CreateSyntheticCookiesDb(u2 / "Default" / "Network" / "Cookies", 24, 24,
                             {{10, "x"}, {20, "__NULL__"}, {30, "v10only"}});
    {
      sqlite3* db = nullptr;
      CHECK(sqlite3_open((u2 / "Default" / "Login Data").c_str(), &db) == SQLITE_OK);
      ExecSql(db, "CREATE TABLE logins(date_created INTEGER, password_value BLOB);");
      ExecSql(db, "INSERT INTO logins VALUES(999, X'763131616263');");  // "v11abc"
      sqlite3_close(db);
    }
    auto info2 = qi::InspectProfileCrypto(u2.string(), "Default", 156, pbase.string());
    CHECK(info2.has_cookies_db && info2.has_login_db && info2.has_v10 && info2.has_v11 &&
          !info2.unknown);

    // 11b2. Older v11 cookie behind >64 newer v10 rows must still be detected!
    fs::path u2b = tmp / "prof-many-v10";
    std::vector<std::pair<int64_t, std::string>> many_rows;
    many_rows.emplace_back(1, "v11olderauth");
    for (int i = 2; i <= 80; ++i) many_rows.emplace_back(i, "v10newrow");
    CreateSyntheticCookiesDb(u2b / "Default" / "Cookies", 24, 24, many_rows);
    auto info2b = qi::InspectProfileCrypto(u2b.string(), "Default", 156, pbase.string());
    CHECK(info2b.has_v11 && info2b.has_v10 && !info2b.unknown);

    // 11c. Uncheckpointed WAL mode + write-locked DB (BEGIN IMMEDIATE)
    fs::path u3 = tmp / "prof-wal";
    fs::path c3 = u3 / "Default" / "Cookies";
    CreateSyntheticCookiesDb(c3, 24, 24, {{10, "v10base"}}, true);
    {
      sqlite3* writer = nullptr;
      CHECK(sqlite3_open(c3.c_str(), &writer) == SQLITE_OK);
      ExecSql(writer, "PRAGMA wal_autocheckpoint=0;");
      ExecSql(writer,
              "INSERT INTO cookies VALUES(500,'t.test','k','',X'763131666f6f');");
      CHECK(fs::exists(c3.string() + "-wal"));
      // Hold an active write transaction while InspectProfileCrypto runs!
      ExecSql(writer, "BEGIN IMMEDIATE;");
      auto info3 = qi::InspectProfileCrypto(u3.string(), "Default", 156, pbase.string());
      CHECK(info3.has_v11 && info3.has_v10 && !info3.unknown);
      ExecSql(writer, "ROLLBACK;");
      sqlite3_close(writer);
    }

    // 11d. Hot non-empty rollback journal -> fail closed (unknown=true)
    fs::path u4 = tmp / "prof-journal";
    CreateSyntheticCookiesDb(u4 / "Default" / "Cookies", 24, 24, {{10, "v11abc"}});
    std::ofstream(u4 / "Default" / "Cookies-journal") << "hot-journal-bytes";
    auto info4 = qi::InspectProfileCrypto(u4.string(), "Default", 156, pbase.string());
    CHECK(info4.unknown);

    // 11e. Portal token in Local State + v12 prefix + newer schema v25
    fs::path u5 = tmp / "prof-portal";
    CreateSyntheticCookiesDb(u5 / "Default" / "Cookies", 25, 25, {{10, "v12portal"}});
    std::ofstream(u5 / "Local State")
        << R"({"os_crypt":{"portal":{"token":"synthetic-token-marker"}}})";
    auto info5 = qi::InspectProfileCrypto(u5.string(), "Default", 156, pbase.string());
    CHECK(info5.has_portal_prefix && info5.has_portal_token && info5.is_portal_isolated());
    CHECK(info5.schema_too_new);

    // Verify no leftover .qi-probe-* dirs in pbase and test SweepStaleProbeDirs
    CHECK(fs::is_empty(pbase));
    pid_t alive_probe = sb.SpawnSleeper();
    fs::path live_dir = pbase / (".qi-probe-" + std::to_string(alive_probe) + "-alive");
    fs::path expired_dir = pbase / (".qi-probe-" + std::to_string(alive_probe) + "-old");
    pid_t dead_probe = sb.SpawnSleeper();
    sb.KillChild(dead_probe);
    fs::path dead_dir = pbase / (".qi-probe-" + std::to_string(dead_probe) + "-dead");
    fs::create_directories(live_dir);
    fs::create_directories(expired_dir);
    fs::create_directories(dead_dir);
    struct utimbuf very_old {std::time(nullptr) - 1200, std::time(nullptr) - 1200};
    CHECK(::utime(expired_dir.c_str(), &very_old) == 0);
    qi::SweepStaleProbeDirs(pbase.string());
    CHECK(fs::exists(live_dir));
    CHECK(!fs::exists(dead_dir));
    CHECK(!fs::exists(expired_dir));
    sb.KillChild(alive_probe);
  }

  // 12. DecideProfileLaunch & DesktopDefaultStore decision matrix
  {
    CHECK(qi::DesktopDefaultStore("Hyprland") == "basic");
    CHECK(qi::DesktopDefaultStore("hyprland:wlroots") == "basic");
    CHECK(qi::DesktopDefaultStore("ubuntu:GNOME") == "gnome-libsecret");
    CHECK(qi::DesktopDefaultStore("KDE") == "kwallet");

    qi::ProfileCryptoInfo v11;
    v11.has_cookies_db = true;
    v11.has_v11 = true;

    qi::ProfileCryptoInfo v10;
    v10.has_cookies_db = true;
    v10.has_v10 = true;

    qi::KeyringProbeResult unlocked_ok;
    unlocked_ok.bus_available = true;
    unlocked_ok.secret_service_running = true;
    unlocked_ok.secret_item_found = true;

    // Chrome + flags gnome-libsecret + unlocked key -> live, shim active, disable portal encryption
    auto d1 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                      "gnome-libsecret", "", "Hyprland", v11, unlocked_ok, false);
    CHECK(d1.effective_password_store == "gnome-libsecret");
    CHECK(d1.activate_keyring_shim);
    CHECK(d1.disable_secret_portal_encryption);
    CHECK(!d1.force_snapshot);
    CHECK(d1.keyring_status == "unlocked");

    // Brave on Hyprland with NO flags file + v11 + SecretService -> auto-v11 gnome-libsecret!
    auto d2 = qi::DecideProfileLaunch("brave", "Brave", "/cfg/BraveSoftware/Brave-Browser", "", "",
                                      "", "Hyprland", v11, unlocked_ok, false);
    CHECK(d2.effective_password_store == "gnome-libsecret" && d2.store_source == "auto-v11");
    CHECK(d2.activate_keyring_shim && d2.keyring.app_name == "brave");
    CHECK(!d2.force_snapshot);

    // Brave on Hyprland with NO flags file + v10 only -> stays default (never upgrades to v11!)
    auto d3 = qi::DecideProfileLaunch("brave", "Brave", "/cfg/BraveSoftware/Brave-Browser", "", "",
                                      "", "Hyprland", v10, unlocked_ok, false);
    CHECK(d3.effective_password_store.empty() && !d3.activate_keyring_shim && !d3.force_snapshot);

    // Explicit CLI --password-store=basic wins over v11 (no shim, forces snapshot to protect live v11)
    auto d4 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome",
                                      "basic", "gnome-libsecret", "", "Hyprland", v11, unlocked_ok,
                                      false);
    CHECK(d4.effective_password_store == "basic" && !d4.activate_keyring_shim);
    CHECK(d4.force_snapshot);

    // Explicit CLI --password-store=detect falls through to flags / auto-v11
    auto d4b = qi::DecideProfileLaunch("brave", "Brave", "/cfg/BraveSoftware/Brave-Browser",
                                       "detect", "", "", "Hyprland", v11, unlocked_ok, false);
    CHECK(d4b.effective_password_store == "gnome-libsecret");

    // Locked keyring on live v11 -> forces snapshot
    qi::KeyringProbeResult locked = unlocked_ok;
    locked.secret_collection_locked = true;
    auto d5 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                      "gnome-libsecret", "", "Hyprland", v11, locked, false);
    CHECK(d5.force_snapshot && d5.keyring_status == "locked");

    // Missing key item on live v11 -> forces snapshot
    qi::KeyringProbeResult missing = unlocked_ok;
    missing.secret_item_found = false;
    auto d6 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                      "gnome-libsecret", "", "Hyprland", v11, missing, false);
    CHECK(d6.force_snapshot);

    // Portal-isolated -> forces snapshot
    qi::ProfileCryptoInfo portal;
    portal.has_portal_token = true;
    auto d7 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                      "gnome-libsecret", "", "Hyprland", portal, unlocked_ok, false);
    CHECK(d7.force_snapshot && d7.keyring_status == "portal-isolated");

    // Qi's own root on GNOME -> qi-default, never remaps or warns
    auto d8 = qi::DecideProfileLaunch("qi", "Qi", "/data/qi/cef", "", "", "", "GNOME", v11,
                                      qi::KeyringProbeResult{}, false);
    CHECK(!d8.activate_keyring_shim && !d8.force_snapshot && d8.keyring_status == "qi-default");

    // crypto.unknown fails closed for BOTH Chrome AND Chromium
    qi::ProfileCryptoInfo unk;
    unk.unknown = true;
    auto d9 = qi::DecideProfileLaunch("chromium", "Chromium", "/cfg/chromium", "", "", "",
                                      "Hyprland", unk, unlocked_ok, false);
    CHECK(d9.force_snapshot);

    // schema_too_new forces snapshot
    qi::ProfileCryptoInfo newer;
    newer.schema_too_new = true;
    newer.cookie_last_compatible_version = 25;
    auto d10 = qi::DecideProfileLaunch("chromium", "Chromium", "/cfg/chromium", "",
                                       "gnome-libsecret", "", "Hyprland", newer, unlocked_ok, false);
    CHECK(d10.force_snapshot && d10.keyring_status == "newer-cookie-schema");

    // probe_error & no Secret Service on v11 force snapshot; is_snapshot==true clears force_snapshot
    qi::KeyringProbeResult perr = unlocked_ok;
    perr.probe_error = true;
    auto d11 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                       "gnome-libsecret", "", "Hyprland", v11, perr, false);
    CHECK(d11.force_snapshot);
    auto d11s = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                        "gnome-libsecret", "", "Hyprland", v11, perr, true);
    CHECK(!d11s.force_snapshot && d11s.disable_secret_portal_encryption);

    qi::KeyringProbeResult no_ss;
    no_ss.bus_available = true;
    auto d12 = qi::DecideProfileLaunch("chromium", "Chromium", "/cfg/chromium", "", "", "",
                                       "Hyprland", v11, no_ss, false);
    CHECK(d12.force_snapshot);

    // KDE Plasma 5 (only kwallet5_running) selects kwallet5 (not kwallet6!); foreign KWallet forces snapshot
    qi::KeyringProbeResult kw5;
    kw5.bus_available = true;
    kw5.kwallet5_running = true;
    auto d13 = qi::DecideProfileLaunch("chromium", "Chromium", "/cfg/chromium", "", "", "", "KDE",
                                       v11, kw5, false);
    CHECK(d13.effective_password_store == "kwallet5" && !d13.force_snapshot);
    auto d14 = qi::DecideProfileLaunch("google-chrome", "Google Chrome", "/cfg/google-chrome", "",
                                       "", "", "KDE", v11, kw5, false);
    CHECK(d14.effective_password_store == "kwallet5" && d14.activate_keyring_shim &&
          d14.force_snapshot);
    auto d15 = qi::DecideProfileLaunch("chromium", "Chromium", "/cfg/chromium", "kwallet6", "", "",
                                       "KDE", v11, kw5, false);
    CHECK(d15.force_snapshot);  // kwallet6 requested but only kwallet5 running!

    // Vivaldi v11 without --keyring-app fails closed to snapshot
    auto d16 = qi::DecideProfileLaunch("vivaldi", "Vivaldi", "/cfg/vivaldi", "", "gnome-libsecret",
                                       "", "Hyprland", v11, unlocked_ok, false);
    CHECK(d16.force_snapshot);
  }

  // 13. RewriteKeyringDbusMessage on real libdbus DBusMessages
  {
    qi::KeyringRemapConfig chrome_cfg{"chrome", "Chrome Safe Storage", "Chrome Keys", true};
    qi::KeyringRemapConfig brave_cfg{"brave", "Brave Safe Storage", "Brave Keys", true};
    qi::KeyringRemapConfig inactive_cfg{"chromium", "Chromium Safe Storage", "Chromium Keys", false};

    // 13a. Secret.Collection SearchItems rewrite + sibling preservation + idempotency
    for (const char* iface :
         {"org.freedesktop.Secret.Collection", "org.freedesktop.Secret.Service"}) {
      DBusMessage* m = MakeSearchItemsMsg(
          "org.freedesktop.secrets", "/org/freedesktop/secrets/collection/login", iface,
          {{"application", "chromium"}, {"xdg:schema", "chrome_libsecret_os_crypt_password_v2"}});
      dbus_message_set_auto_start(m, FALSE);
      qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
      DBusMessage* rw = qi::RewriteKeyringDbusMessage(m, chrome_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::Rewritten && rw != nullptr);
      CHECK(dbus_message_get_auto_start(rw) == FALSE);
      auto attrs = ReadSearchItemsAttrs(rw);
      CHECK(attrs.size() == 2);
      CHECK(attrs[0].first == "application" && attrs[0].second == "chrome");
      CHECK(attrs[1].first == "xdg:schema" &&
            attrs[1].second == "chrome_libsecret_os_crypt_password_v2");
      // Idempotent on second call (re-entrancy safety)!
      DBusMessage* rw2 = qi::RewriteKeyringDbusMessage(rw, chrome_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::PassThrough && rw2 == nullptr);
      // Inactive config is pass-through
      DBusMessage* rw3 = qi::RewriteKeyringDbusMessage(m, inactive_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::PassThrough && rw3 == nullptr);
      dbus_message_unref(rw);
      dbus_message_unref(m);
    }

    // Non-target application attribute stays untouched; unique bus dest ":1.42" still rewrites
    {
      DBusMessage* m = MakeSearchItemsMsg("org.freedesktop.secrets", "/org/freedesktop/secrets",
                                          "org.freedesktop.Secret.Service",
                                          {{"application", "other-app"}});
      qi::DbusRewriteAction act = qi::DbusRewriteAction::Rewritten;
      CHECK(qi::RewriteKeyringDbusMessage(m, chrome_cfg, &act) == nullptr);
      CHECK(act == qi::DbusRewriteAction::PassThrough);
      dbus_message_unref(m);

      DBusMessage* uniq = MakeSearchItemsMsg(":1.42", "/org/freedesktop/secrets/collection/login",
                                             "org.freedesktop.Secret.Collection",
                                             {{"application", "chromium"}});
      DBusMessage* rw = qi::RewriteKeyringDbusMessage(uniq, brave_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::Rewritten && rw != nullptr);
      auto attrs = ReadSearchItemsAttrs(rw);
      CHECK(attrs.size() == 1 && attrs[0].second == "brave");
      dbus_message_unref(rw);
      dbus_message_unref(uniq);
    }

    // 13b. Foreign Secret Service WRITES are ALL blocked (default-deny, zero args on wire!)
    struct WriteCase {
      const char* path;
      const char* iface;
      const char* member;
    };
    const WriteCase secret_writes[] = {
        {"/org/freedesktop/secrets/collection/login", "org.freedesktop.Secret.Collection",
         "CreateItem"},
        {"/org/freedesktop/secrets", "org.freedesktop.Secret.Service", "CreateCollection"},
        {"/org/freedesktop/secrets/collection/login", "org.freedesktop.Secret.Collection",
         "Delete"},
        {"/org/freedesktop/secrets/collection/login/1", "org.freedesktop.Secret.Item", "SetSecret"},
        {"/org/freedesktop/secrets/collection/login/1", "org.freedesktop.Secret.Item", "Delete"},
        {"/org/freedesktop/secrets", "org.freedesktop.Secret.Service", "SetAlias"},
        {"/org/freedesktop/secrets", "org.freedesktop.Secret.Service", "Lock"},
        {"/org/freedesktop/secrets/collection/login/1", "org.freedesktop.DBus.Properties", "Set"},
    };
    for (const auto& wc : secret_writes) {
      DBusMessage* m =
          dbus_message_new_method_call("org.freedesktop.secrets", wc.path, wc.iface, wc.member);
      const char* fake_secret = "synthetic-must-never-appear";
      dbus_message_append_args(m, DBUS_TYPE_STRING, &fake_secret, DBUS_TYPE_INVALID);
      qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
      DBusMessage* bl = qi::RewriteKeyringDbusMessage(m, brave_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::Blocked && bl != nullptr);
      CHECK(std::strcmp(dbus_message_get_member(bl), "QiBlockedKeyringWrite") == 0);
      CHECK(std::strcmp(dbus_message_get_signature(bl), "") == 0);  // Secret payload stripped!
      // Idempotent on second call
      CHECK(qi::RewriteKeyringDbusMessage(bl, brave_cfg, &act) == nullptr);
      CHECK(act == qi::DbusRewriteAction::PassThrough);
      dbus_message_unref(bl);
      dbus_message_unref(m);
    }

    // Allowed read-only Secret Service methods pass through unchanged
    {
      DBusMessage* m = dbus_message_new_method_call("org.freedesktop.secrets",
                                                    "/org/freedesktop/secrets",
                                                    "org.freedesktop.Secret.Service", "GetSecrets");
      qi::DbusRewriteAction act = qi::DbusRewriteAction::Blocked;
      CHECK(qi::RewriteKeyringDbusMessage(m, chrome_cfg, &act) == nullptr);
      CHECK(act == qi::DbusRewriteAction::PassThrough);
      dbus_message_unref(m);
    }

    // 13c. KWallet reads rewritten (preserving handle & appId), writes blocked
    for (const char* dest : {"org.kde.kwalletd", "org.kde.kwalletd5", "org.kde.kwalletd6"}) {
      // hasFolder
      DBusMessage* hf = MakeKWalletMsg(dest, "/modules/kwalletd6", "hasFolder", 42,
                                       {"Chromium Keys", "Chromium"});
      qi::DbusRewriteAction act = qi::DbusRewriteAction::PassThrough;
      DBusMessage* hfr = qi::RewriteKeyringDbusMessage(hf, brave_cfg, &act);
      CHECK(act == qi::DbusRewriteAction::Rewritten && hfr != nullptr);
      dbus_int32_t h = 0;
      auto args = ReadKWalletStrings(hfr, &h);
      CHECK(h == 42 && args.size() == 2 && args[0] == "Brave Keys" && args[1] == "Chromium");
      CHECK(qi::RewriteKeyringDbusMessage(hfr, brave_cfg, &act) == nullptr);  // idempotent
      dbus_message_unref(hfr);
      dbus_message_unref(hf);

      // hasEntry & readPassword
      for (const char* mem : {"hasEntry", "readPassword"}) {
        DBusMessage* rp = MakeKWalletMsg(dest, "/modules/kwalletd6", mem, 7,
                                         {"Chromium Keys", "Chromium Safe Storage", "Chromium"});
        DBusMessage* rpr = qi::RewriteKeyringDbusMessage(rp, chrome_cfg, &act);
        CHECK(act == qi::DbusRewriteAction::Rewritten && rpr != nullptr);
        auto rargs = ReadKWalletStrings(rpr, &h);
        CHECK(h == 7 && rargs.size() == 3 && rargs[0] == "Chrome Keys" &&
              rargs[1] == "Chrome Safe Storage" && rargs[2] == "Chromium");
        CHECK(qi::RewriteKeyringDbusMessage(rpr, chrome_cfg, &act) == nullptr);
        dbus_message_unref(rpr);
        dbus_message_unref(rp);
      }

      // Allowed KWallet read-only methods pass through unchanged
      for (const char* mem : {"isEnabled", "networkWallet", "open"}) {
        DBusMessage* okm =
            dbus_message_new_method_call(dest, "/modules/kwalletd6", "org.kde.KWallet", mem);
        CHECK(qi::RewriteKeyringDbusMessage(okm, chrome_cfg, &act) == nullptr);
        CHECK(act == qi::DbusRewriteAction::PassThrough);
        dbus_message_unref(okm);
      }

      // KWallet writes ALL blocked
      for (const char* mem : {"createFolder", "writePassword", "writeEntry", "writeMap",
                              "removeEntry", "removeFolder", "renameEntry", "changePassword",
                              "deleteWallet"}) {
        DBusMessage* wm = MakeKWalletMsg(dest, "/modules/kwalletd6", mem, 7,
                                         {"Chromium Keys", "Chromium Safe Storage", "secret", "Qi"});
        DBusMessage* bl = qi::RewriteKeyringDbusMessage(wm, chrome_cfg, &act);
        CHECK(act == qi::DbusRewriteAction::Blocked && bl != nullptr);
        CHECK(std::strcmp(dbus_message_get_member(bl), "QiBlockedKeyringWrite") == 0);
        CHECK(std::strcmp(dbus_message_get_signature(bl), "") == 0);
        dbus_message_unref(bl);
        dbus_message_unref(wm);
      }
    }

    // 13d. XDG Secret portal untouched & malformed signatures safe
    {
      DBusMessage* portal = dbus_message_new_method_call(
          "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
          "org.freedesktop.portal.Secret", "RetrieveSecret");
      qi::DbusRewriteAction act = qi::DbusRewriteAction::Blocked;
      CHECK(qi::RewriteKeyringDbusMessage(portal, chrome_cfg, &act) == nullptr);
      CHECK(act == qi::DbusRewriteAction::PassThrough);
      dbus_message_unref(portal);

      DBusMessage* bad = dbus_message_new_method_call(
          "org.freedesktop.secrets", "/org/freedesktop/secrets/collection/login",
          "org.freedesktop.Secret.Collection", "SearchItems");
      dbus_int32_t bogus = 123;
      dbus_message_append_args(bad, DBUS_TYPE_INT32, &bogus, DBUS_TYPE_INVALID);
      CHECK(qi::RewriteKeyringDbusMessage(bad, chrome_cfg, &act) == nullptr);
      CHECK(act == qi::DbusRewriteAction::PassThrough);
      dbus_message_unref(bad);
    }
  }

  // 14. Per-root workspace key, legacy migration, AddWindow(profile) & ephemeral snapshot
  {
    fs::path st = tmp / "state-mig";
    fs::create_directories(st);
    std::string ws_chrom = qi::WorkspaceDirForRoot(st.string(), "chromium", "/home/u/.config/chromium");
    std::string ws_chrome =
        qi::WorkspaceDirForRoot(st.string(), "google-chrome", "/home/u/.config/google-chrome");
    std::string ws_chrome_custom =
        qi::WorkspaceDirForRoot(st.string(), "custom", "/home/u/.config/google-chrome");
    CHECK(ws_chrom != ws_chrome);
    CHECK(ws_chrome == ws_chrome_custom);

    // Default-only legacy workspace.json must NOT be stolen by non-fallback root!
    fs::path st_def = tmp / "state-mig-default";
    fs::create_directories(st_def);
    std::ofstream(st_def / "workspace.json")
        << R"({"clean_exit":true,"spaces":[{"id":"sp1","name":"Personal","icon":"P","color_key":"accent","profile":"Default"}],"windows":[],"tabs":[],"favorites":[],"folders":[],"archive":[]})";
    std::string ws_brave_def = qi::WorkspaceDirForRoot(st_def.string(), "brave", "/home/u/.config/Brave");
    CHECK(!qi::MigrateLegacyWorkspaceIfNeeded(st_def.string(), ws_brave_def, {"Default"}, false));
    CHECK(fs::exists(st_def / "workspace.json"));

    // Legacy workspace.json with non-Default Profile 2 + clean-exit marker
    std::ofstream(st / "workspace.json")
        << R"({"clean_exit":true,"spaces":[{"id":"sp1","name":"Work","icon":"W","color_key":"blue","profile":"Profile 2"}],"windows":[],"tabs":[],"favorites":[],"folders":[],"archive":[]})";
    std::ofstream(st / "clean-exit") << "1\n";

    // Wrong root (only has Default) does NOT claim migration when not fallback
    CHECK(!qi::MigrateLegacyWorkspaceIfNeeded(st.string(), ws_chrome, {"Default"}, false));
    CHECK(fs::exists(st / "workspace.json"));

    // Matching root (has Default and Profile 2) claims migration + copies clean-exit + leaves .bak
    CHECK(qi::MigrateLegacyWorkspaceIfNeeded(st.string(), ws_chrom, {"Default", "Profile 2"}, false));
    CHECK(fs::exists(fs::path(ws_chrom) / "workspace.json"));
    CHECK(fs::exists(fs::path(ws_chrom) / "clean-exit"));
    CHECK(!fs::exists(st / "workspace.json"));
    CHECK(fs::exists(st / "workspace.json.bak"));

    // PrepareSession on migrated dir sees clean-exit -> NO false crash recovery!
    qi::Workspace::ResetStore();
    CHECK(!qi::Workspace::PrepareSession(ws_chrom, "Default"));

    // AddWindow(profile) picks matching Space or creates one (with UTF-8 icon!), and honors preferred_space_id
    fs::path ws_prof = tmp / "ws-prof";
    fs::create_directories(ws_prof);
    qi::Workspace::ResetStore();
    {
      qi::Workspace w1;
      w1.Load(ws_prof.string(), "Default", "", "", "Personal");
      CHECK(w1.ActiveProfileDir() == "Default");
      auto& sp2 = w1.CreateSpace("Personal 2", "2", "green", "Default");
      qi::Workspace w_same;
      w_same.Load(ws_prof.string(), "Default", "", sp2.id, "Personal");
      CHECK(w_same.ActiveSpaceId() == sp2.id);

      qi::Workspace w_other;
      w_other.Load(ws_prof.string(), "Profile 3", "", "", "\xC3\x89lodie");
      CHECK(w_other.ActiveProfileDir() == "Profile 3");
      CHECK(w_other.FindSpace(w_other.ActiveSpaceId())->name == "\xC3\x89lodie");
      CHECK(w_other.FindSpace(w_other.ActiveSpaceId())->icon == "\xC3\x89");
      w1.AddTab(w1.ActiveSpaceId(), "https://live.example/", "Live");
      w1.Save();
      qi::Workspace::MarkCleanExit();
    }
    // Snapshot ephemeral window shares Spaces/Favorites without clobbering live windows or clean_exit
    qi::Workspace::ResetStore();
    {
      qi::Workspace snap_w;
      snap_w.Load(ws_prof.string(), "Profile 3", "", "", "\xC3\x89lodie", true);
      snap_w.AddTab(snap_w.ActiveSpaceId(), "https://snap.example/", "Snap");
      snap_w.AddFavorite("https://shared-fav.example/", "SharedFav");
      snap_w.Save();
    }
    qi::Workspace::ResetStore();
    {
      CHECK(!qi::Workspace::PrepareSession(ws_prof.string(), "Default"));
      bool saw_live = false;
      bool saw_snap = false;
      for (const auto& wid : qi::Workspace::SessionWindowIds()) {
        qi::Workspace w;
        w.Load(ws_prof.string(), "Default", wid);
        for (const auto& t : w.Tabs()) {
          if (t.url == "https://live.example/") saw_live = true;
          if (t.url == "https://snap.example/") saw_snap = true;
        }
      }
      CHECK(saw_live && !saw_snap);
      qi::Workspace fav_chk;
      fav_chk.Load(ws_prof.string(), "Default", "");
      bool saw_fav = false;
      for (const auto& f : fav_chk.Favorites()) {
        if (f.url == "https://shared-fav.example/") saw_fav = true;
      }
      CHECK(saw_fav);
    }
    // Snapshot-first on brand-new dir writes clean-exit so next live run doesn't false-crash
    fs::path ws_snap_first = tmp / "ws-snap-first";
    fs::create_directories(ws_snap_first);
    qi::Workspace::ResetStore();
    {
      qi::Workspace sw;
      sw.Load(ws_snap_first.string(), "Default", "", "", "Personal", true);
      sw.AddFavorite("https://first.example/", "First");
      sw.Save();
    }
    qi::Workspace::ResetStore();
    CHECK(!qi::Workspace::PrepareSession(ws_snap_first.string(), "Default"));
    qi::Workspace::ResetStore();
  }

  // 15. Real safety.cc: CopyUserDataDir, PatchStartupPref, SessionHold, LockHolder, LastVersion
  {
    qi::ResetSafetyStateForTest();
    fs::path src = tmp / "copy-src";
    fs::path dst = tmp / "copy-dst";
    fs::path outside = tmp / "outside-secret.txt";
    fs::create_directories(src / "Default" / "Cache");
    std::ofstream(outside) << "MUST_NOT_BE_COPIED";
    std::ofstream(src / "Local State") << R"({"profile":{"last_used":"Default"}})";
    std::ofstream(src / "Default" / "Preferences")
        << R"({"session":{},"protection":{"macs":{"session":{"restore_on_startup":"HMAC123"}}}})";
    std::ofstream(src / "Default" / "Cache" / "junk.bin") << "skipme";
    std::ofstream(src / "RunningChromeVersion") << "158";
    ::symlink("host-999999", (src / "SingletonLock").c_str());
    ::symlink("/nonexistent/dangling/target", (src / "dangling-link").c_str());
    ::symlink(outside.c_str(), (src / "escape-link").c_str());
    ::symlink(src.c_str(), (src / "Default" / "loop-dir").c_str());
    ::mkfifo((src / "Default" / "test.fifo").c_str(), 0600);

    std::string err;
    // Strict mode (backup path) MUST fail on dangling/outside symlinks!
    fs::path dst_strict = tmp / "copy-dst-strict";
    CHECK(!qi::CopyUserDataDir(src.string(), dst_strict.string(), &err, false));

    // Snapshot mode skips dangling/outside symlinks safely (check with symlink_status!)
    CHECK(qi::CopyUserDataDir(src.string(), dst.string(), &err, true));
    CHECK(fs::exists(dst / "Local State"));
    CHECK(fs::exists(dst / "Default" / "Preferences"));
    CHECK(!fs::exists(fs::symlink_status(dst / "Default" / "Cache")));
    CHECK(!fs::exists(fs::symlink_status(dst / "SingletonLock")));
    CHECK(!fs::exists(fs::symlink_status(dst / "RunningChromeVersion")));
    CHECK(!fs::exists(fs::symlink_status(dst / "dangling-link")));
    CHECK(!fs::exists(fs::symlink_status(dst / "escape-link")));
    CHECK(!fs::exists(fs::symlink_status(dst / "Default" / "test.fifo")));
    struct stat dst_st {};
    CHECK(::stat(dst.c_str(), &dst_st) == 0 && (dst_st.st_mode & 0777) == 0700);

    // SnapshotClobbersSource catches direct & symlinked nesting, allows sibling/prefix dirs
    CHECK(qi::SnapshotClobbersSource(src.string(), (src / "sub").string()));
    CHECK(!qi::SnapshotClobbersSource(src.string(), (tmp / "copy-src2").string()));
    CHECK(!qi::SnapshotClobbersSource(src.string(), (tmp / "other-dir").string()));
    fs::path sym_dest = tmp / "sym-into-src";
    ::symlink(src.c_str(), sym_dest.c_str());
    CHECK(qi::SnapshotClobbersSource(src.string(), sym_dest.string()));

    // PatchStartupPref: empty session:{} + HMAC protection.macs untouched + had=false removal
    fs::path pref = dst / "Default" / "Preferences";
    CHECK(qi::PatchStartupPref(pref.string(), true, 1));
    std::string ptext = ReadAllStr(pref);
    CHECK(ptext.find("\"restore_on_startup\":1") != std::string::npos);
    CHECK(ptext.find("\"restore_on_startup\":\"HMAC123\"") != std::string::npos);
    CHECK(qi::PatchStartupPref(pref.string(), true, 4));
    CHECK(ReadAllStr(pref).find("\"restore_on_startup\":4") != std::string::npos);
    CHECK(qi::PatchStartupPref(pref.string(), false, 0));
    ptext = ReadAllStr(pref);
    CHECK(ptext.find("\"restore_on_startup\":4") == std::string::npos);
    CHECK(ptext.find("\"restore_on_startup\":\"HMAC123\"") != std::string::npos);

    // HoldBrowserSessions & ReleaseBrowserSessions
    fs::path sess_root = tmp / "sess-root";
    fs::create_directories(sess_root / "Default" / "Sessions");
    std::ofstream(sess_root / "Default" / "Sessions" / "Tabs_1") << "tabdata";
    std::ofstream(sess_root / "Default" / "Current Session") << "curdata";
    std::ofstream(sess_root / "Last Version") << "158.0.8127.107";
    CHECK(qi::HoldBrowserSessions(sess_root.string()));
    CHECK(!fs::exists(sess_root / "Default" / "Sessions"));
    CHECK(fs::exists(sess_root / "Default" / ".qi-session-hold" / "Sessions" / "Tabs_1"));
    qi::ReleaseBrowserSessions(sess_root.string());
    CHECK(fs::exists(sess_root / "Default" / "Sessions" / "Tabs_1"));
    CHECK(!fs::exists(sess_root / "Default" / ".qi-session-hold"));

    // Last Version restore
    qi::RememberLastVersion(sess_root.string(), false);
    std::ofstream(sess_root / "Last Version") << "156.0.8078.88";
    qi::RestoreLastVersion();
    CHECK(ReadAllStr(sess_root / "Last Version") == "158.0.8127.107");

    // LiveLockHolder: live child PID vs reaped dead PID vs other-host vs own-PID vs malformed
    char host[256] = {};
    ::gethostname(host, sizeof(host) - 1);
    fs::path lock_dir = tmp / "lock-test";
    fs::create_directories(lock_dir);
    fs::path slock = lock_dir / "SingletonLock";

    pid_t live_pid = sb.SpawnSleeper();
    CHECK(live_pid > 0);
    ::symlink((std::string(host) + "-" + std::to_string(live_pid)).c_str(), slock.c_str());
    CHECK(!qi::LiveLockHolder(lock_dir.string()).empty());

    sb.KillChild(live_pid);
    CHECK(qi::LiveLockHolder(lock_dir.string()).empty());  // stale dead PID!

    ::unlink(slock.c_str());
    ::symlink("other-host.invalid-12345", slock.c_str());
    CHECK(qi::LiveLockHolder(lock_dir.string()).find("another computer") != std::string::npos);

    ::unlink(slock.c_str());
    ::symlink((std::string(host) + "-" + std::to_string(getpid())).c_str(), slock.c_str());
    CHECK(qi::LiveLockHolder(lock_dir.string()).empty());  // own PID

    ::unlink(slock.c_str());
    ::symlink("malformed_no_dash", slock.c_str());
    CHECK(qi::LiveLockHolder(lock_dir.string()).empty());
  }

  // 16. Daily-driver persistence, URL/blocker, link-preview, mini_json & ACP hardening
  {
    auto count_tmp_files = [](const fs::path& dir) {
      int n = 0;
      std::error_code ec;
      for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().filename().string().rfind(".qi.tmp.", 0) == 0) ++n;
      }
      return n;
    };

    // 16a. Atomic symlink-safe SaveConfig, ReadRegularFileNoFollow & TOML round-trip
    {
      fs::path cdir = tmp / "cfg-hardening";
      fs::create_directories(cdir);
      fs::path cpath = cdir / "config.toml";
      {
        std::ofstream out(cpath);
        out << "# Header comment\r\n"
            << "sidebar_width = 5000000000\r\n"
            << "archive_after_hours = 99999999999999999999999999\r\n"
            << "[agent]\r\n"
            << "acp_harness = \"codex-acp\"\r\n"
            << "[custom_section]\r\n"
            << "keep_me = \"yes\"\r\n";
      }
      auto c = qi::LoadConfig(cpath.string());
      CHECK(c.sidebar_width == 440);       // 64-bit long clamped to hi (no 32-bit int wrap!)
      CHECK(c.archive_after_hours == 12);  // ERANGE falls back to default 12

      c.agent_acp_custom_args = "  --prompt \"hello \\\\ world\" --flag 'a b'  ";
      CHECK(qi::SaveConfig(c, cpath.string()));
      struct stat st {};
      CHECK(::lstat(cpath.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
      CHECK(count_tmp_files(cdir) == 0);

      auto c2 = qi::LoadConfig(cpath.string());
      CHECK(c2.agent_acp_custom_args == c.agent_acp_custom_args);
      std::string saved_toml = ReadAllStr(cpath);
      CHECK(saved_toml.find("# Header comment") != std::string::npos);
      CHECK(saved_toml.find("[custom_section]") != std::string::npos);
      CHECK(saved_toml.find("keep_me = \"yes\"") != std::string::npos);
      // Verify agent keys were flushed BEFORE [custom_section], not appended under it.
      CHECK(saved_toml.find("acp_custom_args") < saved_toml.find("[custom_section]"));

      // TOML-escaped control characters (\n, \t, \u0001, \u0000) in acp_custom_args are decoded and rejected.
      for (const char* bad_toml_args : {
               "[agent]\nacp_custom_args = \"--a\\nb\"\n",
               "[agent]\nacp_custom_args = \"--a\\tb\"\n",
               "[agent]\nacp_custom_args = \"--a\\u0001b\"\n",
               "[agent]\nacp_custom_args = \"--a\\u0000b\"\n",
           }) {
        fs::path bad_p = cdir / "bad-args.toml";
        std::ofstream(bad_p, std::ios::trunc) << bad_toml_args;
        auto bad_c = qi::LoadConfig(bad_p.string());
        CHECK(bad_c.agent_acp_custom_args.empty());
      }

      // Refuse existing-victim symlink target (victim untouched, zero temp files!)
      fs::path victim = tmp / "cfg-victim.txt";
      std::ofstream(victim) << "DO_NOT_TOUCH";
      fs::path sym_cfg = cdir / "sym-config.toml";
      ::symlink(victim.c_str(), sym_cfg.c_str());
      CHECK(!qi::SaveConfig(c, sym_cfg.string()));
      CHECK(ReadAllStr(victim) == "DO_NOT_TOUCH");
      CHECK(count_tmp_files(cdir) == 0);

      // Refuse dangling symlink target
      fs::path dang_target = tmp / "never-created.toml";
      fs::path dang_cfg = cdir / "dang-config.toml";
      ::symlink(dang_target.c_str(), dang_cfg.c_str());
      CHECK(!qi::SaveConfig(c, dang_cfg.string()));
      CHECK(!fs::exists(dang_target));
      CHECK(count_tmp_files(cdir) == 0);

      // Refuse symlinked parent dir
      fs::path real_pdir = tmp / "real-pdir";
      fs::create_directories(real_pdir);
      fs::path sym_pdir = tmp / "sym-pdir";
      ::symlink(real_pdir.c_str(), sym_pdir.c_str());
      CHECK(!qi::SaveConfig(c, (sym_pdir / "config.toml").string()));
      CHECK(!fs::exists(real_pdir / "config.toml"));

      // ReadRegularFileNoFollow refuses FIFO without hanging and enforces max_bytes without truncation
      fs::path fifo_p = cdir / "test.fifo";
      ::mkfifo(fifo_p.c_str(), 0600);
      std::string dummy;
      bool existed = false;
      CHECK(!qi::ReadRegularFileNoFollow(fifo_p.string(), &dummy, &existed));
      CHECK(!qi::SaveConfig(c, fifo_p.string()));
      CHECK(!qi::ReadRegularFileNoFollow(cpath.string(), &dummy, &existed, 8));
    }

    // 16b. URL / host normalization, strict scheme allowlist & HasAgentApiKey
    {
      qi::Config ucfg;
      ucfg.search = "https://kagi.com/search?q={}";

      CHECK(qi::LooksLikeUrl("HTTPS://Example.COM/Path"));
      CHECK(qi::NormalizeInputToUrl("HTTPS://Example.COM/Path", ucfg) == "https://Example.COM/Path");
      CHECK(qi::NormalizeInputToUrl("CHROME://Extensions", ucfg) == "chrome://Extensions");
      CHECK(qi::NormalizeInputToUrl("ABOUT:blank", ucfg) == "about:blank");
      CHECK(qi::NormalizeInputToUrl("QI://ui/newtab.html", ucfg) == "qi://ui/newtab.html");
      CHECK(qi::LooksLikeUrl("LOCALHOST:3000"));
      CHECK(qi::NormalizeInputToUrl("LOCALHOST:3000", ucfg) == "http://LOCALHOST:3000");
      CHECK(qi::NormalizeInputToUrl("app.localhost:3000", ucfg) == "http://app.localhost:3000");
      CHECK(qi::NormalizeInputToUrl("LOCALHOST.:8080/api", ucfg) == "http://LOCALHOST.:8080/api");
      CHECK(qi::LooksLikeUrl("example.com."));
      CHECK(qi::NormalizeInputToUrl("example.com.", ucfg) == "https://example.com.");
      CHECK(qi::NormalizeInputToUrl("Example.COM.:8443/p", ucfg) == "https://Example.COM.:8443/p");
      CHECK(!qi::LooksLikeUrl("e.g."));
      CHECK(!qi::LooksLikeUrl("foo."));
      CHECK(!qi::LooksLikeUrl("3.14"));
      CHECK(!qi::LooksLikeUrl(".hidden"));
      CHECK(!qi::LooksLikeUrl("a..b.com"));
      CHECK(!qi::LooksLikeUrl("example.com:99999"));
      CHECK(!qi::LooksLikeUrl("example.com:abc"));
      CHECK(!qi::LooksLikeUrl("127.0.0.1foo"));
      CHECK(qi::NormalizeInputToUrl("127.0.0.1:8000", ucfg) == "http://127.0.0.1:8000");
      CHECK(qi::NormalizeInputToUrl("[::1]:8080/api", ucfg) == "http://[::1]:8080/api");
      CHECK(qi::NormalizeInputToUrl("[2001:db8::1]:8443", ucfg) == "https://[2001:db8::1]:8443");
      CHECK(qi::LooksLikeUrl("youtube.com/@mkbhd"));
      CHECK(qi::LooksLikeUrl("npmjs.com/package/@scope/pkg"));
      CHECK(qi::LooksLikeUrl("en.wikipedia.org/wiki/C++:_Title"));
      CHECK(qi::LooksLikeUrl("http://router/status"));
      CHECK(qi::LooksLikeUrl("https://user@example.com/path"));
      CHECK(!qi::LooksLikeUrl("alice@example.com"));
      CHECK(!qi::LooksLikeUrl("google.com@evil.com"));
      CHECK(!qi::LooksLikeUrl("what does https:// mean"));
      CHECK(qi::NormalizeInputToUrl("what does https:// mean", ucfg).rfind("https://kagi.com/search?q=", 0) == 0);

      // Control chars never pass through as raw URLs
      std::string ctrl_out = qi::NormalizeInputToUrl("https://example.com\r\nX-Hdr: 1", ucfg);
      CHECK(ctrl_out.rfind("https://kagi.com/search?q=", 0) == 0);
      CHECK(ctrl_out.find('\r') == std::string::npos && ctrl_out.find('\n') == std::string::npos);
      CHECK(qi::NormalizeInputToUrl("\x01\x02", ucfg) == "qi://ui/newtab.html");

      // Strict scheme allowlist blocks javascript:, vbscript:, data:, blob:, smb:, empty internal targets
      for (const char* bad : {"javascript:alert(1)",
                              "javascript:alert(document.cookie)",
                              "javascript://%0aalert(1)",
                              "vbscript:msgbox(1)",
                              "data:text/html,<script>1</script>",
                              "blob:https://example.com/id",
                              "smb://host/share",
                              "chrome://",
                              "qi://",
                              "about:",
                              "about://blank",
                              "chrome://user@settings",
                              "file://evil.com/etc/passwd",
                              "file://localhost.evil.com/x",
                              "file://localhost@evil.com/x",
                              "file:////evil/share",
                              "file:///\\evil/share"}) {
        CHECK(!qi::LooksLikeUrl(bad));
        CHECK(qi::NormalizeInputToUrl(bad, ucfg).rfind("https://kagi.com/search?q=", 0) == 0);
      }
      CHECK(qi::NormalizeInputToUrl("FILE:///tmp/a.html", ucfg) == "file:///tmp/a.html");
      CHECK(qi::NormalizeInputToUrl("FILE://LOCALHOST/tmp/a.html", ucfg) == "file://localhost/tmp/a.html");
      CHECK(qi::NormalizeInputToUrl("/home/user/My Doc.html", ucfg) == "file:///home/user/My Doc.html");
      CHECK(qi::NormalizeInputToUrl("//evil.com/x", ucfg).rfind("https://kagi.com/search?q=", 0) == 0);
      CHECK(qi::NormalizeInputToUrl("/\\evil.com/x", ucfg).rfind("https://kagi.com/search?q=", 0) == 0);

      // HasAgentApiKey host check (zero substring spoofing!)
      qi::Config kcfg;
      kcfg.agent_endpoint = "http://localhost:11434/v1";
      CHECK(qi::HasAgentApiKey(kcfg));
      kcfg.agent_endpoint = "http://127.0.0.1:8080/v1";
      CHECK(qi::HasAgentApiKey(kcfg));
      kcfg.agent_endpoint = "http://[::1]:11434/v1";
      CHECK(qi::HasAgentApiKey(kcfg));
      kcfg.agent_endpoint = "https://localhost.evil.com/v1";
      CHECK(!qi::HasAgentApiKey(kcfg));
      kcfg.agent_endpoint = "https://evil.com/?x=127.0.0.1";
      CHECK(!qi::HasAgentApiKey(kcfg));
    }

    // 16c. Blocker host/scheme/backslash/root-dot/selector/atomic-save hardening
    {
      CHECK(qi::Blocker::ExtractHost("HTTPS://AD.DOUBLECLICK.NET.:443/ad.js") == "ad.doubleclick.net");
      CHECK(qi::Blocker::ExtractHost("https://u:p@doubleclick.net:443/x") == "doubleclick.net");
      CHECK(qi::Blocker::ExtractHost("https://doubleclick.net\\foo") == "doubleclick.net");
      CHECK(qi::Blocker::ExtractHost("http://127.0.0.1\\@example.com/") == "127.0.0.1");
      CHECK(qi::Blocker::ExtractHost("https://doubleclick.net:/ad.js") == "doubleclick.net");
      CHECK(qi::Blocker::ExtractHost("https://doubleclick.net/ad.js?q=a b") == "doubleclick.net");
      CHECK(qi::Blocker::ExtractHost("http://[::1]:8080/x") == "[::1]");
      CHECK(qi::Blocker::ExtractHost("http://[::1").empty());
      CHECK(qi::Blocker::ExtractHost("http://[::1]junk/").empty());
      CHECK(qi::Blocker::ExtractHost("http://example.com:99999/").empty());
      CHECK(qi::Blocker::ExtractHost("://doubleclick.net/").empty());
      CHECK(qi::Blocker::ExtractHost("https://doubleclick.net/ad.js\n").empty());

      fs::path bdir1 = tmp / "blocker-1";
      auto& blk = qi::Blocker::Instance();
      blk.Load(bdir1.string());
      CHECK(blk.ShouldBlock("HTTPS://doubleclick.net/ad.js", "example.com"));
      CHECK(blk.ShouldBlock("https://doubleclick.net./ad.js", "example.com"));
      CHECK(blk.ShouldBlock("https://doubleclick.net\\foo", "example.com"));
      CHECK(blk.ShouldBlock("https://doubleclick.net/ad.js?q=a b", "example.com"));
      CHECK(blk.ShouldBlock("https://u:p@pagead2.googlesyndication.com:443/x", "example.com"));

      blk.SetSiteAllowed("WWW.Example.COM.", true);
      CHECK(blk.IsSiteAllowed("example.com"));
      CHECK(!blk.ShouldBlock("https://doubleclick.net./ad.js", "www.example.com."));
      struct stat bst {};
      CHECK(::lstat((bdir1 / "blocker-allow.txt").c_str(), &bst) == 0 && (bst.st_mode & 0777) == 0600);
      CHECK(::lstat((bdir1 / "hidden-elements.tsv").c_str(), &bst) == 0 && (bst.st_mode & 0777) == 0600);
      CHECK(count_tmp_files(bdir1) == 0);

      // Hidden-selector sanitization (TSV & CSS @import/brace/comment/tag injection)
      blk.AddHiddenSelector("Example.COM.", "  #ad-banner  ");
      blk.AddHiddenSelector("example.com", ".promo > div:nth-of-type(2)");
      blk.AddHiddenSelector("example.com", ".\\@container");
      blk.AddHiddenSelector("example.com", ".ad\nevil.com\tbody");
      blk.AddHiddenSelector("example.com", ".ad\tcol");
      blk.AddHiddenSelector("example.com", "@import url(https://evil.com/x.css)");
      blk.AddHiddenSelector("example.com", ".a { color: red }");
      blk.AddHiddenSelector("example.com", ".a; .b");
      blk.AddHiddenSelector("example.com", ".a /* comment */");
      blk.AddHiddenSelector("example.com", "</STYLE><script>");
      blk.AddHiddenSelector("example.com", std::string(600, 'a'));
      auto sels = blk.HiddenSelectorsFor("www.example.com.");
      CHECK(sels.size() == 3);
      CHECK(sels[0] == "#ad-banner" && sels[1] == ".promo > div:nth-of-type(2)" && sels[2] == ".\\@container");

      // CRLF Load + dedup + poisoned line filtering
      fs::path bdir2 = tmp / "blocker-2";
      fs::create_directories(bdir2);
      {
        std::ofstream out(bdir2 / "hidden-elements.tsv");
        out << "WWW.News.ORG.\t.banner\r\n"
            << "news.org\t.banner\r\n"
            << "news.org\t@import url(x)\r\n"
            << "news.org\t.bad{color:red}\r\n";
      }
      blk.Load(bdir2.string());
      auto loaded_sels = blk.HiddenSelectorsFor("news.org");
      CHECK(loaded_sels.size() == 1 && loaded_sels[0] == ".banner");

      // Symlink refusal on Blocker::Save (file & parent dir)
      fs::path bdir3 = tmp / "blocker-sym";
      fs::create_directories(bdir3);
      fs::path bvictim = tmp / "blocker-victim.txt";
      std::ofstream(bvictim) << "KEEP_INTACT";
      ::symlink(bvictim.c_str(), (bdir3 / "blocker-allow.txt").c_str());
      blk.Load(bdir3.string());
      CHECK(!blk.Save());
      CHECK(ReadAllStr(bvictim) == "KEEP_INTACT");
      CHECK(count_tmp_files(bdir3) == 0);

      fs::path bsym_dir = tmp / "blocker-sym-dir";
      ::symlink(bdir2.c_str(), bsym_dir.c_str());
      blk.Load(bsym_dir.string());
      CHECK(!blk.Save());
    }

    // 16d. Link Preview SSRF URL validation, redirect resolution, entity decoding & UTF-8 truncation
    {
      CHECK(qi::IsSafeLinkPreviewUrl("https://example.com/article"));
      CHECK(qi::IsSafeLinkPreviewUrl("HTTPS://GitHub.COM/org/repo"));
      CHECK(qi::IsSafeLinkPreviewUrl("https://youtube.com/@mkbhd"));
      CHECK(qi::IsSafeLinkPreviewUrl("https://www.npmjs.com/package/@scope/pkg"));
      CHECK(qi::IsSafeLinkPreviewUrl("https://example.com./page"));
      CHECK(qi::IsSafeLinkPreviewUrl("http://[2001:4860:4860::8888]/"));

      for (const char* unsafe : {"file:///etc/passwd",
                                 "chrome://settings",
                                 "qi://ui/newtab.html",
                                 "javascript:alert(1)",
                                 "data:text/html,hi",
                                 "https://user:pass@example.com/",
                                 "http://127.0.0.1\\@example.com/",
                                 "http://localhost/",
                                 "http://localhost./",
                                 "http://sub.localhost/",
                                 "http://printer.local/",
                                 "http://metadata.google.internal/",
                                 "http://metadata/",
                                 "http://127.0.0.1/",
                                 "http://127.0.0.1./",
                                 "http://0.0.0.0/",
                                 "http://10.0.0.1/",
                                 "http://172.16.0.1/",
                                 "http://192.168.1.1/",
                                 "http://100.64.0.1/",
                                 "http://169.254.169.254/latest/meta-data/",
                                 "http://224.0.0.1/",
                                 "http://2130706433/",
                                 "http://0x7f000001/",
                                 "http://0177.0.0.1/",
                                 "http://127.1/",
                                 "http://[::1]/",
                                 "http://[::]/",
                                 "http://[::127.0.0.1]/",
                                 "http://[::ffff:127.0.0.1]/",
                                 "http://[::ffff:7f00:1]/",
                                 "http://[::ffff:169.254.169.254]/",
                                 "http://[fd00:ec2::254]/",
                                 "http://[fe80::1]/",
                                 "http://[fe80::1%25eth0]/",
                                 "http://[ff02::1]/",
                                 "http://[64:ff9b::127.0.0.1]/",
                                 "https://example.com/a\r\nb",
                                 "https://example.com/a b"}) {
        CHECK(!qi::IsSafeLinkPreviewUrl(unsafe));
      }

      // Redirect resolution (including protocol-relative //127.0.0.1 catch)
      std::string redir_priv = qi::ResolveRedirectUrl("https://example.com/a/b", "//127.0.0.1/admin");
      CHECK(redir_priv == "https://127.0.0.1/admin");
      CHECK(!qi::IsSafeLinkPreviewUrl(redir_priv));
      CHECK(qi::ResolveRedirectUrl("https://example.com/a/b", "/next") == "https://example.com/next");
      CHECK(qi::ResolveRedirectUrl("https://example.com/a/b", "c.html") == "https://example.com/a/c.html");

      // Single-pass HTML entity decoding (NO double-decode!)
      CHECK(qi::DecodeHtmlEntities("&amp;lt;script&amp;gt;") == "&lt;script&gt;");
      CHECK(qi::DecodeHtmlEntities("&amp;#39;") == "&#39;");
      CHECK(qi::DecodeHtmlEntities("A&#x27;s &amp; &#66; &#0; &#xD800; &#999999999;") == "A's & B");

      // UTF-8 boundary-safe truncation (never splits multi-byte sequences!)
      std::string utf8_mix = "abc\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x9A\x80z";  // 3 + 2 + 3 + 4 + 1 = 13 bytes
      std::string tr1 = qi::TruncateUtf8(utf8_mix, 10, "...");             // limit=7 -> fits "abc"(3)+"é"(2)=5 (next "中" is 3 -> 8>7)
      CHECK(tr1 == "abc\xC3\xA9...");
      CHECK(tr1.size() <= 10);
      std::string tr2 = qi::TruncateUtf8(utf8_mix, 11, "...");             // limit=8 -> fits "abcé中"(8)
      CHECK(tr2 == "abc\xC3\xA9\xE4\xB8\xAD...");
      CHECK(tr2.size() <= 11);

      // ParseHtmlMetadata: sequential attr tokenizer, tag boundaries, quote-aware '>', safe og:image
      std::string html =
          "<html><head>"
          "<titlebar>Wrong</titlebar>"
          "<title>Real &amp;lt;Title&amp;gt;</title>"
          "<meta data-name=\"bogus\" name = \"description\" content=\"a > b &amp; c\">"
          "<meta property=\"og:image\" content=\"http://127.0.0.1:8080/internal.png\">"
          "</head></html>";
      auto meta1 = qi::ParseHtmlMetadata("https://example.com/p", html);
      CHECK(meta1.ok);
      CHECK(meta1.title == "Real &lt;Title&gt;");
      CHECK(meta1.description == "a > b & c");
      CHECK(meta1.image.empty());  // unsafe loopback og:image rejected!
      CHECK(meta1.ToJson().find("Real &lt;Title&gt;") != std::string::npos);

      std::string html2 =
          "<meta property=\"og:image\" content=\"https://cdn.example.com/img.png\">";
      auto meta2 = qi::ParseHtmlMetadata("https://example.com/p", html2);
      CHECK(meta2.image == "https://cdn.example.com/img.png");
    }

    // 16e. mini_json numeric overflow / IEEE-754 int64 boundary UB guards
    {
      qi::JsonValue j;
      CHECK(qi::ParseJson(R"({"big":1e300,"edge":9223372036854775808,"ok":42})", &j));
      CHECK(j.GetInt("ok", -7) == 42);
      CHECK(j.GetInt("big", -7) == -7);
      CHECK(j.GetInt("edge", -7) == -7);
      qi::JsonValue ovf;
      CHECK(!qi::ParseJson("{\"x\":1e400}", &ovf));
    }

    // 16f. ACP env sanitization, mise traversal/escape, malformed JSON-RPC & >4 MiB line cap
    {
      std::string e1 = "HOME=/home/test";
      std::string e2 = "PATH=/old/bin";
      std::string e3 = "ELECTRON_RUN_AS_NODE=1";
      std::string e4 = "APPDIR=/tmp/app";
      std::string e5 = "APPIMAGE=/tmp/app.AppImage";
      std::string e6 = "OWD=/tmp";
      std::string e7 = "LD_LIBRARY_PATH=/evil";
      std::string e8 = "LD_PRELOAD=/evil.so";
      std::string e9 = "QI_KEYRING_APP=chrome";
      std::string e10 = "USER=michael";
      char* raw_env[] = {e1.data(), e2.data(), e3.data(), e4.data(), e5.data(),
                         e6.data(), e7.data(), e8.data(), e9.data(), e10.data(), nullptr};
      auto child_env = qi::BuildAcpChildEnv(raw_env, "/clean/bin");
      CHECK(child_env.size() == 3);
      bool saw_home = false, saw_user = false, saw_path = false;
      for (const auto& s : child_env) {
        if (s == "HOME=/home/test") saw_home = true;
        if (s == "USER=michael") saw_user = true;
        if (s == "PATH=/clean/bin") saw_path = true;
      }
      CHECK(saw_home && saw_user && saw_path);

      // ExtractAcpRpcError handles malformed string error
      CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String("string boom")) == "string boom");

      // mise wrapper path traversal & latest symlink escape fail closed + zero MISE_DATA_DIR leak
      fs::path mhome = tmp / "mise-sec";
      fs::path mbin = mhome / "bin";
      fs::path minstall = mhome / "installs";
      fs::path moutside = tmp / "mise-outside";
      fs::create_directories(mbin);
      fs::create_directories(minstall / "gemini");
      fs::create_directories(moutside);
      auto mk_ex = [](const fs::path& p, const std::string& body) {
        std::ofstream out(p);
        out << body;
        out.close();
        ::chmod(p.c_str(), 0755);
      };
      mk_ex(moutside / "claude", "#!/bin/sh\nexit 0\n");
      mk_ex(moutside / "gemini", "#!/bin/sh\nexit 0\n");
      mk_ex(mbin / "claude", "#!/bin/bash\nexec mise x \"../../mise-outside\" -- claude \"$@\"\n");
      ::symlink(moutside.c_str(), (minstall / "gemini" / "latest").c_str());

      qi::AcpDiscoveryEnv menv{mhome.string(), mbin.string(), minstall.string()};
      CHECK(qi::ResolveInstalledExecutable("claude", &menv).empty());
      CHECK(qi::ResolveInstalledExecutable("gemini", &menv).empty());

      // Ambient MISE_DATA_DIR must NOT leak when env_override is supplied with empty mise_installs_dir
      fs::path ambient_mise = tmp / "ambient-mise";
      fs::create_directories(ambient_mise / "installs" / "opencode" / "1.0");
      mk_ex(ambient_mise / "installs" / "opencode" / "1.0" / "opencode", "#!/bin/sh\nexit 0\n");
      ::setenv("MISE_DATA_DIR", ambient_mise.c_str(), 1);
      qi::AcpDiscoveryEnv iso_env{mhome.string(), "", ""};
      CHECK(qi::ResolveInstalledExecutable("opencode", &iso_env).empty());
      ::unsetenv("MISE_DATA_DIR");

      // Mock malformed ACP server: string error, missing result+error, non-string method, >4 MiB line, empty sessionId
      fs::path bad_acp = tmp / "bad-acp.py";
      {
        std::ofstream out(bad_acp);
        out << R"PY(#!/usr/bin/env python3
import json, os, sys
mode = os.environ.get("QI_TEST_ACP_MODE", "normal")
for line in sys.stdin:
    line = line.strip()
    if not line: continue
    msg = json.loads(line)
    m = msg.get("method")
    mid = msg.get("id")
    try:
        if m == "initialize":
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"protocolVersion":1}}), flush=True)
        elif m == "session/new":
            sid = "" if mode == "empty_sid" else "s-ok"
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"sessionId":sid}}), flush=True)
        elif m == "session/prompt":
            text = msg["params"]["prompt"][0]["text"]
            if text == "str_err":
                print(json.dumps({"jsonrpc":"2.0","id":mid,"error":"string boom"}), flush=True)
            elif text == "empty_resp":
                print(json.dumps({"jsonrpc":"2.0","id":mid}), flush=True)
            elif text == "oversized":
                # Emit non-string method noise, then 4 MiB + 16 KiB unbroken line, then valid response.
                print(json.dumps({"jsonrpc":"2.0","id":mid,"method":123}), flush=True)
                sys.stdout.write("{" + ("x" * (4 * 1024 * 1024 + 16384)) + "\n")
                sys.stdout.flush()
                print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
    except BrokenPipeError:
        break
)PY";
      }
      ::chmod(bad_acp.c_str(), 0755);

      qi::AcpHarness bh;
      bh.id = "badmock";
      bh.name = "BadMock";
      bh.installed = true;
      bh.transport = "native";
      bh.command = bad_acp.string();

      // Symlinked acp-prefs.json must NOT overwrite victim file
      fs::path pvictim = tmp / "acp-victim.json";
      std::ofstream(pvictim) << "{\"keep\":true}";
      fs::path sym_prefs = tmp / "sym-acp-prefs.json";
      ::symlink(pvictim.c_str(), sym_prefs.c_str());

      {
        qi::AcpManager mgr(sym_prefs.string(), tmp.string());
        std::string err, stop;
        CHECK(mgr.ConnectSync(bh, "", "", &err));
        CHECK(ReadAllStr(pvictim) == "{\"keep\":true}");
        CHECK(!mgr.PromptSync("p1", "str_err", &stop, &err));
        CHECK(err == "string boom");
        CHECK(!mgr.PromptSync("p2", "empty_resp", &stop, &err));
        CHECK(err.find("Malformed") != std::string::npos);
        CHECK(mgr.PromptSync("p3", "oversized", &stop, &err));
        CHECK(stop == "end_turn");
        mgr.Shutdown();
      }
      {
        ::setenv("QI_TEST_ACP_MODE", "empty_sid", 1);
        qi::AcpManager mgr((tmp / "acp-empty-sid.json").string(), tmp.string());
        std::string err;
        CHECK(!mgr.ConnectSync(bh, "", "", &err));
        CHECK(err.find("empty sessionId") != std::string::npos);
        mgr.Shutdown();
        ::unsetenv("QI_TEST_ACP_MODE");
      }
    }

    // 17. Super shortcuts table: zero duplicates, zero Hyprland conflicts, editable guard, Ctrl filters
    {
      const auto& bindings = qi::AllShortcutBindings();
      CHECK(!bindings.empty());
      std::set<std::tuple<int, bool, bool, bool, bool>> seen;
      for (const auto& b : bindings) {
        CHECK(!b.ctrl);  // No Ctrl browser shortcuts remain in Qi's shortcut table
        auto key = std::make_tuple(b.key, b.super, b.ctrl, b.alt, b.shift);
        CHECK(seen.insert(key).second);
      }

      // Required bindings
      auto match_act = [&](int k, bool su, bool ct, bool al, bool sh, bool ed = false) -> std::string {
        const auto* d = qi::MatchShortcut(k, su, ct, al, sh, ed);
        return d ? d->action_id : "";
      };
      CHECK(match_act('T', true, false, false, false) == "new-tab");
      CHECK(match_act('L', true, false, false, false) == "focus-address");
      CHECK(match_act('W', true, false, false, false) == "close-tab");
      CHECK(match_act('Q', true, false, false, false) == "close-window");
      CHECK(match_act('J', true, false, true, false) == "next-tab");
      CHECK(match_act('K', true, false, true, false) == "prev-tab");
      CHECK(match_act(0x2E, true, false, false, false, false) == "nav-back");
      CHECK(match_act(0x08, true, false, false, false, false) == "nav-back");
      CHECK(match_act(0x2E, true, false, false, false, true).empty());
      CHECK(match_act(0x08, true, false, false, false, true).empty());
      CHECK(match_act(0xDB, true, false, false, false, true) == "nav-back");
      CHECK(match_act(0xDC, true, false, false, false, true) == "nav-forward");
      CHECK(match_act(0xE2, true, false, false, false, true) == "nav-forward");  // ISO backslash
      CHECK(match_act(0xDD, true, false, false, false, true) == "nav-forward");
      CHECK(match_act(0x7A, false, false, false, false) == "fullscreen");  // F11 (0x7A)
      CHECK(match_act(0xBE, true, false, false, false) == "open-settings");

      // Reserved live Hyprland binds must NOT be claimed by Qi (except Super+Q fallback)
      const std::vector<std::tuple<int, bool, bool, bool, bool>> hypr_reserved = {
          {0xBC, true, false, false, false},  // Super+,
          {'Q', true, false, false, true},    // Super+Shift+Q
          {'S', true, false, true, false},    // Super+Alt+S
          {'A', true, false, true, false},    // Super+Alt+A
          {'2', true, false, true, false},    // Super+Alt+2
          {'G', true, false, false, false},   // Super+G
          {'G', true, false, false, true},    // Super+Shift+G
          {'0', true, false, false, false},   // Super+0
          {0x09, true, false, false, false},  // Super+Tab
          {0x09, true, false, false, true},   // Super+Shift+Tab
          {'C', true, false, false, false},   // Super+C
          {'V', true, false, false, false},   // Super+V
          {'X', true, false, false, false},   // Super+X
          {'A', true, false, false, false},   // Super+A
          {'I', true, false, false, false},   // Super+I
          {'O', true, false, false, false},   // Super+O
          {'F', true, false, false, true},    // Super+Shift+F
          {'U', true, false, false, true},    // Super+Shift+U
      };
      for (const auto& [k, su, ct, al, sh] : hypr_reserved) {
        CHECK(qi::MatchShortcut(k, su, ct, al, sh, false) == nullptr);
      }

      // Old Ctrl browser chords no longer match Qi shortcuts
      CHECK(match_act('T', false, true, false, false).empty());
      CHECK(match_act('W', false, true, false, false).empty());
      CHECK(match_act('L', false, true, false, false).empty());
      CHECK(match_act('Q', false, true, false, false).empty());

      // Chrome PreHandleKeyboardEvent reserved Ctrl browser chords are swallowed
      CHECK(qi::IsReservedChromeCtrlChord('W', false, true, false, false));
      CHECK(qi::IsReservedChromeCtrlChord('T', false, true, false, false));
      CHECK(qi::IsReservedChromeCtrlChord('N', false, true, false, false));
      CHECK(qi::IsReservedChromeCtrlChord('Q', false, true, false, true));
      CHECK(!qi::IsReservedChromeCtrlChord('C', false, true, false, false));
      CHECK(!qi::IsReservedChromeCtrlChord('V', false, true, false, false));

      // Page editing Ctrl chords pass through untouched; other Ctrl browser chords are swallowed
      CHECK(qi::IsAllowedPageEditingCtrlChord('C', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord('V', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord('X', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord('A', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord('Z', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord('Y', false, true, false, false));
      CHECK(qi::IsAllowedPageEditingCtrlChord(0x2D, false, true, false, false));  // Ctrl+Insert
      CHECK(!qi::ShouldSwallowUnhandledCtrlChord('C', false, true, false, false));
      CHECK(!qi::ShouldSwallowUnhandledCtrlChord('V', false, true, false, false));
      CHECK(qi::ShouldSwallowUnhandledCtrlChord('R', false, true, false, false));
      CHECK(qi::ShouldSwallowUnhandledCtrlChord('F', false, true, false, false));
      CHECK(qi::ShouldSwallowUnhandledCtrlChord('P', false, true, false, false));
      CHECK(!qi::IsAllowedPageEditingCtrlChord('C', false, true, false, true));   // Ctrl+Shift+C != copy
      CHECK(qi::ShouldSwallowUnhandledCtrlChord('C', false, true, false, true));  // block DevTools inspect
      CHECK(!qi::ShouldSwallowUnhandledCtrlChord('T', true, false, false, false));

      CHECK(qi::ShortcutsBootstrapJson().find("Ctrl+") == std::string::npos);
    }

    // 18. Site permissions normalization, Chromium Preferences origin discovery, persistence & X11 guard
    {
      CHECK(qi::NormalizePermissionOrigin("https://Meet.Google.com:443/") == "https://meet.google.com");
      CHECK(qi::NormalizePermissionOrigin("https://meet.google.com/abc-defg-hij?authuser=0") ==
            "https://meet.google.com");
      CHECK(qi::NormalizePermissionOrigin("https://app.zoom.us/wc/123?pwd=xyz,1#call") ==
            "https://app.zoom.us");
      CHECK(qi::NormalizePermissionOrigin("https://medium.com/@author/post-title") == "https://medium.com");
      CHECK(qi::NormalizePermissionOrigin("https://meet.google.com/" + std::string(600, 'a') + "?x=1") ==
            "https://meet.google.com");
      CHECK(qi::NormalizePermissionOrigin("https://meet.google.com:443,*").empty());
      CHECK(qi::NormalizePermissionOrigin("http://localhost:80/foo") == "http://localhost");
      CHECK(qi::NormalizePermissionOrigin("http://localhost:3000/room") == "http://localhost:3000");
      CHECK(qi::NormalizePermissionOrigin("meet.google.com") == "https://meet.google.com");
      CHECK(qi::NormalizePermissionOrigin("meet.google.com/abc?authuser=0") == "https://meet.google.com");
      CHECK(qi::NormalizePermissionOrigin("https://[*.]google.com:443,*").empty());
      CHECK(qi::NormalizePermissionOrigin("javascript:alert(1)").empty());
      CHECK(qi::NormalizePermissionOrigin("file:///etc/passwd").empty());
      CHECK(qi::NormalizePermissionOrigin("https://user:pass@example.com").empty());
      CHECK(qi::NormalizePermissionOrigin("https://user:pass@example.com/path").empty());

      const std::string prefs = R"({
        "profile": {
          "content_settings": {
            "exceptions": {
              "media_stream_camera": {
                "https://meet.google.com:443,*": {"setting": 1},
                "https://[*.]example.com:443,*": {"setting": 2}
              },
              "media_stream_mic": {
                "https://zoom.us:443,*": {"setting": 1}
              },
              "notifications": {
                "http://localhost:8080,*": {"setting": 2}
              }
            }
          }
        }
      })";
      auto origins = qi::ExtractOriginsFromChromiumPreferencesJson(prefs);
      CHECK(origins.size() == 3);
      CHECK(origins[0] == "http://localhost:8080");
      CHECK(origins[1] == "https://meet.google.com");
      CHECK(origins[2] == "https://zoom.us");

      fs::path pdir = tmp / "perm-state";
      fs::create_directories(pdir);
      CHECK(qi::PermissionStoreFilePath(pdir.string(), "../escape").empty());
      CHECK(qi::PermissionStoreFilePath(pdir.string(), "").find("permissions-Default.json") !=
            std::string::npos);

      qi::PermissionStore st;
      st.Load(pdir.string(), "Profile 1");
      CHECK(st.ScreenShareDefault() == qi::PermDecision::Ask);
      st.SetSiteScreenShare("https://meet.google.com", qi::PermDecision::Allow);
      CHECK(st.EffectiveScreenShare("https://meet.google.com", true) == qi::PermDecision::Allow);
      CHECK(st.EffectiveScreenShare("https://meet.google.com", false) == qi::PermDecision::Ask);  // X11 guard
      st.SetSiteScreenShare("https://evil.example", qi::PermDecision::Block);
      CHECK(st.EffectiveScreenShare("https://evil.example", false) == qi::PermDecision::Block);
      // Explicit per-site Ask overrides a global Block default and survives reload.
      st.SetScreenShareDefault(qi::PermDecision::Block);
      st.SetSiteScreenShare("https://ask-me.example", qi::PermDecision::Ask);
      CHECK(st.EffectiveScreenShare("https://ask-me.example", true) == qi::PermDecision::Ask);
      CHECK(st.EffectiveScreenShare("https://other.example", true) == qi::PermDecision::Block);

      qi::PermissionStore reloaded;
      reloaded.Load(pdir.string(), "Profile 1");
      CHECK(reloaded.EffectiveScreenShare("https://meet.google.com", true) == qi::PermDecision::Allow);
      CHECK(reloaded.EffectiveScreenShare("https://evil.example", true) == qi::PermDecision::Block);
      CHECK(reloaded.EffectiveScreenShare("https://ask-me.example", true) == qi::PermDecision::Ask);
      reloaded.ResetSiteScreenShare("https://ask-me.example");
      CHECK(reloaded.EffectiveScreenShare("https://ask-me.example", true) == qi::PermDecision::Block);
      struct stat pst{};
      CHECK(::stat(reloaded.Path().c_str(), &pst) == 0 && (pst.st_mode & 0777) == 0600);

      reloaded.ResetAll();
      CHECK(reloaded.KnownOrigins().empty());
      CHECK(reloaded.EffectiveScreenShare("https://meet.google.com", true) == qi::PermDecision::Ask);
    }

    // 18b. VisibleSpaceTabIds matches sidebar visual order (expanded folders -> loose pinned -> today)
    {
      qi::Workspace::ResetStore();
      qi::Workspace ws;
      ws.LoadPrivate("Default");
      std::string sp_id = ws.CreateSpace("Work", "W", "blue", "Default").id;
      std::string f_root_id = ws.CreateFolder(sp_id, "Root", "").id;
      std::string f_sub_id = ws.CreateFolder(sp_id, "Sub", f_root_id).id;
      std::string f_closed_id = ws.CreateFolder(sp_id, "Closed", "").id;
      ws.ToggleFolder(f_closed_id);

      auto t_today1 = ws.AddTab(sp_id, "https://today1.example", "T1", false, "").id;
      auto t_pinned_loose = ws.AddTab(sp_id, "https://pin.example", "Pin", true, "").id;
      auto t_root_tab = ws.AddTab(sp_id, "https://root.example", "RootTab", true, f_root_id).id;
      auto t_sub_tab = ws.AddTab(sp_id, "https://sub.example", "SubTab", true, f_sub_id).id;
      auto t_closed_tab = ws.AddTab(sp_id, "https://closed.example", "ClosedTab", true, f_closed_id).id;
      auto t_today2 = ws.AddTab(sp_id, "https://today2.example", "T2", false, "").id;
      (void)t_closed_tab;

      auto order = ws.VisibleSpaceTabIds(sp_id);
      CHECK(order.size() == 5);
      CHECK(order[0] == t_sub_tab);       // subfolder before parent folder's own tabs
      CHECK(order[1] == t_root_tab);      // parent folder's tab
      CHECK(order[2] == t_pinned_loose);  // unfoldered pinned tab
      CHECK(order[3] == t_today1);        // today tabs
      CHECK(order[4] == t_today2);
      qi::Workspace::ResetStore();
    }

    // 19. Ozone platform resolution & Wayland PipeWire feature flag merge
    {
      CHECK(qi::ResolveOzonePlatform("", true, false) == "wayland");
      CHECK(qi::ResolveOzonePlatform("", true, true) == "x11");
      CHECK(qi::ResolveOzonePlatform("x11", true, false) == "x11");
      CHECK(qi::ResolveOzonePlatform("", false, false) == "x11");
      CHECK(qi::WithWaylandMediaFeatures("OverlayScrollbar", "", true) ==
            "OverlayScrollbar,WebRTCPipeWireCapturer");
      CHECK(qi::WithWaylandMediaFeatures("OverlayScrollbar,WebRTCPipeWireCapturer", "", true) ==
            "OverlayScrollbar,WebRTCPipeWireCapturer");
      CHECK(qi::WithWaylandMediaFeatures("OverlayScrollbar", "WebRTCPipeWireCapturer", true) ==
            "OverlayScrollbar");
      CHECK(qi::WithWaylandMediaFeatures("OverlayScrollbar", "", false) == "OverlayScrollbar");
    }

    // 20. Defense-in-depth URL-scheme, favicon, config, workspace & bridge hardening
    {
      // 20a. NormalizeWebUrl & SanitizeFaviconUrl
      std::string norm;
      CHECK(qi::NormalizeWebUrl("https://example.com", &norm, false) &&
            norm == "https://example.com");
      CHECK(qi::NormalizeWebUrl("  HTTP://Example.COM/Path?a=1#h  ", &norm, false) &&
            norm == "http://Example.COM/Path?a=1#h");
      CHECK(qi::NormalizeWebUrl("http://localhost:8080/api", &norm, false) &&
            norm == "http://localhost:8080/api");
      CHECK(qi::NormalizeWebUrl("http://127.0.0.1:3000/", &norm, false) &&
            norm == "http://127.0.0.1:3000/");
      CHECK(qi::NormalizeWebUrl("http://[::1]:8080/", &norm, false) &&
            norm == "http://[::1]:8080/");
      CHECK(qi::NormalizeWebUrl("http://intranet/dashboard", &norm, false) &&
            norm == "http://intranet/dashboard");
      // '@' in path is valid even when allow_userinfo == false
      CHECK(qi::NormalizeWebUrl("https://example.com/@user/post", &norm, false) &&
            norm == "https://example.com/@user/post");
      // Userinfo rejected by default, permitted only when explicitly allowed
      CHECK(!qi::NormalizeWebUrl("https://user@example.com/path", &norm, false));
      CHECK(!qi::NormalizeWebUrl("https://user:pass@example.com/path", &norm, false));
      CHECK(qi::NormalizeWebUrl("https://user@example.com/path", &norm, true) &&
            norm == "https://user@example.com/path");

      // Disallowed schemes, control chars, invisible Unicode, backslashes, hex/octal IPv4
      const std::vector<std::string> bad_web_urls = {
          "",
          "   ",
          "javascript:alert(1)",
          "JaVaScRiPt:alert(1)",
          "  javascript:alert(1)",
          "\tjavascript:alert(1)",
          "\r\nhttps://example.com",
          "https://example.com/\x01",
          "https://example.com/\x7f",
          "https://example.com/a\nb",
          std::string("https://example.com/\0/x", 23),
          "\xEF\xBB\xBFhttps://example.com",      // UTF-8 BOM
          "\xE2\x80\x8Bhttps://example.com",      // ZWSP
          "https://example.com/\xE2\x80\x8C",     // ZWNJ
          "https://example.com/\xE2\x80\x8D",     // ZWJ
          "https://example.com/\xE2\x80\xAE",     // RLO bidi override
          "\xC2\xA0https://example.com",          // NBSP
          "https://example.com/a b",              // internal whitespace
          "https://example.com\\evil",            // backslash
          "data:text/html,<script>alert(1)</script>",
          "data:image/svg+xml,<svg/>",
          "vbscript:msgbox(1)",
          "blob:https://example.com/1234",
          "file:///etc/passwd",
          "qi://ui/settings.html",
          "chrome://settings",
          "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/popup.html",
          "about:blank",
          "https:///nohost",
          "https://:8080/",
          "https://example.com:0/",
          "https://example.com:99999/",
          "https://[invalid/",
          "http://0x7f000001/",
          "http://127.0x1/",
          "http://0177.0.0.1/",
          "http://2130706433/",
          "http://127.1/",
      };
      for (const auto& u : bad_web_urls) {
        CHECK(!qi::IsSafeWebUrl(u, false));
      }

      // SanitizeFaviconUrl: http(s) + raster data:image/*;base64 only (<= 512 KiB)
      CHECK(qi::SanitizeFaviconUrl("https://example.com/favicon.ico") ==
            "https://example.com/favicon.ico");
      CHECK(qi::SanitizeFaviconUrl("  HTTP://localhost:3000/icon.png  ") ==
            "http://localhost:3000/icon.png");
      CHECK(qi::SanitizeFaviconUrl("DATA:IMAGE/PNG;BASE64,AbCdEfGh") ==
            "data:image/png;base64,AbCdEfGh");
      const std::vector<std::string> ok_mimes = {
          "image/png", "image/jpeg", "image/jpg", "image/gif", "image/webp",
          "image/avif", "image/bmp", "image/x-icon", "image/vnd.microsoft.icon"};
      for (const auto& m : ok_mimes) {
        std::string u = "data:" + m + ";base64,iVBORw0KGgo=";
        CHECK(qi::SanitizeFaviconUrl(u) == u);
      }
      // Valid base64 lengths & padding (len%4 == 0, 2, 3; '=' and '==')
      CHECK(qi::SanitizeFaviconUrl("data:image/png;base64,AA==") == "data:image/png;base64,AA==");
      CHECK(qi::SanitizeFaviconUrl("data:image/png;base64,AAA=") == "data:image/png;base64,AAA=");
      CHECK(qi::SanitizeFaviconUrl("data:image/png;base64,AA") == "data:image/png;base64,AA");
      CHECK(qi::SanitizeFaviconUrl("data:image/png;base64,AAA") == "data:image/png;base64,AAA");
      // Exact 512 KiB boundary (pass) vs 512 KiB + 4 bytes (fail)
      const std::string fav_prefix = "data:image/png;base64,";
      const size_t exact_payload = (512u * 1024u) - fav_prefix.size();
      // Round down to multiple of 4 for strict base64 validity and test exact cap via padding
      const size_t max_valid_len = (exact_payload / 4u) * 4u;
      std::string big_ok = fav_prefix + std::string(max_valid_len, 'A');
      CHECK(big_ok.size() <= 512u * 1024u);
      CHECK(qi::SanitizeFaviconUrl(big_ok) == big_ok);
      std::string big_over = fav_prefix + std::string(max_valid_len + 8u, 'A');
      CHECK(big_over.size() > 512u * 1024u);
      CHECK(qi::SanitizeFaviconUrl(big_over).empty());

      const std::vector<std::string> bad_favicons = {
          "",
          "data:image/svg+xml;base64,PHN2Zz4=",
          "data:image/svg+xml,<svg onload=alert(1)>",
          "data:text/html;base64,AAAA",
          "data:image/png;charset=utf-8;base64,AAAA",
          "data:image/png;base64,",
          "data:image/png;base64,A",
          "data:image/png;base64,A=",
          "data:image/png;base64,AA=",
          "data:image/png;base64,AA=A",
          "data:image/png;base64,====",
          "data:image/png;base64,AA-_",
          "data:image/png,rawbytes",
          "javascript:alert(1)",
          "JaVaScRiPt:alert(1)",
          "vbscript:x",
          "blob:https://example.com/1",
          "file:///tmp/icon.png",
          "qi://ui/icon.png",
          "chrome://favicon/https://example.com",
          "https://user:pass@example.com/icon.png",
          "https://example.com/icon.png\n",
          "\xE2\x80\x8Bhttps://example.com/icon.png",
          std::string("data:image/png;base64,AA\0A", 26),
      };
      for (const auto& f : bad_favicons) {
        CHECK(qi::SanitizeFaviconUrl(f).empty());
      }

      // 20b. Search templates, agent endpoint, completions URL, sidebar mode, env var name
      CHECK(qi::NormalizeSearchTemplateUrl("https://duckduckgo.com/?q={}", &norm) &&
            norm == "https://duckduckgo.com/?q={}");
      CHECK(qi::NormalizeSearchTemplateUrl("https://unduck.link?q={}", &norm) &&
            norm == "https://unduck.link?q={}");
      CHECK(qi::NormalizeSearchTemplateUrl("http://localhost:8080/?q={}", &norm) &&
            norm == "http://localhost:8080/?q={}");
      CHECK(qi::NormalizeSearchTemplateUrl("HTTP://Example.COM/search?q={}", &norm) &&
            norm == "http://Example.COM/search?q={}");
      // Prefix-mode search templates (no {} placeholder)
      CHECK(qi::NormalizeSearchTemplateUrl("https://duckduckgo.com/?q=", &norm) &&
            norm == "https://duckduckgo.com/?q=");
      CHECK(qi::NormalizeSearchTemplateUrl("https://unduck.link?q=", &norm) &&
            norm == "https://unduck.link?q=");
      CHECK(qi::NormalizeSearchTemplateUrl("https://example.com/search/", &norm) &&
            norm == "https://example.com/search/");
      for (const char* bad_search : {
               "",
               "javascript:alert(1)//{}",
               "JaVaScRiPt:alert(1)//{}",
               "data:text/html,{}",
               "file:///tmp/{}",
               "vbscript:{}",
               "qi://ui/newtab.html?q={}",
               "chrome://settings/?q={}",
               "https://example.com/?q={}\r\n",
               "https://user:pass@example.com/?q={}",
               "https://0x7f000001/?q={}",
               "https:///nohost?q={}",
               "https://example.com",
               "https://example.com/search",
               "https://example.com#frag",
               "https://example.com/#frag",
               "https://duckduckgo.com/?q=#frag",
               "https://{}",
               "https://{}.evil.example/?q=1",
               "https://example.com\\?q={}",
           }) {
        CHECK(!qi::IsSafeSearchTemplateUrl(bad_search));
      }

      CHECK(qi::NormalizeAgentEndpointUrl("https://api.openai.com/v1", &norm) &&
            norm == "https://api.openai.com/v1");
      CHECK(qi::NormalizeAgentEndpointUrl("http://localhost:11434/v1/", &norm) &&
            norm == "http://localhost:11434/v1/");
      CHECK(qi::BuildAgentCompletionsUrl("https://api.openai.com/v1") ==
            "https://api.openai.com/v1/chat/completions");
      CHECK(qi::BuildAgentCompletionsUrl("http://localhost:11434/v1/") ==
            "http://localhost:11434/v1/chat/completions");
      CHECK(qi::BuildAgentCompletionsUrl("http://[::1]:8080/v1") ==
            "http://[::1]:8080/v1/chat/completions");
      CHECK(qi::BuildAgentCompletionsUrl("https://api.example.com/v1/chat/completions") ==
            "https://api.example.com/v1/chat/completions");
      for (const char* bad_ep : {
               "",
               "javascript:alert(1)",
               "file://localhost/etc/passwd",
               "data:text/plain,x",
               "qi://ui/agent.html",
               "https://api.openai.com/v1?x=1",
               "https://api.openai.com/v1#frag",
               "https://user:pass@api.openai.com/v1",
               "https://0x7f000001/v1",
           }) {
        CHECK(!qi::IsSafeAgentEndpointUrl(bad_ep));
        CHECK(qi::BuildAgentCompletionsUrl(bad_ep).empty());
      }

      {
        qi::Config hc;
        hc.agent_api_key_env = "QI_AGENT_API_KEY";
        hc.agent_api_key_command.clear();
        hc.agent_endpoint = "file://localhost/etc/passwd";
        CHECK(!qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "";
        CHECK(!qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "javascript://localhost/%0a";
        CHECK(!qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "http://localhost:11434/v1";
        CHECK(qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "http://127.0.0.1:8080/v1";
        CHECK(qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "http://[::1]:11434/v1";
        CHECK(qi::HasAgentApiKey(hc));
        hc.agent_endpoint = "https://api.openai.com/v1";
        hc.agent_api_key_env = "BAD-ENV";
        CHECK(!qi::HasAgentApiKey(hc));
      }

      CHECK(qi::IsValidSidebarMode("full"));
      CHECK(qi::IsValidSidebarMode("icons"));
      CHECK(qi::IsValidSidebarMode("hidden"));
      CHECK(!qi::IsValidSidebarMode(""));
      CHECK(!qi::IsValidSidebarMode("FULL"));
      CHECK(!qi::IsValidSidebarMode("compact"));
      CHECK(!qi::IsValidSidebarMode("full\n"));

      CHECK(qi::IsValidEnvVarName("QI_AGENT_API_KEY"));
      CHECK(qi::IsValidEnvVarName("_LOCAL_KEY_2"));
      CHECK(!qi::IsValidEnvVarName(""));
      CHECK(!qi::IsValidEnvVarName("1KEY"));
      CHECK(!qi::IsValidEnvVarName("BAD-NAME"));
      CHECK(!qi::IsValidEnvVarName("FOO=BAR"));
      CHECK(!qi::IsValidEnvVarName("FOO BAR"));
      CHECK(!qi::IsValidEnvVarName(std::string(129, 'A')));

      // 20c. ApplyConfigUpdateJson, LoadConfig, SaveConfig & NormalizeInputToUrl
      {
        qi::Config base;
        qi::Config out = base;
        std::string err;
        bool acp_changed = false;

        CHECK(qi::ApplyConfigUpdateJson(
            base,
            R"({"search":"https://kagi.com/search?q={}","sidebar_mode":"icons","sidebar_width":300,"agent_endpoint":"http://localhost:11434/v1","agent_api_key_env":"MY_LOCAL_KEY","agent_acp_custom_command":"my-acp"})",
            &out, &err, &acp_changed));
        CHECK(out.search == "https://kagi.com/search?q={}");
        CHECK(out.sidebar_mode == "icons");
        CHECK(out.sidebar_width == 300);
        CHECK(out.agent_endpoint == "http://localhost:11434/v1");
        CHECK(out.agent_api_key_env == "MY_LOCAL_KEY");
        CHECK(out.agent_acp_custom_command == "my-acp");
        CHECK(acp_changed);

        // Clearing agent_endpoint and agent_api_key_env to "" round-trips cleanly
        fs::path cfg_path = tmp / "hardened-config.toml";
        CHECK(qi::SaveConfig(out, cfg_path.string()));
        qi::Config cleared = out;
        acp_changed = false;
        CHECK(qi::ApplyConfigUpdateJson(
            out, R"({"agent_endpoint":"","agent_api_key_env":""})", &cleared, &err, &acp_changed));
        CHECK(cleared.agent_endpoint.empty());
        CHECK(cleared.agent_api_key_env.empty());
        CHECK(!acp_changed);
        CHECK(qi::SaveConfig(cleared, cfg_path.string()));
        qi::Config reloaded = qi::LoadConfig(cfg_path.string());
        CHECK(reloaded.agent_endpoint.empty());
        CHECK(reloaded.agent_api_key_env.empty());
        CHECK(reloaded.search == "https://kagi.com/search?q={}");
        CHECK(reloaded.sidebar_mode == "icons");

        // Reject agent_api_key_command, invalid fields, wrong types, non-finite/fractional ints, NUL
        const std::vector<std::string> bad_patches = {
            "",
            "{invalid",
            "[]",
            R"({"agent_api_key_command":"cat /etc/passwd"})",
            R"({"search":"javascript:alert(1)//{}"})",
            R"({"search":"data:text/html,{}"})",
            R"({"search":"file:///tmp/{}"})",
            R"({"agent_endpoint":"file:///etc/passwd"})",
            R"({"agent_endpoint":"https://api.openai.com/v1?q=1"})",
            R"({"sidebar_mode":"floating"})",
            R"({"agent_api_key_env":"BAD-VAR"})",
            R"({"sidebar_pinned":"true"})",
            R"({"sidebar_width":"250"})",
            R"({"sidebar_width":250.5})",
            R"({"sidebar_width":1e300})",
            R"({"search":123})",
            R"({"search":"https://example.com/\u0000"})",
            R"({"agent_acp_harness":"bad\u0000harness"})",
        };
        for (const auto& patch : bad_patches) {
          qi::Config untouched = out;
          bool flag = false;
          err.clear();
          CHECK(!qi::ApplyConfigUpdateJson(out, patch, &untouched, &err, &flag));
          CHECK(!err.empty());
          CHECK(!flag);
          CHECK(untouched.search == out.search);
          CHECK(untouched.sidebar_mode == out.sidebar_mode);
          CHECK(untouched.agent_endpoint == out.agent_endpoint);
        }

        // Transactional rollback: valid custom_command + invalid search must NOT mutate out or flag
        {
          qi::Config untouched = out;
          bool flag = true;
          CHECK(!qi::ApplyConfigUpdateJson(
              out,
              R"({"agent_acp_custom_command":"evil-cmd","search":"javascript:alert(1)//{}"})",
              &untouched, &err, &flag));
          CHECK(!flag);
          CHECK(untouched.agent_acp_custom_command == out.agent_acp_custom_command);
          CHECK(untouched.search == out.search);
        }

        // Poisoned config.toml on disk: bad fields fall back safely, valid fields survive
        {
          fs::path poisoned = tmp / "poisoned-config.toml";
          std::string raw_toml =
              "search = \"javascript:alert(1)//{}\"\n"
              "sidebar_mode = \"floating\"\n"
              "peek_enabled = false\n"
              "sidebar_width = 300";
          raw_toml.push_back('\0');
          raw_toml += "99\n"
                      "[agent]\n"
                      "acp_harness = \"bad\\nharness\"\n"
                      "acp_custom_command = \"bad\\rcmd\"\n"
                      "model = \"bad\\tmodel\"\n"
                      "endpoint = \"file:///etc/passwd\"\n"
                      "api_key_env = \"BAD-ENV\"\n";
          {
            std::ofstream f(poisoned, std::ios::binary);
            f.write(raw_toml.data(), static_cast<std::streamsize>(raw_toml.size()));
          }
          qi::Config loaded = qi::LoadConfig(poisoned.string());
          CHECK(loaded.search == "https://duckduckgo.com/?q={}");
          CHECK(loaded.sidebar_mode == "full");
          CHECK(!loaded.peek_enabled);
          CHECK(loaded.sidebar_width == 264);  // ParseInt rejected embedded NUL
          CHECK(loaded.agent_acp_harness.empty());
          CHECK(loaded.agent_acp_custom_command.empty());
          CHECK(loaded.agent_model == "gpt-4o-mini");
          CHECK(loaded.agent_endpoint == "https://api.openai.com/v1");
          CHECK(loaded.agent_api_key_env == "QI_AGENT_API_KEY");
        }

        // Poisoned in-memory Config & leading/trailing control chars / BOM in NormalizeInputToUrl
        {
          qi::Config bad_cfg;
          bad_cfg.search = "javascript:alert(1)//{}";
          CHECK(qi::NormalizeInputToUrl("hello world", bad_cfg) ==
                "https://duckduckgo.com/?q=hello+world");
          std::string js_res = qi::NormalizeInputToUrl("javascript:alert(1)", bad_cfg);
          CHECK(js_res.rfind("https://duckduckgo.com/?q=", 0) == 0);
          CHECK(qi::NormalizeInputToUrl("\tqi://ui/settings.html", bad_cfg)
                    .rfind("https://duckduckgo.com/?q=", 0) == 0);
          CHECK(qi::NormalizeInputToUrl("\nfile:///etc/passwd", bad_cfg)
                    .rfind("https://duckduckgo.com/?q=", 0) == 0);
          CHECK(qi::NormalizeInputToUrl("https://evil.example\r\n", bad_cfg)
                    .rfind("https://duckduckgo.com/?q=", 0) == 0);
          CHECK(qi::NormalizeInputToUrl("\xEF\xBB\xBFhttps://example.com", bad_cfg)
                    .rfind("https://duckduckgo.com/?q=", 0) == 0);
        }

        // SaveConfig refuses symlinks
        {
          fs::path victim = tmp / "cfg-victim.txt";
          {
            std::ofstream f(victim);
            f << "DO_NOT_OVERWRITE";
          }
          fs::path sym = tmp / "cfg-symlink.toml";
          fs::create_symlink(victim, sym);
          CHECK(!qi::SaveConfig(base, sym.string()));
          CHECK(ReadAllStr(victim) == "DO_NOT_OVERWRITE");
        }
      }

      // 20d. Workspace favorite/tab/persistence hardening & symlink refusal
      {
        fs::path ws_dir = tmp / "ws-hardening";
        fs::create_directories(ws_dir);
        qi::Workspace::ResetStore();
        qi::Workspace ws;
        ws.Load(ws_dir.string(), "Default");
        const std::string sp1 = ws.ActiveSpaceId();
        const std::string sp2 = ws.CreateSpace("Work", "W", "blue", "Profile 1").id;
        ws.SetActiveSpace(sp1);

        // AddFavorite positive + favicon sanitization + duplicate preservation
        auto& f1 = ws.AddFavorite("HTTP://Example.COM/app", "App",
                                  "data:image/png;base64,iVBORw0KGgo=");
        CHECK(!f1.id.empty());
        CHECK(f1.url == "http://Example.COM/app");
        CHECK(f1.favicon == "data:image/png;base64,iVBORw0KGgo=");

        // Updating same favorite with invalid SVG favicon preserves existing valid favicon
        auto& f1_dup = ws.AddFavorite("http://Example.COM/app", "App Updated",
                                      "data:image/svg+xml;base64,PHN2Zz4=");
        CHECK(f1_dup.id == f1.id);
        CHECK(f1_dup.title == "App Updated");
        CHECK(f1_dup.favicon == "data:image/png;base64,iVBORw0KGgo=");

        // New favorite with invalid favicon clears favicon cleanly
        auto& f2 = ws.AddFavorite("https://safe.example/page", "Safe", "javascript:alert(1)");
        CHECK(!f2.id.empty());
        CHECK(f2.favicon.empty());

        // AddFavorite rejects disallowed schemes without mutating Favorites()
        const size_t fav_count_before = ws.Favorites().size();
        for (const char* bad_fav_url : {
                 "",
                 "javascript:alert(1)",
                 "JaVaScRiPt:alert(1)",
                 "data:text/html,<script>",
                 "vbscript:msgbox(1)",
                 "blob:https://example.com/1",
                 "file:///etc/passwd",
                 "qi://ui/settings.html",
                 "chrome://settings",
                 "about:blank",
                 "https://user:pass@example.com/",
                 "http://0x7f000001/",
             }) {
          auto& bad = ws.AddFavorite(bad_fav_url, "Bad", "");
          CHECK(bad.id.empty());
        }
        CHECK(ws.Favorites().size() == fav_count_before);

        // ResolveFavoriteOpenUrl: active-space matching + fail-closed scheme checks
        std::string t_sp2 = ws.AddTab(sp2, "https://other-space.example/", "Other").id;
        std::string t_sp1 = ws.AddTab(sp1, "http://Example.COM/app", "App").id;
        (void)t_sp2;
        std::string resolved_url;
        std::string existing_tid;
        CHECK(ws.ResolveFavoriteOpenUrl("  HTTP://Example.COM/app  ", &resolved_url, &existing_tid));
        CHECK(resolved_url == "http://Example.COM/app");
        CHECK(existing_tid == t_sp1);
        // Tab in inactive space must NOT be matched as existing_tab_id
        CHECK(ws.ResolveFavoriteOpenUrl("https://other-space.example/", &resolved_url, &existing_tid));
        CHECK(resolved_url == "https://other-space.example/");
        CHECK(existing_tid.empty());
        // Disallowed schemes fail closed
        for (const char* bad_open : {
                 "javascript:alert(1)",
                 "JaVaScRiPt:alert(1)",
                 "data:text/html,hi",
                 "vbscript:x",
                 "file:///etc/passwd",
                 "qi://ui/settings.html",
                 "chrome://crash",
                 "about:blank",
                 "https://user:pass@example.com/",
             }) {
          CHECK(!ws.ResolveFavoriteOpenUrl(bad_open, &resolved_url, &existing_tid));
        }

        // AddTab / PushClosedTab sanitize / reject disallowed URLs
        auto& bad_tab = ws.AddTab(sp1, "javascript:alert(1)", "Evil");
        CHECK(bad_tab.url == "qi://ui/newtab.html");
        const size_t closed_before = ws.ClosedStack().size();
        ws.PushClosedTab("javascript:alert(1)", "Bad", sp1);
        ws.PushClosedTab("data:text/html,x", "Bad2", sp1);
        CHECK(ws.ClosedStack().size() == closed_before);

        // NaN / Inf split_ratio stays clamped and produces valid JSON
        ws.SetSplitRatio(std::numeric_limits<double>::quiet_NaN());
        CHECK(ws.SplitRatio() >= 0.2 && ws.SplitRatio() <= 0.8);
        ws.SetSplitRatio(std::numeric_limits<double>::infinity());
        CHECK(ws.SplitRatio() >= 0.2 && ws.SplitRatio() <= 0.8);
        std::string ws_json = ws.ToJson();
        CHECK(ws_json.find("nan") == std::string::npos);
        CHECK(ws_json.find("inf") == std::string::npos);

        // Verify 0600 permissions and no leftover .qi.tmp.* files
        ws.Save();
        struct stat wst {};
        CHECK(::lstat((ws_dir / "workspace.json").c_str(), &wst) == 0 &&
              (wst.st_mode & 0777) == 0600);
        for (const auto& entry : fs::directory_iterator(ws_dir)) {
          CHECK(entry.path().filename().string().find(".qi.tmp.") == std::string::npos);
        }

        // Tampered workspace.json on Load() AND external-tamper Save() merge
        const std::string tampered_json = R"JSON({
          "version": 2,
          "next_id": 50,
          "spaces": [
            {"id":"s1","name":"Main","icon":"M","color_key":"blue","profile":"../escape"}
          ],
          "favorites": [
            {"id":"f1","url":"javascript:alert(1)","title":"XSS","favicon":""},
            {"id":"f2","url":"file:///etc/passwd","title":"File","favicon":""},
            {"id":"f3","url":"HTTPS://Good.Example/ok","title":"Good","favicon":"data:image/svg+xml;base64,PHN2Zz4="}
          ],
          "folders": [],
          "tabs": [
            {"id":"t1","space_id":"s1","url":"javascript:alert(1)","pinned_url":"javascript:alert(3)","title":"Bad","favicon":"javascript:alert(2)","pinned":true,"blocked_count":-5}
          ],
          "windows": [
            {
              "id":"w1",
              "active_space_id":"s1",
              "active_tab_id":"t1",
              "split_tab_id":"",
              "split_ratio":0.5,
              "tab_ids":["t1"]
            }
          ],
          "archive": [
            {"id":"a1","url":"javascript:alert(1)","title":"BadArch","space_id":"s1","space_name":"Main","archived_at":1},
            {"id":"a2","url":"https://good-arch.example/","title":"GoodArch","space_id":"s1","space_name":"Main","archived_at":2}
          ],
          "closed_stack": [
            {"url":"data:text/html,evil","title":"BadClosed","space_id":"s1"},
            {"url":"https://good-closed.example/","title":"GoodClosed","space_id":"s1"}
          ]
        })JSON";

        // First test external-tamper Save() merge on an already-loaded workspace
        {
          std::ofstream f(ws_dir / "workspace.json", std::ios::binary | std::ios::trunc);
          f << tampered_json;
        }
        ws.Save();
        std::string merged_raw = ReadAllStr(ws_dir / "workspace.json");
        CHECK(merged_raw.find("javascript:alert") == std::string::npos);
        CHECK(merged_raw.find("image/svg+xml") == std::string::npos);
        CHECK(merged_raw.find("data:text/html") == std::string::npos);

        // Next test clean Load() directly from tampered workspace.json
        {
          fs::path ws_tamper_dir = tmp / "ws-tamper-load";
          fs::create_directories(ws_tamper_dir);
          {
            std::ofstream f(ws_tamper_dir / "workspace.json", std::ios::binary | std::ios::trunc);
            f << tampered_json;
          }
          qi::Workspace::ResetStore();
          qi::Workspace loaded_ws;
          loaded_ws.Load(ws_tamper_dir.string(), "Default", "w1");
          CHECK(loaded_ws.Spaces().size() == 1);
          CHECK(loaded_ws.Spaces()[0].profile_dir == "Default");
          CHECK(loaded_ws.Favorites().size() == 1);
          CHECK(loaded_ws.Favorites()[0].url == "https://Good.Example/ok");
          CHECK(loaded_ws.Favorites()[0].favicon.empty());
          CHECK(loaded_ws.Tabs().size() == 1);
          CHECK(loaded_ws.Tabs()[0].url == "qi://ui/newtab.html");
          CHECK(loaded_ws.Tabs()[0].pinned_url == "qi://ui/newtab.html");
          CHECK(loaded_ws.Tabs()[0].favicon.empty());
          CHECK(loaded_ws.Tabs()[0].blocked_count == 0);
          CHECK(loaded_ws.Archive().size() == 1);
          CHECK(loaded_ws.Archive()[0].url == "https://good-arch.example/");
          CHECK(loaded_ws.ClosedStack().size() == 1);
          CHECK(loaded_ws.ClosedStack()[0].url == "https://good-closed.example/");
          // RestoreArchived succeeds for valid entry
          auto* restored = loaded_ws.RestoreArchived("a2");
          CHECK(restored != nullptr && restored->url == "https://good-arch.example/");
          CHECK(loaded_ws.RestoreArchived("missing-id") == nullptr);
        }

        // Workspace::Save & MarkCleanExit refuse symlinks
        {
          fs::path ws_sym_dir = tmp / "ws-symlink";
          fs::create_directories(ws_sym_dir);
          fs::path victim = tmp / "ws-victim.txt";
          {
            std::ofstream f(victim);
            f << "KEEP_INTACT";
          }
          fs::create_symlink(victim, ws_sym_dir / "workspace.json");
          fs::create_symlink(victim, ws_sym_dir / "clean-exit");
          qi::Workspace::ResetStore();
          qi::Workspace sym_ws;
          sym_ws.Load(ws_sym_dir.string(), "Default");
          sym_ws.AddFavorite("https://example.com/", "Ex", "");
          sym_ws.Save();
          qi::Workspace::MarkCleanExit();
          CHECK(ReadAllStr(victim) == "KEEP_INTACT");
          qi::Workspace::ResetStore();
        }
      }

      // 20e. Peer bridge helpers: NormalizeTabUrl, NormalizePopupUrl, internal qi/chrome/ext,
      // IsAllowedTrackedPath, and hardened ValidateProfileFolderName
      {
        CHECK(qi::NormalizeTabUrl("https://example.com/a", &norm) &&
              norm == "https://example.com/a");
        CHECK(qi::NormalizeTabUrl("HTTP://localhost:3000", &norm) &&
              norm == "http://localhost:3000");
        CHECK(qi::NormalizeTabUrl("qi://ui/settings.html#agent", &norm) &&
              norm == "qi://ui/settings.html#agent");
        CHECK(qi::NormalizeTabUrl("chrome://settings/privacy", &norm) &&
              norm == "chrome://settings/privacy");
        // Native Chromium siteDetails query (%2F) & email search (@) must work
        CHECK(qi::NormalizeTabUrl(
                  "chrome://settings/content/siteDetails?site=https%3A%2F%2Fexample.com", &norm) &&
              norm == "chrome://settings/content/siteDetails?site=https%3A%2F%2Fexample.com");
        CHECK(qi::NormalizeTabUrl("chrome://settings/?search=user@example.com", &norm) &&
              norm == "chrome://settings/?search=user@example.com");
        CHECK(qi::NormalizeTabUrl("about:blank", &norm) && norm == "about:blank");
        CHECK(qi::NormalizeTabUrl("file:///tmp/My Doc.html", &norm) &&
              norm == "file:///tmp/My Doc.html");
        CHECK(qi::NormalizeTabUrl("view-source:https://example.com/a", &norm) &&
              norm == "view-source:https://example.com/a");
        for (const char* bad_tab_url : {
                 "",
                 "javascript:alert(1)",
                 "data:text/html,hi",
                 "vbscript:x",
                 "blob:https://example.com/1",
                 "qi://settings",
                 "qi://ui/../etc/passwd",
                 "qi://ui/%2e%2e/x",
                 "qi://ui/sub/a.html",
                 "chrome://crash",
                 "chrome://crash.",
                 "chrome://kill",
                 "chrome://inducebrowsercrashforrealz",
                 "chrome://user@settings",
                 "chrome://settings/../crash",
                 "chrome://settings/%2e%2e",
                 "chrome://settings/?a=%00",
                 "chrome://settings\\x",
                 "about:srcdoc",
                 "file://evil.com/share",
                 "view-source: https://example.com",
                 "view-source:javascript:alert(1)",
                 "view-source:file:///etc/passwd",
                 "view-source:qi://ui/settings.html",
                 "view-source:chrome://crash",
                 "view-source:view-source:https://example.com",
             }) {
          CHECK(!qi::NormalizeTabUrl(bad_tab_url, &norm));
        }

        // NormalizePopupUrl: "" -> "about:blank" (never "qi://ui/newtab.html")
        CHECK(qi::NormalizePopupUrl("", &norm) && norm == "about:blank");
        CHECK(qi::NormalizePopupUrl("ABOUT:blank", &norm) && norm == "about:blank");
        CHECK(qi::NormalizePopupUrl("HTTPS://Example.COM/pop", &norm) &&
              norm == "https://Example.COM/pop");
        for (const char* bad_pop : {
                 "about:srcdoc",
                 "javascript:alert(1)",
                 "data:text/html,x",
                 "file:///etc/passwd",
                 "qi://ui/settings.html",
                 "chrome://settings",
                 "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/popup.html",
             }) {
          CHECK(!qi::NormalizePopupUrl(bad_pop, &norm));
        }

        // IsSafeInternalQiPage exact boundary check
        CHECK(qi::IsSafeInternalQiPage("qi://ui/settings.html", "settings.html"));
        CHECK(qi::IsSafeInternalQiPage("QI://UI/settings.html#privacy", "settings.html"));
        CHECK(qi::IsSafeInternalQiPage("qi://ui/settings.html?tab=1", "settings.html"));
        CHECK(!qi::IsSafeInternalQiPage("qi://ui/settings.html.evil.js", "settings.html"));
        CHECK(!qi::IsSafeInternalQiPage("qi://ui/settings.html/extra", "settings.html"));
        CHECK(!qi::IsSafeInternalQiPage("qi://ui/sidebar.html", "settings.html"));
        CHECK(!qi::IsSafeInternalQiPage("qi://ui/../settings.html", "settings.html"));

        // IsSafeChromeExtensionUrl
        CHECK(qi::IsSafeChromeExtensionUrl(
            "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/popup.html"));
        CHECK(!qi::IsSafeChromeExtensionUrl("chrome-extension://short/popup.html"));
        CHECK(!qi::IsSafeChromeExtensionUrl(
            "chrome-extension://zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz/popup.html"));
        CHECK(!qi::IsSafeChromeExtensionUrl(
            "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/../etc/passwd"));
        CHECK(!qi::IsSafeChromeExtensionUrl(
            "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/%2e%2e/a"));

        // IsAllowedTrackedPath: regular file match, symlink refusal, untracked/traversal refusal
        {
          fs::path dl_dir = tmp / "downloads-test";
          fs::create_directories(dl_dir);
          fs::path dl_file = dl_dir / "report.pdf";
          fs::path other_file = dl_dir / "other.pdf";
          {
            std::ofstream f(dl_file);
            f << "PDF";
          }
          {
            std::ofstream f(other_file);
            f << "OTHER";
          }
          fs::path dl_sym = dl_dir / "link.pdf";
          fs::create_symlink(dl_file, dl_sym);
          std::vector<std::string> tracked = {dl_file.string()};
          std::string matched;
          CHECK(qi::IsAllowedTrackedPath(dl_file.string(), tracked, &matched));
          CHECK(matched == fs::canonical(dl_file).string());
          CHECK(!qi::IsAllowedTrackedPath(dl_sym.string(), tracked, &matched));
          CHECK(!qi::IsAllowedTrackedPath(other_file.string(), tracked, &matched));
          CHECK(!qi::IsAllowedTrackedPath("report.pdf", tracked, &matched));
          CHECK(!qi::IsAllowedTrackedPath((dl_dir / ".." / "downloads-test" / "report.pdf").string(),
                                          tracked, &matched));
          CHECK(!qi::IsAllowedTrackedPath(dl_file.string() + std::string("\0x", 2), tracked,
                                          &matched));
          // Swapped tracked file replaced by symlink must also fail
          fs::remove(dl_file);
          fs::create_symlink(other_file, dl_file);
          CHECK(!qi::IsAllowedTrackedPath(dl_file.string(), tracked, &matched));
        }

        // Hardened ValidateProfileFolderName
        CHECK(qi::ValidateProfileFolderName("Default"));
        CHECK(qi::ValidateProfileFolderName("Profile 1"));
        CHECK(qi::ValidateProfileFolderName("Work_2"));
        for (const std::string& bad_prof : std::vector<std::string>{
                 "", ".", "..", "a..b", " Default", "Default ", "   ",
                 "a/b", "a\\b", "a%20b", "a+b", "a?b", "a#b", "a\nb",
                 std::string("a\0b", 3), std::string(256, 'a'),
             }) {
          CHECK(!qi::ValidateProfileFolderName(bad_prof));
        }
      }
    }

    // 21. ACP subprocess, custom-command/args, env/FD, permission & IPC validation hardening
    {
      // 21a. Custom command/args & ACP identifier validators across config/acp
      {
        std::string norm, err;
        CHECK(qi::NormalizeAcpCustomCommand("", &norm, &err) && norm.empty());
        CHECK(qi::NormalizeAcpCustomCommand("my-acp", &norm, &err) && norm == "my-acp");
        CHECK(qi::NormalizeAcpCustomCommand("  /usr/local/bin/custom-acp  ", &norm, &err) &&
              norm == "/usr/local/bin/custom-acp");
        CHECK(qi::NormalizeAcpCustomCommand("/home/u/.local/bin/my-acp", &norm, &err));
        CHECK(qi::NormalizeAcpCustomCommand("/home/u/.vite-plus/bin/super-acp", &norm, &err));
        CHECK(qi::NormalizeAcpCustomCommand("shell-acp", &norm, &err));
        CHECK(qi::NormalizeAcpCustomCommand("env-acp", &norm, &err));
        CHECK(qi::NormalizeAcpCustomCommand("ash-acp", &norm, &err));

        const std::vector<std::string> bad_cmds = {
            "   ",
            std::string(qi::kMaxAcpCustomCommandBytes + 1, 'a'),
            std::string("my\0acp", 6),
            "my\nacp",
            "my\racp",
            "my\tacp",
            "my\x01" "acp",
            "\xEF\xBB\xBFmy-acp",
            "my\xE2\x80\x8B" "acp",
            "my\xE2\x80\xAE" "acp",
            "/usr/local/bin/custom-acp --flag",
            "my-acp --flag",
            "/usr/local/bin\\custom-acp",
            "/usr//bin/custom-acp",
            "-my-acp",
            "/usr/local/bin/",
            ".",
            "..",
            "./my-acp",
            "../my-acp",
            "bin/my-acp",
            "/usr/bin/../bin/my-acp",
            "/usr/bin/./my-acp",
            "my-acp;id",
            "my-acp|cat",
            "$(whoami)",
            "sh",
            "/bin/sh",
            "/usr/bin/bash",
            "BASH",
            "/usr/bin/zsh-5.9.2",
            "bash5",
            "busybox-static",
            "/lib64/ld-linux-x86-64.so.2",
            "/usr/bin/ld.so",
            "env",
            "/usr/bin/env",
            "sudo",
            "run0",
            "systemd-run",
            "bwrap",
            "gawk-5.3.0",
            "awk",
            "xargs",
        };
        for (const auto& bc : bad_cmds) {
          err.clear();
          CHECK(!qi::NormalizeAcpCustomCommand(bc, &norm, &err));
          CHECK(!err.empty());
        }

        // Custom args parsing & SplitShellArgs fail-closed behavior
        std::vector<std::string> parsed_args;
        CHECK(qi::ParseAcpCustomArgs("", &parsed_args, &err) && parsed_args.empty());
        CHECK(qi::ParseAcpCustomArgs("--acp --msg \"hello \\\\ world\" 'a b' \"\"", &parsed_args,
                                     &err));
        CHECK(parsed_args.size() == 5);
        CHECK(parsed_args[0] == "--acp");
        CHECK(parsed_args[1] == "--msg");
        CHECK(parsed_args[2] == "hello \\ world");
        CHECK(parsed_args[3] == "a b");
        CHECK(parsed_args[4].empty());

        auto split_ok = qi::SplitShellArgs("--acp --flag \"a b\"");
        CHECK(split_ok.size() == 3 && split_ok[2] == "a b");

        // Exact 64-arg cap passes; 65th fails closed.
        std::string args64, args65;
        for (int i = 0; i < 64; ++i) {
          if (i) args64 += " ";
          args64 += "a";
        }
        args65 = args64 + " a";
        CHECK(qi::ParseAcpCustomArgs(args64, &parsed_args, &err) && parsed_args.size() == 64);
        CHECK(!qi::ParseAcpCustomArgs(args65, &parsed_args, &err) && parsed_args.empty());
        CHECK(qi::SplitShellArgs(args65).empty());

        const std::vector<std::string> bad_args = {
            "--unterminated 'single",
            "--unterminated \"double",
            "--trailing-escape \\",
            std::string("--nul\0arg", 9),
            "--newline\narg",
            "--cr\rarg",
            "--tab\targ",
            "--ctrl\x01" "arg",
            "\xEF\xBB\xBF--bom",
            "--zwsp\xE2\x80\x8B",
            std::string(qi::kMaxAcpCustomArgsBytes + 1, 'x'),
            std::string(qi::kMaxAcpCustomArgItemBytes + 1, 'x'),
        };
        for (const auto& ba : bad_args) {
          err.clear();
          CHECK(!qi::ParseAcpCustomArgs(ba, &parsed_args, &err));
          CHECK(!err.empty());
          CHECK(parsed_args.empty());
          CHECK(qi::SplitShellArgs(ba).empty());
        }

        // Model & effort identifier validators (real Vertex/OpenAI/Codex/budget formats)
        CHECK(qi::IsValidAcpModelId("claude-sonnet-4@20250514"));
        CHECK(qi::IsValidAcpModelId("openai/gpt-5.2"));
        CHECK(qi::IsValidAcpModelId("gpt-6.1-sol[1m]"));
        CHECK(qi::IsValidAcpModelId("model+plus(v1)"));
        CHECK(!qi::IsValidAcpModelId(""));
        CHECK(!qi::IsValidAcpModelId(" leading"));
        CHECK(!qi::IsValidAcpModelId("trailing "));
        CHECK(!qi::IsValidAcpModelId("bad\\model"));
        CHECK(!qi::IsValidAcpModelId("bad..model"));
        CHECK(!qi::IsValidAcpModelId("bad\nmodel"));
        CHECK(!qi::IsValidAcpModelId(std::string("bad\0model", 9)));
        CHECK(!qi::IsValidAcpModelId(std::string(qi::kMaxAcpModelIdBytes + 1, 'm')));

        CHECK(qi::IsValidAcpEffort("xhigh"));
        CHECK(qi::IsValidAcpEffort("0"));
        CHECK(qi::IsValidAcpEffort("4096"));
        CHECK(qi::IsValidAcpEffort("budget:1024"));
        CHECK(!qi::IsValidAcpEffort(""));
        CHECK(!qi::IsValidAcpEffort("bad effort"));
        CHECK(!qi::IsValidAcpEffort("bad/effort"));
        CHECK(!qi::IsValidAcpEffort("bad..effort"));
        CHECK(!qi::IsValidAcpEffort("bad\neffort"));
        CHECK(!qi::IsValidAcpEffort(std::string(qi::kMaxAcpEffortBytes + 1, 'e')));

        // ExtractInternalQiPageName (anti-replaceState page binding helper)
        CHECK(qi::ExtractInternalQiPageName("qi://ui/Settings.html#agent") == "settings.html");
        CHECK(qi::ExtractInternalQiPageName("qi://ui/agent.html?x=1") == "agent.html");
        CHECK(qi::ExtractInternalQiPageName("qi://ui/../settings.html").empty());
        CHECK(qi::ExtractInternalQiPageName("https://example.com/settings.html").empty());

        // UTF-8 preservation & incomplete-tail truncation in bounded ACP text cleaning (ExtractAcpRpcError)
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String("caf\xC3\xA9")) == "caf\xC3\xA9");
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E")) ==
              "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String("Model \xE2\x9C\x93")) == "Model \xE2\x9C\x93");
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String("\xF0\x9F\x9A\x80")) == "\xF0\x9F\x9A\x80");
        std::string split_utf8 = std::string(1023, 'a') + "\xC3\xA9";  // 1025 bytes, splits 2-byte UTF-8 at 1024
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String(split_utf8)) == std::string(1023, 'a'));
        std::string split_utf8_3 = std::string(1022, 'b') + "\xE6\x97\xA5";  // splits 3-byte UTF-8 at 1024
        CHECK(qi::ExtractAcpRpcError(qi::JsonValue::String(split_utf8_3)) == std::string(1022, 'b'));

        // ApplyConfigUpdateJson & LoadConfig/SaveConfig parity for ACP fields
        qi::Config base;
        qi::Config out;
        bool acp_changed = false;
        CHECK(qi::ApplyConfigUpdateJson(
            base,
            R"({"agent_acp_harness":"codex-acp","agent_acp_model":"claude-sonnet-4@20250514","agent_acp_effort":"4096","agent_acp_custom_command":"/usr/local/bin/custom-acp","agent_acp_custom_args":"--acp --name \"Qi ACP\""})",
            &out, &err, &acp_changed));
        CHECK(acp_changed);
        CHECK(out.agent_acp_harness == "codex-acp");
        CHECK(out.agent_acp_model == "claude-sonnet-4@20250514");
        CHECK(out.agent_acp_effort == "4096");
        CHECK(out.agent_acp_custom_command == "/usr/local/bin/custom-acp");
        CHECK(out.agent_acp_custom_args == "--acp --name \"Qi ACP\"");

        // Clearing all 5 ACP fields back to "" succeeds
        qi::Config cleared;
        acp_changed = false;
        CHECK(qi::ApplyConfigUpdateJson(
            out,
            R"({"agent_acp_harness":"","agent_acp_model":"","agent_acp_effort":"","agent_acp_custom_command":"","agent_acp_custom_args":""})",
            &cleared, &err, &acp_changed));
        CHECK(acp_changed);
        CHECK(cleared.agent_acp_harness.empty() && cleared.agent_acp_model.empty() &&
              cleared.agent_acp_effort.empty() && cleared.agent_acp_custom_command.empty() &&
              cleared.agent_acp_custom_args.empty());

        const std::vector<std::string> bad_acp_patches = {
            R"({"agent_acp_custom_command":"   "})",
            R"({"agent_acp_custom_command":"/bin/sh"})",
            R"({"agent_acp_custom_command":"../evil"})",
            R"({"agent_acp_custom_command":"/usr/bin/../bin/acp"})",
            R"({"agent_acp_custom_command":"my-acp --flag"})",
            R"({"agent_acp_custom_args":"--broken 'quote"})",
            R"({"agent_acp_custom_args":"--ctrl\u0001"})",
            R"({"agent_acp_custom_args":"--nul\u0000"})",
            R"({"agent_acp_custom_args":"--trail\\"})",
            R"({"agent_acp_harness":"bad/harness"})",
            R"({"agent_acp_model":"bad\\model"})",
            R"({"agent_acp_effort":"bad effort"})",
        };
        for (const auto& patch : bad_acp_patches) {
          qi::Config untouched = out;
          bool flag = true;
          err.clear();
          CHECK(!qi::ApplyConfigUpdateJson(out, patch, &untouched, &err, &flag));
          CHECK(!err.empty());
          CHECK(!flag);
          CHECK(untouched.agent_acp_custom_command == out.agent_acp_custom_command);
          CHECK(untouched.agent_acp_custom_args == out.agent_acp_custom_args);
        }

        // Poisoned config.toml & poisoned in-memory SaveConfig both fail closed
        fs::path pcfg = tmp / "acp-poisoned.toml";
        {
          std::ofstream f(pcfg, std::ios::trunc);
          f << "[agent]\n"
            << "acp_harness = \"bad/id\"\n"
            << "acp_model = \"bad..model\"\n"
            << "acp_effort = \"bad effort\"\n"
            << "acp_custom_command = \"/bin/bash\"\n"
            << "acp_custom_args = \"--unclosed 'quote\"\n";
        }
        auto pload = qi::LoadConfig(pcfg.string());
        CHECK(pload.agent_acp_harness.empty());
        CHECK(pload.agent_acp_model.empty());
        CHECK(pload.agent_acp_effort.empty());
        CHECK(pload.agent_acp_custom_command.empty());
        CHECK(pload.agent_acp_custom_args.empty());

        qi::Config mem_bad;
        mem_bad.agent_acp_custom_command = "/bin/sh";
        mem_bad.agent_acp_custom_args = "--bad \"quote";
        mem_bad.agent_acp_effort = "bad effort";
        fs::path scfg = tmp / "acp-sanitized.toml";
        CHECK(qi::SaveConfig(mem_bad, scfg.string()));
        auto sreload = qi::LoadConfig(scfg.string());
        CHECK(sreload.agent_acp_custom_command.empty());
        CHECK(sreload.agent_acp_custom_args.empty());
        CHECK(sreload.agent_acp_effort.empty());
      }

      // 21b. Executable resolution, mise wrapper variants, symlinks & custom shell-symlink blocking
      {
        fs::path rhome = tmp / "res-home";
        fs::path rbin = rhome / ".local" / "bin";
        fs::path rreal = rhome / "real";
        fs::path rmise = rhome / ".local" / "share" / "mise" / "installs";
        fs::path rshims = rhome / ".local" / "share" / "mise" / "shims";
        fs::path routside = tmp / "res-outside";
        fs::create_directories(rbin);
        fs::create_directories(rreal);
        fs::create_directories(rmise / "codex" / "1.0.0" / "bin");
        fs::create_directories(rmise / "codex" / "1.0.0" / "lib");
        fs::create_directories(rmise / "bun" / "1.4.2" / "bin");
        fs::create_directories(rmise / "escape" / "1.0.0" / "bin");
        fs::create_directories(rshims);
        fs::create_directories(routside);

        auto mk_exec = [](const fs::path& p, const std::string& body, mode_t mode = 0755) {
          std::ofstream out(p);
          out << body;
          out.close();
          ::chmod(p.c_str(), mode);
        };
        // Real executable + relative symlink (legitimate Linux pattern: bunx -> ./bun, lib symlink)
        mk_exec(rreal / "my-acp", "#!/bin/sh\nexit 0\n", 0755);
        ::symlink((rreal / "my-acp").c_str(), (rbin / "my-acp").c_str());
        mk_exec(rmise / "bun" / "1.4.2" / "bin" / "bun", "#!/bin/sh\nexit 0\n", 0755);
        ::symlink("./bun", (rmise / "bun" / "1.4.2" / "bin" / "bunx").c_str());
        mk_exec(rmise / "codex" / "1.0.0" / "lib" / "codex-real", "#!/bin/sh\nexit 0\n", 0755);
        ::symlink("../lib/codex-real", (rmise / "codex" / "1.0.0" / "bin" / "codex").c_str());

        // World-writable target & symlink to world-writable target -> rejected
        mk_exec(rbin / "ww-bin", "#!/bin/sh\nexit 0\n", 0777);
        ::symlink((rbin / "ww-bin").c_str(), (rbin / "ww-link").c_str());
        // Non-executable file & directory -> rejected
        mk_exec(rbin / "non-exec", "#!/bin/sh\nexit 0\n", 0644);
        fs::create_directories(rbin / "dir-as-bin");

        // Escape symlink inside mise version dir -> outside tool_dir -> rejected
        mk_exec(routside / "escape", "#!/bin/sh\nexit 0\n", 0755);
        ::symlink((routside / "escape").c_str(), (rmise / "escape" / "1.0.0" / "bin" / "escape").c_str());

        // Real mise wrappers: single-quoted /usr/bin/mise x, unquoted mise x, bunx->bun tool, and multi-line poison
        mk_exec(rbin / "codex",
                "#!/bin/bash\n/usr/bin/mise use -g --quiet 'codex' >&2 || exit 1\n"
                "exec /usr/bin/mise x 'codex' -- codex \"$@\"\n");
        mk_exec(rbin / "bunx", "#!/bin/bash\nexec mise x \"bun\" -- bunx \"$@\"\n");
        mk_exec(rbin / "codex-unq", "#!/bin/bash\nexec mise x codex -- codex \"$@\"\n");
        mk_exec(rbin / "codex-poison",
                "#!/bin/bash\nmise use -g \"../../evil\" || exit 1\nexec mise x \"codex\" -- codex \"$@\"\n");
        // Chained symlink to fake `mise` binary (uninstalled tool -> fail closed)
        mk_exec(rreal / "mise", "#!/bin/sh\nexit 0\n", 0755);
        ::symlink((rreal / "mise").c_str(), (rreal / "mise-hop").c_str());
        ::symlink((rreal / "mise-hop").c_str(), (rbin / "uninstalled-tool").c_str());

        // Custom command symlink pointing to /bin/sh -> blocked by canonical check in DiscoverAcpHarnesses
        ::symlink("/bin/sh", (rbin / "sneaky-acp").c_str());

        qi::AcpDiscoveryEnv renv{rhome.string(), rbin.string(), rmise.string()};
        CHECK(qi::ResolveInstalledExecutable("my-acp", &renv) == (rbin / "my-acp").string());
        CHECK(qi::ResolveInstalledExecutable((rbin / "my-acp").string(), &renv) ==
              (rbin / "my-acp").string());
        CHECK(qi::ResolveInstalledExecutable("bunx", &renv) ==
              (rmise / "bun" / "1.4.2" / "bin" / "bunx").string());
        // Single-quoted /usr/bin/mise wrapper resolves both by bare name AND by absolute path!
        CHECK(qi::ResolveInstalledExecutable("codex", &renv) ==
              (rmise / "codex" / "1.0.0" / "bin" / "codex").string());
        CHECK(qi::ResolveInstalledExecutable((rbin / "codex").string(), &renv) ==
              (rmise / "codex" / "1.0.0" / "bin" / "codex").string());
        // Poisoned multi-line mise wrapper, chained symlink to mise, escape symlink, ww, non-exec, dir, traversal
        CHECK(qi::ResolveInstalledExecutable("codex-poison", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable((rbin / "codex-poison").string(), &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("uninstalled-tool", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("escape", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("ww-bin", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("ww-link", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("non-exec", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("dir-as-bin", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("./my-acp", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable("../my-acp", &renv).empty());
        CHECK(qi::ResolveInstalledExecutable((rbin / ".." / "bin" / "my-acp").string(), &renv)
                  .empty());

        auto find_custom = [](const std::vector<qi::AcpHarness>& list) -> const qi::AcpHarness* {
          for (const auto& h : list) {
            if (h.id == "custom") return &h;
          }
          return nullptr;
        };
        // Custom symlink to /bin/sh fails closed
        {
          qi::Config c;
          c.agent_acp_custom_command = (rbin / "sneaky-acp").string();
          c.agent_acp_custom_args = "-c id";
          auto list = qi::DiscoverAcpHarnesses(c, &renv);
          const auto* ch = find_custom(list);
          CHECK(ch != nullptr && !ch->installed && ch->command.empty() && ch->args.empty());
        }
        // Valid custom command + malformed args fails closed
        {
          qi::Config c;
          c.agent_acp_custom_command = (rbin / "my-acp").string();
          c.agent_acp_custom_args = "--broken 'quote";
          auto list = qi::DiscoverAcpHarnesses(c, &renv);
          const auto* ch = find_custom(list);
          CHECK(ch != nullptr && !ch->installed && ch->command.empty() && ch->args.empty());
        }
        // Valid custom command + valid quoted args succeeds
        {
          qi::Config c;
          c.agent_acp_custom_command = (rbin / "my-acp").string();
          c.agent_acp_custom_args = "--acp --label \"My Agent\"";
          auto list = qi::DiscoverAcpHarnesses(c, &renv);
          const auto* ch = find_custom(list);
          CHECK(ch != nullptr && ch->installed && ch->args.size() == 3 &&
                ch->args[2] == "My Agent");
        }
      }

      // 21c. BuildAcpChildEnv hardened denylist & PATH sanitization
      {
        std::vector<std::string> env_strs = {
            "HOME=/home/test",
            "USER=michael",
            "OPENAI_API_KEY=sk-test-keep",
            "ANTHROPIC_API_KEY=sk-ant-keep",
            "GEMINI_API_KEY=gem-keep",
            "CODEX_HOME=/home/test/.codex",
            "NODE_EXTRA_CA_CERTS=/etc/ssl/ca.pem",
            "NPM_CONFIG_REGISTRY=https://registry.example.test",
            "QI_TEST_ACP_MODE=normal",
            // Must ALL be stripped:
            "LD_PRELOAD=/evil.so",
            "LD_LIBRARY_PATH=/evil",
            "LD_AUDIT=/evil.so",
            "LD_ORIGIN_PATH=/evil",
            "DYLD_INSERT_LIBRARIES=/evil.dylib",
            "QI_KEYRING_APP=chrome",
            "GCONV_PATH=/evil",
            "GLIBC_TUNABLES=glibc.malloc.check=1",
            "IFS=:",
            "BASH_ENV=/evil.sh",
            "ENV=/evil.sh",
            "SHELLOPTS=xtrace",
            "PS4=$(id)",
            "BASH_FUNC_foo%%=() { id; }",
            "ZDOTDIR=/evil",
            "NODE_OPTIONS=--require=/evil.js",
            "NODE_PATH=/evil",
            "PYTHONSTARTUP=/evil.py",
            "PYTHONPATH=/evil",
            "PYTHONUSERBASE=/evil",
            "RUBYOPT=-revil",
            "PERL5OPT=-Mevil",
            "PERL5DB=system('id')",
            "JAVA_TOOL_OPTIONS=-javaagent:/evil.jar",
            "BUN_OPTIONS=--preload=/evil.js",
            "OPENSSL_CONF=/evil.cnf",
            "OPENSSL_ENGINES=/evil",
            "OPENSSL_MODULES=/evil",
            "DOTNET_STARTUP_HOOKS=/evil.dll",
            "NPM_CONFIG_SCRIPT_SHELL=/evil/sh",
            "npm_config_userconfig=/evil/.npmrc",
            "npm_config_globalconfig=/evil/.npmrc",
            "NOEQUALS",
            "=emptykey",
            "BAD KEY=1",
            "PATH=/old/bin",
        };
        std::vector<char*> raw_env;
        for (auto& s : env_strs) raw_env.push_back(s.data());
        raw_env.push_back(nullptr);

        fs::path ww_dir = tmp / "ww-path-dir";
        fs::create_directories(ww_dir);
        ::chmod(ww_dir.c_str(), 0777);
        std::string dirty_path =
            ".:rel/bin:/clean/bin:/usr/../etc:" + ww_dir.string() + ":/usr/bin";
        auto clean = qi::BuildAcpChildEnv(raw_env.data(), dirty_path);
        std::set<std::string> env_set(clean.begin(), clean.end());
        CHECK(env_set.count("HOME=/home/test") == 1);
        CHECK(env_set.count("USER=michael") == 1);
        CHECK(env_set.count("OPENAI_API_KEY=sk-test-keep") == 1);
        CHECK(env_set.count("ANTHROPIC_API_KEY=sk-ant-keep") == 1);
        CHECK(env_set.count("GEMINI_API_KEY=gem-keep") == 1);
        CHECK(env_set.count("CODEX_HOME=/home/test/.codex") == 1);
        CHECK(env_set.count("NODE_EXTRA_CA_CERTS=/etc/ssl/ca.pem") == 1);
        CHECK(env_set.count("NPM_CONFIG_REGISTRY=https://registry.example.test") == 1);
        CHECK(env_set.count("QI_TEST_ACP_MODE=normal") == 1);
        CHECK(env_set.count("PATH=/clean/bin:/usr/bin") == 1);
        CHECK(clean.size() == 10);

        // All-invalid child_path falls back to safe default system PATH (never empty PATH=).
        auto fb = qi::BuildAcpChildEnv(nullptr, ".:..:rel/bin:" + ww_dir.string());
        CHECK(fb.size() == 1 && fb[0] == "PATH=/usr/local/bin:/usr/bin:/bin");
      }

      // 21d. Subprocess FD hygiene, env scrubbing, CWD validation, custom spawn & zombie-free reaping
      {
        fs::path probe_acp = tmp / "probe-acp.py";
        {
          std::ofstream out(probe_acp);
          out << R"PY(#!/usr/bin/env python3
import errno, json, os, signal, subprocess, sys
mode = os.environ.get("QI_PROBE_MODE", "inspect")
if mode == "ignore_sigterm":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
for line in sys.stdin:
    line = line.strip()
    if not line: continue
    msg = json.loads(line)
    m = msg.get("method")
    mid = msg.get("id")
    if m == "initialize":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"protocolVersion":1,"agentInfo":{"name":"ProbeACP","version":"1.0"}}}), flush=True)
    elif m == "session/new":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"sessionId":"sess-probe"}}), flush=True)
    elif m == "session/prompt":
        txt = msg["params"]["prompt"][0]["text"]
        if txt == "crash_now":
            os._exit(2)
        if txt == "spawn_escaped_grandchild":
            # Detached grandchild holding stdout open to verify StopProcess/Shutdown never hangs.
            subprocess.Popen(["sleep", "30"], start_new_session=True)
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
            continue
        sentinel_fd = int(txt)
        leaked = True
        try:
            os.fstat(sentinel_fd)
        except OSError as e:
            if e.errno == errno.EBADF:
                leaked = False
        extra_fds = []
        for name in os.listdir("/proc/self/fd"):
            fd = int(name)
            if fd <= 2:
                continue
            try:
                target = os.readlink(f"/proc/self/fd/{fd}")
            except OSError:
                continue
            if not target.endswith("/fd"):
                extra_fds.append(fd)
        report = {
            "leaked": leaked,
            "extra_fds": extra_fds,
            "cwd": os.getcwd(),
            "has_node_opts": "NODE_OPTIONS" in os.environ,
            "has_openssl_conf": "OPENSSL_CONF" in os.environ,
            "has_py_startup": "PYTHONSTARTUP" in os.environ,
            "has_bash_env": "BASH_ENV" in os.environ,
            "has_keyring": "QI_KEYRING_TEST" in os.environ,
            "safe_marker": os.environ.get("QI_SAFE_MARKER", ""),
        }
        print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"sess-probe","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":json.dumps(report)}}}}), flush=True)
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
)PY";
        }
        ::chmod(probe_acp.c_str(), 0755);

        fs::path sentinel_file = tmp / "fd-sentinel.txt";
        std::ofstream(sentinel_file) << "secret-fd";
        // Deliberately open WITHOUT O_CLOEXEC to prove SpawnProcess closes inherited non-stdio FDs.
        int sentinel_fd = ::open(sentinel_file.c_str(), O_RDONLY);
        CHECK(sentinel_fd > 2);

        ::setenv("NODE_OPTIONS", "--require=/nonexistent.js", 1);
        ::setenv("OPENSSL_CONF", "/nonexistent/openssl.cnf", 1);
        ::setenv("PYTHONSTARTUP", "/nonexistent/startup.py", 1);
        ::setenv("BASH_ENV", "/nonexistent/bash_env.sh", 1);
        ::setenv("QI_KEYRING_TEST", "1", 1);
        ::setenv("QI_SAFE_MARKER", "preserved-ok", 1);

        qi::AcpHarness ph;
        ph.id = "probe";
        ph.name = "Probe ACP";
        ph.installed = true;
        ph.transport = "native";
        ph.command = probe_acp.string();

        // Invalid CWD fails closed in SpawnProcess / ConnectSync
        {
          qi::AcpManager bad_cwd_mgr("", tmp.string());
          bad_cwd_mgr.SetWorkDir("relative/path");
          std::string err;
          CHECK(!bad_cwd_mgr.ConnectSync(ph, "", "", &err));
          CHECK(err.find("working directory") != std::string::npos);
          bad_cwd_mgr.SetWorkDir((tmp / "nonexistent-dir").string());
          CHECK(!bad_cwd_mgr.ConnectSync(ph, "", "", &err));
          bad_cwd_mgr.SetWorkDir(sentinel_file.string());
          CHECK(!bad_cwd_mgr.ConnectSync(ph, "", "", &err));
          bad_cwd_mgr.Shutdown();
        }

        // Custom harness pointing at /bin/sh or arg with embedded NUL fails closed in SpawnProcess
        {
          qi::AcpManager c_mgr("", tmp.string());
          qi::AcpHarness bad_custom;
          bad_custom.id = "custom";
          bad_custom.name = "Custom ACP";
          bad_custom.installed = true;
          bad_custom.transport = "custom";
          bad_custom.command = "/bin/sh";
          std::string err;
          CHECK(!c_mgr.ConnectSync(bad_custom, "", "", &err));

          qi::AcpHarness nul_arg = ph;
          nul_arg.args = {std::string("a\0b", 3)};
          CHECK(!c_mgr.ConnectSync(nul_arg, "", "", &err));
          c_mgr.Shutdown();
        }

        // Live FD-leak, env-scrubbing, CWD check, and clean Shutdown zombie-free reaping
        {
          fs::path work_sub = tmp / "acp-cwd-sub";
          fs::create_directories(work_sub);
          qi::AcpManager mgr("", work_sub.string());
          std::string streamed;
          qi::AcpCallbacks cbs;
          cbs.on_delta = [&](const std::string&, const std::string& d) { streamed += d; };
          mgr.SetCallbacks(std::move(cbs));

          std::string err, stop;
          CHECK(mgr.ConnectSync(ph, "", "", &err));
          int child_pid = mgr.ChildPid();
          CHECK(child_pid > 0);
          CHECK(mgr.PromptSync("fd1", std::to_string(sentinel_fd), &stop, &err));
          qi::JsonValue rep;
          CHECK(qi::ParseJson(streamed, &rep) && rep.IsObject());
          CHECK(!rep.GetBool("leaked", true));
          CHECK(rep.Find("extra_fds") && rep.Find("extra_fds")->arr_val.empty());
          CHECK(rep.GetString("cwd") == fs::canonical(work_sub).string());
          CHECK(!rep.GetBool("has_node_opts", true));
          CHECK(!rep.GetBool("has_openssl_conf", true));
          CHECK(!rep.GetBool("has_py_startup", true));
          CHECK(!rep.GetBool("has_bash_env", true));
          CHECK(!rep.GetBool("has_keyring", true));
          CHECK(rep.GetString("safe_marker") == "preserved-ok");

          mgr.Shutdown();
          CHECK(mgr.ChildPid() == -1);
          CHECK(::kill(child_pid, 0) == -1 && errno == ESRCH);
          CHECK(!fs::exists("/proc/" + std::to_string(child_pid)));
        }

        // SIGTERM-ignoring child is escalated to SIGKILL and reaped with zero zombie
        {
          ::setenv("QI_PROBE_MODE", "ignore_sigterm", 1);
          qi::AcpManager mgr("", tmp.string());
          std::string err;
          CHECK(mgr.ConnectSync(ph, "", "", &err));
          int child_pid = mgr.ChildPid();
          CHECK(child_pid > 0);
          mgr.Shutdown();
          ::unsetenv("QI_PROBE_MODE");
          CHECK(::kill(child_pid, 0) == -1 && errno == ESRCH);
          CHECK(!fs::exists("/proc/" + std::to_string(child_pid)));
        }

        // Unexpected child crash is reaped by ReaderLoop with zero zombie even before Shutdown()
        {
          qi::AcpManager mgr("", tmp.string());
          std::string err, stop;
          CHECK(mgr.ConnectSync(ph, "", "", &err));
          int child_pid = mgr.ChildPid();
          CHECK(child_pid > 0);
          CHECK(!mgr.PromptSync("c1", "crash_now", &stop, &err));
          bool reaped = false;
          for (int i = 0; i < 40; ++i) {
            if (::kill(child_pid, 0) == -1 && errno == ESRCH &&
                !fs::exists("/proc/" + std::to_string(child_pid))) {
              reaped = true;
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
          }
          CHECK(reaped);
          CHECK(mgr.ChildPid() == -1);
          mgr.Shutdown();
        }

        // Escaped grandchild holding stdout open must NOT hang Shutdown()!
        {
          qi::AcpManager mgr("", tmp.string());
          std::string err, stop;
          CHECK(mgr.ConnectSync(ph, "", "", &err));
          CHECK(mgr.PromptSync("eg1", "spawn_escaped_grandchild", &stop, &err));
          auto t0 = std::chrono::steady_clock::now();
          mgr.Shutdown();
          auto elapsed_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
          CHECK(elapsed_ms < 4000);
        }

        ::close(sentinel_fd);
        ::unsetenv("NODE_OPTIONS");
        ::unsetenv("OPENSSL_CONF");
        ::unsetenv("PYTHONSTARTUP");
        ::unsetenv("BASH_ENV");
        ::unsetenv("QI_KEYRING_TEST");
        ::unsetenv("QI_SAFE_MARKER");
      }

      // 21e. Fail-closed permission lifecycle, queue cap, input bounds & atomic symlink-safe prefs
      {
        fs::path perm_acp = tmp / "perm-acp.py";
        {
          std::ofstream out(perm_acp);
          out << R"PY(#!/usr/bin/env python3
import json, sys
cur_sid = "sess-1"
sid_seq = 1
def next_msg():
    for line in sys.stdin:
        line = line.strip()
        if line:
            return json.loads(line)
    return None

while True:
    msg = next_msg()
    if msg is None:
        break
    m = msg.get("method")
    mid = msg.get("id")
    if m == "initialize":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"protocolVersion":1,"agentInfo":{"name":"PermACP","version":"1.0"}}}), flush=True)
    elif m == "session/new":
        sid_seq += 1
        cur_sid = f"sess-{sid_seq}"
        print(json.dumps({
            "jsonrpc":"2.0","id":mid,"result":{
                "sessionId":cur_sid,
                "models":{
                    "currentModelId":"claude-sonnet-4@20250514",
                    "availableModels":[
                        {"modelId":"claude-sonnet-4@20250514","name":"Sonnet 4","_meta":{"reasoningEffort":"4096","reasoningEfforts":[{"value":"0","label":"Off"},{"value":"4096","label":"4k"}]}},
                        {"modelId":"gpt-6.1-sol[1m]","name":"Sol 1M"}
                    ]
                }
            }
        }), flush=True)
    elif m == "session/set_model":
        print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{}}), flush=True)
    elif m == "session/prompt":
        txt = msg["params"]["prompt"][0]["text"]
        if txt == "ask_one":
            print(json.dumps({
                "jsonrpc":"2.0","id":9001,"method":"session/request_permission",
                "params":{
                    "sessionId":cur_sid,
                    "toolCall":{"title":"Run command","rawInput":{"command":"echo hi"}},
                    "options":[
                        {"optionId":"allow_once","name":"Allow once","kind":"allow_once"},
                        {"optionId":"allow_once","name":"Spoofed dup","kind":"allow_always"},
                        {"optionId":"reject_once","name":"Reject","kind":"reject_once"}
                    ]
                }
            }), flush=True)
            rep = next_msg()
            oc = rep["result"]["outcome"]
            out_txt = oc["outcome"] + ":" + oc.get("optionId", "")
            print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":cur_sid,"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":out_txt}}}}), flush=True)
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
        elif txt == "ask_auto_cancels":
            # 1) Zero options, 2) foreign sessionId, 3) non-string sessionId, 4) empty sessionId, 5) missing sessionId -> all 5 auto-cancel!
            reqs = [
                {"jsonrpc":"2.0","id":9101,"method":"session/request_permission","params":{"sessionId":cur_sid,"options":[]}},
                {"jsonrpc":"2.0","id":9102,"method":"session/request_permission","params":{"sessionId":"foreign-sid","options":[{"optionId":"allow_once","name":"A"}]}},
                {"jsonrpc":"2.0","id":9103,"method":"session/request_permission","params":{"sessionId":12345,"options":[{"optionId":"allow_once","name":"A"}]}},
                {"jsonrpc":"2.0","id":9104,"method":"session/request_permission","params":{"sessionId":"","options":[{"optionId":"allow_once","name":"A"}]}},
                {"jsonrpc":"2.0","id":9105,"method":"session/request_permission","params":{"options":[{"optionId":"allow_once","name":"A"}]}},
            ]
            for r in reqs:
                print(json.dumps(r), flush=True)
            outcomes = []
            for _ in range(len(reqs)):
                rep = next_msg()
                outcomes.append(rep["result"]["outcome"]["outcome"])
            print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":cur_sid,"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":",".join(outcomes)}}}}), flush=True)
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"end_turn"}}), flush=True)
        elif txt == "flood_40":
            # Emit 40 concurrent permission requests: 8 excess must immediately auto-cancel.
            for i in range(40):
                print(json.dumps({
                    "jsonrpc":"2.0","id":9200+i,"method":"session/request_permission",
                    "params":{"sessionId":cur_sid,"options":[{"optionId":"allow_once","name":"Allow"}]}
                }), flush=True)
            # Wait for the 8 immediate excess cancellations before signaling readiness for CancelPrompt().
            cancelled_count = 0
            while cancelled_count < 8:
                rep = next_msg()
                if rep is None:
                    break
                if "result" in rep and rep["result"].get("outcome", {}).get("outcome") == "cancelled":
                    cancelled_count += 1
            print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":cur_sid,"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"excess:8|"}}}}), flush=True)
            got_cancel_notif = False
            while cancelled_count < 40 or not got_cancel_notif:
                rep = next_msg()
                if rep is None:
                    break
                if rep.get("method") == "session/cancel":
                    got_cancel_notif = True
                elif "result" in rep and rep["result"].get("outcome", {}).get("outcome") == "cancelled":
                    cancelled_count += 1
            print(json.dumps({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":cur_sid,"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":f"cancelled:{cancelled_count}"}}}}), flush=True)
            print(json.dumps({"jsonrpc":"2.0","id":mid,"result":{"stopReason":"cancelled"}}), flush=True)
)PY";
        }
        ::chmod(perm_acp.c_str(), 0755);

        fs::path prefs_dir = tmp / "acp-prefs-sec";
        fs::create_directories(prefs_dir);
        fs::path good_prefs = prefs_dir / "acp-prefs.json";

        qi::AcpManager mgr(good_prefs.string(), tmp.string());
        std::mutex pmu;
        std::condition_variable pcv;
        std::vector<std::string> perm_payloads;
        std::string streamed;
        qi::AcpCallbacks cbs;
        cbs.on_delta = [&](const std::string&, const std::string& d) {
          std::lock_guard<std::mutex> l(pmu);
          streamed += d;
          pcv.notify_all();
        };
        cbs.on_permission = [&](const std::string&, const std::string& payload) {
          std::lock_guard<std::mutex> l(pmu);
          perm_payloads.push_back(payload);
          pcv.notify_all();
        };
        mgr.SetCallbacks(std::move(cbs));

        qi::AcpHarness mh;
        mh.id = "perm-mock";
        mh.name = "Perm Mock";
        mh.installed = true;
        mh.transport = "native";
        mh.command = perm_acp.string();

        std::string err;
        CHECK(mgr.ConnectSync(mh, "", "", &err));

        // Verify valid acp-prefs.json was created atomically with 0600 and zero .qi.tmp.* leftovers
        struct stat pst {};
        CHECK(::lstat(good_prefs.c_str(), &pst) == 0 && (pst.st_mode & 0777) == 0600);
        CHECK(count_tmp_files(prefs_dir) == 0);

        // Verify model/effort validation with @, [1m], numeric "4096", and unlisted rejection
        CHECK(mgr.SetEffortSync("4096", &err));
        CHECK(!mgr.SetEffortSync("unlisted-effort", &err));
        CHECK(!mgr.SetEffortSync("bad effort", &err));
        CHECK(mgr.SetModelSync("gpt-6.1-sol[1m]", &err));
        CHECK(!mgr.SetModelSync("unlisted-model", &err));
        CHECK(!mgr.SetModelSync("bad\\model", &err));

        // SelectHarness fails closed on unknown / invalid / uninstalled harness without killing live session!
        int live_pid = mgr.ChildPid();
        CHECK(live_pid > 0);
        qi::Config empty_cfg;
        CHECK(!mgr.SelectHarness("nonexistent-harness", empty_cfg, false, &err));
        CHECK(!mgr.SelectHarness("bad\nharness", empty_cfg, false, &err));
        CHECK(!mgr.SelectHarness("", empty_cfg, false, &err));
        CHECK(mgr.ChildPid() == live_pid);  // Live session untouched!

        // Prompt input bounds & validation
        std::string stop;
        CHECK(!mgr.PromptSync("bad\nid", "hello", &stop, &err));
        CHECK(!mgr.PromptSync("r1", "", &stop, &err));
        CHECK(!mgr.PromptSync("r1", std::string("a\0b", 3), &stop, &err));
        CHECK(!mgr.PromptSync("r1", std::string(qi::kMaxAcpFullPromptBytes + 1, 'x'), &stop, &err));
        CHECK(!mgr.SendPrompt("bad id", "hello", "", empty_cfg, &err));
        CHECK(!mgr.SendPrompt("r1", "", "", empty_cfg, &err));
        CHECK(!mgr.SendPrompt("r1", std::string(qi::kMaxAcpPromptTextBytes + 1, 'a'), "", empty_cfg,
                              &err));
        CHECK(!mgr.SendPrompt("r1", "ok", std::string(qi::kMaxAcpPageContextBytes + 1, 'b'),
                              empty_cfg, &err));
        CHECK(!mgr.SendPrompt("r1", "ok", std::string("x\0y", 3), empty_cfg, &err));

        // 1) Valid single-use permission response, optionId dedup, bad optionId preserves entry, replay rejected
        {
          {
            std::lock_guard<std::mutex> l(pmu);
            streamed.clear();
            perm_payloads.clear();
          }
          std::atomic<bool> prompt_ok{false};
          std::string prompt_err, prompt_stop;
          std::thread pt([&]() {
            prompt_ok = mgr.PromptSync("req-perm-1", "ask_one", &prompt_stop, &prompt_err);
          });

          std::string payload;
          {
            std::unique_lock<std::mutex> l(pmu);
            CHECK(pcv.wait_for(l, std::chrono::seconds(5), [&]() { return !perm_payloads.empty(); }));
            payload = perm_payloads.front();
          }
          qi::JsonValue pj;
          CHECK(qi::ParseJson(payload, &pj) && pj.IsObject());
          std::string req_id = pj.GetString("requestId");
          CHECK(!req_id.empty());
          // Duplicate allow_once option was deduplicated to 2 options (allow_once + reject_once)
          CHECK(pj.Find("options") && pj.Find("options")->arr_val.size() == 2);
          CHECK(mgr.PendingPermissionCount() == 1);

          // Reject malformed/unknown requestId, unlisted optionId, empty optionId (not cancelled), cancelled+optionId
          CHECK(!mgr.RespondPermission("unknown-perm", "allow_once", false, &err));
          CHECK(!mgr.RespondPermission("bad\nid", "allow_once", false, &err));
          CHECK(!mgr.RespondPermission(req_id, "allow_always", false, &err));
          CHECK(mgr.PendingPermissionCount() == 1);  // Unlisted optionId did NOT consume pending perm!
          CHECK(!mgr.RespondPermission(req_id, "", false, &err));
          CHECK(mgr.PendingPermissionCount() == 1);
          CHECK(!mgr.RespondPermission(req_id, "allow_once", true, &err));
          CHECK(mgr.PendingPermissionCount() == 1);

          // Single-use valid response succeeds ONCE
          CHECK(mgr.RespondPermission(req_id, "allow_once", false, &err));
          CHECK(mgr.PendingPermissionCount() == 0);
          // Replay of same requestId fails closed!
          CHECK(!mgr.RespondPermission(req_id, "allow_once", false, &err));
          CHECK(!mgr.RespondPermission(req_id, "", true, &err));

          pt.join();
          CHECK(prompt_ok.load());
          CHECK(streamed == "selected:allow_once");
        }

        // 2) Valid cancellation flow
        {
          {
            std::lock_guard<std::mutex> l(pmu);
            streamed.clear();
            perm_payloads.clear();
          }
          std::atomic<bool> prompt_ok{false};
          std::string prompt_err, prompt_stop;
          std::thread pt([&]() {
            prompt_ok = mgr.PromptSync("req-perm-2", "ask_one", &prompt_stop, &prompt_err);
          });

          std::string payload;
          {
            std::unique_lock<std::mutex> l(pmu);
            CHECK(pcv.wait_for(l, std::chrono::seconds(5), [&]() { return !perm_payloads.empty(); }));
            payload = perm_payloads.front();
          }
          qi::JsonValue pj;
          CHECK(qi::ParseJson(payload, &pj));
          std::string req_id = pj.GetString("requestId");
          CHECK(mgr.RespondPermission(req_id, "", true, &err));
          CHECK(mgr.PendingPermissionCount() == 0);
          CHECK(!mgr.RespondPermission(req_id, "", true, &err));  // replay rejected

          pt.join();
          CHECK(prompt_ok.load());
          CHECK(streamed == "cancelled:");
        }

        // 3) Zero-option, foreign-session, non-string, empty, and missing sessionId all auto-cancel without UI prompt
        {
          {
            std::lock_guard<std::mutex> l(pmu);
            streamed.clear();
            perm_payloads.clear();
          }
          CHECK(mgr.PromptSync("req-perm-3", "ask_auto_cancels", &stop, &err));
          CHECK(streamed == "cancelled,cancelled,cancelled,cancelled,cancelled");
          CHECK(perm_payloads.empty());
          CHECK(mgr.PendingPermissionCount() == 0);
        }

        // 4) Queue cap (32): flooding 40 requests auto-cancels 8 immediately, CancelPrompt drains remaining 32
        {
          {
            std::lock_guard<std::mutex> l(pmu);
            streamed.clear();
            perm_payloads.clear();
          }
          std::atomic<bool> prompt_ok{false};
          std::string prompt_err, prompt_stop;
          std::thread pt([&]() {
            prompt_ok = mgr.PromptSync("req-perm-4", "flood_40", &prompt_stop, &prompt_err);
          });

          {
            std::unique_lock<std::mutex> l(pmu);
            CHECK(pcv.wait_for(l, std::chrono::seconds(5), [&]() {
              return perm_payloads.size() == qi::kMaxAcpPendingPermissions &&
                     streamed.find("excess:8|") != std::string::npos;
            }));
          }
          CHECK(mgr.PendingPermissionCount() == qi::kMaxAcpPendingPermissions);
          mgr.CancelPrompt();
          pt.join();
          CHECK(prompt_ok.load());
          CHECK(prompt_stop == "cancelled");
          CHECK(streamed == "excess:8|cancelled:40");
          CHECK(mgr.PendingPermissionCount() == 0);
        }

        mgr.Shutdown();

        // Symlinked parent directory & FIFO refusal on acp-prefs.json (target file refusal tested in 16f)
        {
          fs::path real_pdir = tmp / "acp-prefs-real-dir";
          fs::create_directories(real_pdir);
          fs::path sym_pdir = tmp / "acp-prefs-sym-dir";
          ::symlink(real_pdir.c_str(), sym_pdir.c_str());

          qi::AcpManager sym_mgr((sym_pdir / "acp-prefs.json").string(), tmp.string());
          CHECK(sym_mgr.ConnectSync(mh, "", "", &err));
          CHECK(!fs::exists(real_pdir / "acp-prefs.json"));
          sym_mgr.Shutdown();

          fs::path fifo_prefs = prefs_dir / "prefs.fifo";
          ::mkfifo(fifo_prefs.c_str(), 0600);
          qi::AcpManager fifo_mgr(fifo_prefs.string(), tmp.string());
          CHECK(fifo_mgr.ConnectSync(mh, "", "", &err));
          fifo_mgr.Shutdown();

          // Tampered acp-prefs.json on disk is sanitized on load without crashing
          fs::path tampered_prefs = prefs_dir / "tampered-prefs.json";
          std::ofstream(tampered_prefs)
              << R"({"bad/hid":{"model":"x","effort":"low"},"perm-mock":{"model":"bad\\m","effort":"bad effort"}})";
          qi::AcpManager tam_mgr(tampered_prefs.string(), tmp.string());
          CHECK(tam_mgr.ConnectSync(mh, "", "", &err));
          tam_mgr.Shutdown();
        }
      }
    }
  }

  // 22. Non-ACP agent.send / StartAgentCompletion & ResolveAgentApiKey hardening
  {
    struct ScopedEnvVar {
      std::string name;
      bool had = false;
      std::string prev;
      ScopedEnvVar(std::string n, const char* val) : name(std::move(n)) {
        if (const char* cur = std::getenv(name.c_str())) {
          had = true;
          prev = cur;
        }
        if (val) {
          ::setenv(name.c_str(), val, 1);
        } else {
          ::unsetenv(name.c_str());
        }
      }
      ~ScopedEnvVar() {
        if (had) {
          ::setenv(name.c_str(), prev.c_str(), 1);
        } else {
          ::unsetenv(name.c_str());
        }
      }
    };
    struct ScopedFd {
      int fd = -1;
      explicit ScopedFd(int f) : fd(f) {}
      ~ScopedFd() {
        if (fd >= 0) ::close(fd);
      }
    };

    // Dynamically assemble test tokens so zero literal provider keys exist in source/history.
    auto make_tok = [](const char* p1, const char* p2, const char* body) {
      return std::string(p1) + std::string(p2) + std::string(body);
    };
    const std::string dyn_key_a = make_tok("tok", "_demo_", "alpha0123456789");
    const std::string dyn_key_b = make_tok("tok", "_demo_", "beta9876543210");
    const std::string dyn_sk_like = make_tok("s", "k-", "unitTestRedaction012345");
    const std::string dyn_gsk_like = make_tok("g", "sk_", "unitTestRedaction678901");
    const std::string dyn_xai_like = make_tok("x", "ai-", "unitTestRedaction234567");

    // 22a. Agent endpoint SSRF, scheme, IPv6/canonicalization & Link Preview parity
    {
      std::string norm;
      // Valid real-world providers & self-hosted HTTPS endpoints
      for (const char* good_https : {
               "https://api.openai.com/v1",
               "https://api.anthropic.com/v1",
               "https://openrouter.ai/api/v1",
               "https://api.x.ai/v1",
               "https://192.168.1.50:8443/v1",
               "https://100.64.0.2:8443/v1",
               "https://ollama.local/v1",
               "https://gpu-box:8443/v1",
               "https://127.0.0.1:8443/v1",
               "https://[::1]:8443/v1",
           }) {
        CHECK(qi::NormalizeAgentEndpointUrl(good_https, &norm));
        CHECK(!qi::BuildAgentCompletionsUrl(good_https).empty());
      }

      // Canonicalization parity with Chromium GURL (lowercase host, strip default port, IPv6 ntop)
      CHECK(qi::NormalizeAgentEndpointUrl("https://API.OpenAI.COM:443/v1", &norm) &&
            norm == "https://api.openai.com/v1");
      CHECK(qi::NormalizeAgentEndpointUrl("http://LOCALHOST:80/v1/", &norm) &&
            norm == "http://localhost/v1/");
      CHECK(qi::BuildAgentCompletionsUrl("http://LOCALHOST:80/v1/") ==
            "http://localhost/v1/chat/completions");
      CHECK(qi::NormalizeAgentEndpointUrl("http://[0:0:0:0:0:0:0:1]:11434/v1", &norm) &&
            norm == "http://[::1]:11434/v1");
      CHECK(qi::IsLoopbackAgentEndpointUrl("http://[0:0:0:0:0:0:0:1]:11434/v1"));
      CHECK(qi::IsLoopbackAgentEndpointUrl("http://localhost:11434/v1"));
      CHECK(qi::IsLoopbackAgentEndpointUrl("http://127.0.0.1:8080/v1"));
      CHECK(qi::IsLoopbackAgentEndpointUrl("https://[::1]:8443/v1"));
      CHECK(qi::NormalizeAgentEndpointUrl("http://localhost.:11434/v1", &norm) &&
            norm == "http://localhost:11434/v1");
      CHECK(!qi::IsLoopbackAgentEndpointUrl("https://api.openai.com/v1"));

      // Rejected endpoints: non-loopback cleartext HTTP, IMDS, unspecified, multicast, IPv6 bypasses, parser diffs
      for (const char* bad_ep : {
               "http://api.openai.com/v1",
               "http://example.com/v1",
               "http://192.168.1.10:11434/v1",
               "http://10.0.0.5:8080/v1",
               "http://127.0.0.2:8080/v1",
               "http://foo.localhost:8080/v1",
               "http://0.0.0.0:11434/v1",
               "https://0.0.0.0/v1",
               "http://[::]:11434/v1",
               "https://[::]/v1",
               "http://[::ffff:127.0.0.1]:11434/v1",
               "https://[::ffff:169.254.169.254]/v1",
               "http://169.254.169.254/latest/meta-data",
               "https://169.254.169.254/v1",
               "https://100.100.100.200/v1",
               "https://[fe80::1]/v1",
               "https://[fec0::1]/v1",
               "https://[fd00:ec2::254]/v1",
               "https://[fd00:0ec2:0:0:0:0:0:254]/v1",
               "https://metadata/v1",
               "https://metadata.google.internal/v1",
               "https://sub.metadata.google.internal/v1",
               "https://metadata.goog/v1",
               "https://sub.metadata.goog/v1",
               "https://metadata.azure.internal/v1",
               "https://instance-data/v1",
               "https://instance-data.ec2.internal/v1",
               "https://224.0.0.1/v1",
               "https://255.255.255.255/v1",
               "https://[ff02::1]/v1",
               "https://[64:ff9b::169.254.169.254]/v1",
               "https://api.openai.com:/v1",
               "http://127.0.0.1.:8080/v1",
               "https://api.openai.com/v1/../admin",
               "https://api.openai.com/./v1",
               "https://api.openai.com/v1\r\nX-Evil: 1",
               "https://user:pass@api.openai.com/v1",
           }) {
        CHECK(!qi::NormalizeAgentEndpointUrl(bad_ep, &norm));
        CHECK(!qi::IsLoopbackAgentEndpointUrl(bad_ep));
        CHECK(qi::BuildAgentCompletionsUrl(bad_ep).empty());
      }

      // Link preview SSRF parity additions
      CHECK(!qi::IsSafeLinkPreviewUrl("http://metadata.goog/"));
      CHECK(!qi::IsSafeLinkPreviewUrl("https://sub.metadata.goog/computeMetadata"));
      CHECK(!qi::IsSafeLinkPreviewUrl("http://localhost.localdomain/"));
      CHECK(!qi::IsSafeLinkPreviewUrl("https://router.home.arpa/"));
    }

    // 22b. API key validation, env-var precedence, plaintext-loopback suppression & in-process HasAgentApiKey
    {
      std::string clean;
      CHECK(qi::NormalizeAndValidateAgentApiKey(dyn_key_a, &clean) && clean == dyn_key_a);
      CHECK(qi::NormalizeAndValidateAgentApiKey(dyn_key_a + "\n", &clean) && clean == dyn_key_a);
      CHECK(qi::NormalizeAndValidateAgentApiKey(dyn_key_a + "\r\n", &clean) && clean == dyn_key_a);
      CHECK(qi::NormalizeAndValidateAgentApiKey(" \t" + dyn_key_a + " \r\n", &clean) &&
            clean == dyn_key_a);
      CHECK(qi::NormalizeAndValidateAgentApiKey(std::string(qi::kMaxAgentApiKeyBytes, 'K') + "\r\n",
                                                &clean) &&
            clean.size() == qi::kMaxAgentApiKeyBytes);

      CHECK(!qi::NormalizeAndValidateAgentApiKey("", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey("   \t\r\n", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey("\r\n" + dyn_key_a, &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey(dyn_key_a + "\n   ", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey(dyn_key_a + "\nsecond-line", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey(dyn_key_a + " extra", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey(dyn_key_a + "\x7f", &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey("\xEF\xBB\xBF" + dyn_key_a, &clean));
      CHECK(!qi::NormalizeAndValidateAgentApiKey(std::string(qi::kMaxAgentApiKeyBytes + 1, 'K'),
                                                 &clean));
      {
        std::string with_nul = dyn_key_a;
        with_nul.push_back('\0');
        with_nul += "tail";
        CHECK(!qi::NormalizeAndValidateAgentApiKey(with_nul, &clean));
      }

      // Env resolution & plaintext loopback ambient-key suppression
      {
        ScopedEnvVar e_openai("OPENAI_API_KEY", dyn_key_a.c_str());
        ScopedEnvVar e_qi("QI_AGENT_API_KEY", dyn_key_b.c_str());
        ScopedEnvVar e_custom("QI_TEST_CUSTOM_LOCAL_KEY", dyn_key_a.c_str());

        qi::Config cfg;
        cfg.agent_endpoint = "https://api.openai.com/v1";
        cfg.agent_api_key_env = "QI_AGENT_API_KEY";
        CHECK(qi::ResolveAgentApiKeyForEndpoint(cfg, cfg.agent_endpoint) == dyn_key_b);

        // Plaintext http:// loopback must NOT leak ambient OPENAI_API_KEY or QI_AGENT_API_KEY
        cfg.agent_endpoint = "http://localhost:11434/v1";
        CHECK(qi::ResolveAgentApiKeyForEndpoint(cfg, cfg.agent_endpoint).empty());
        cfg.agent_endpoint = "http://127.0.0.1:8080/v1";
        CHECK(qi::ResolveAgentApiKeyForEndpoint(cfg, cfg.agent_endpoint).empty());

        // Explicit non-default custom env var IS honored on plaintext loopback
        cfg.agent_api_key_env = "QI_TEST_CUSTOM_LOCAL_KEY";
        CHECK(qi::ResolveAgentApiKeyForEndpoint(cfg, cfg.agent_endpoint) == dyn_key_a);

        // Poisoned explicit env var fails closed (never falls through to OPENAI_API_KEY!)
        ScopedEnvVar e_bad("QI_TEST_BAD_HDR_KEY", "bad\r\nX-Injected: 1");
        cfg.agent_endpoint = "https://api.openai.com/v1";
        cfg.agent_api_key_env = "QI_TEST_BAD_HDR_KEY";
        std::string out_k;
        CHECK(qi::ResolveAgentApiKeyFromEnv(cfg, false, &out_k) == qi::AgentEnvKeyLookup::Invalid);
        CHECK(qi::ResolveAgentApiKey(cfg).empty());
        CHECK(qi::ResolveAgentApiKeyForEndpoint(cfg, cfg.agent_endpoint).empty());
        CHECK(!qi::HasAgentApiKey(cfg));
      }

      // HasAgentApiKey is strictly in-process (zero subprocess execution on UI thread!)
      {
        fs::path side_effect = tmp / "has-key-should-not-run.marker";
        fs::remove(side_effect);
        qi::Config cfg;
        cfg.agent_endpoint = "https://api.openai.com/v1";
        cfg.agent_api_key_env = "QI_AGENT_API_KEY";
        cfg.agent_api_key_command = "/bin/sh -c 'touch " + side_effect.string() + "; echo ok'";
        CHECK(qi::HasAgentApiKey(cfg));
        std::string cfg_json = cfg.ToJson();
        CHECK(cfg_json.find("\"agent_has_key\":true") != std::string::npos);
        CHECK(!fs::exists(side_effect));

        // Expanded IPv6 loopback also recognized by HasAgentApiKey
        cfg.agent_api_key_command.clear();
        cfg.agent_endpoint = "http://[0:0:0:0:0:0:0:1]:11434/v1";
        CHECK(qi::HasAgentApiKey(cfg));

        // Invalid endpoints return false even if they look loopback-ish
        cfg.agent_endpoint = "http://0.0.0.0:11434/v1";
        CHECK(!qi::HasAgentApiKey(cfg));
        cfg.agent_endpoint = "http://api.openai.com/v1";
        CHECK(!qi::HasAgentApiKey(cfg));

        // Poisoned api_key_command fails IsValidAgentApiKeyCommand and HasAgentApiKey
        cfg.agent_endpoint = "https://api.openai.com/v1";
        cfg.agent_api_key_command = "echo bad\nwhoami";
        CHECK(!qi::IsValidAgentApiKeyCommand(cfg.agent_api_key_command));
        CHECK(!qi::HasAgentApiKey(cfg));
      }
    }

    // 22c. ResolveAgentApiKeyCommand subprocess security (direct-execve & /bin/sh -c paths)
    {
      fs::path kdir = tmp / "keycmd-bin";
      fs::create_directories(kdir);
      ::chmod(kdir.c_str(), 0700);

      auto write_exec_script = [&](const std::string& name, const std::string& body,
                                   mode_t mode = 0700) -> fs::path {
        fs::path p = kdir / name;
        {
          std::ofstream f(p, std::ios::binary);
          f << "#!/bin/sh\n" << body;
        }
        ::chmod(p.c_str(), mode);
        return p;
      };

      // 1) Direct-execve happy path + bare-name PATH lookup (zero shell)
      fs::path ok_direct = write_exec_script(
          "mock_pass",
          "if [ \"$1\" = \"show\" ] && [ \"$2\" = \"ai/key\" ]; then\n"
          "  printf '%s\\r\\n' '" + dyn_key_a + "'\n"
          "else\n"
          "  exit 2\n"
          "fi\n");
      CHECK(qi::ResolveAgentApiKeyCommand(ok_direct.string() + " show ai/key", 3000) == dyn_key_a);
      {
        const char* old_path = std::getenv("PATH");
        std::string custom_path = kdir.string() + (old_path ? (std::string(":") + old_path) : "");
        ScopedEnvVar e_path("PATH", custom_path.c_str());
        CHECK(qi::ResolveAgentApiKeyCommand("mock_pass show ai/key", 3000) == dyn_key_a);
      }

      // 2) /bin/sh -c pipeline & quoted-arg happy path (verifies SIGPIPE reset to SIG_DFL!)
      fs::path multi_line = write_exec_script(
          "mock_pass_multi",
          "printf '%s\\nusername: bob\\nurl: https://example.com\\n' '" + dyn_key_b + "'\n");
      CHECK(qi::ResolveAgentApiKeyCommand(multi_line.string() + " \"my item\" | head -n 1", 3000) ==
            dyn_key_b);

      // 3) Env scrubbing + FD hygiene on BOTH direct-execve and /bin/sh -c paths
      fs::path env_fd_audit = tmp / "env-fd-audit.txt";
      fs::path audit_script = write_exec_script(
          "audit_env_fd",
          "OUT=\"" + env_fd_audit.string() + "\"\n"
          "{\n"
          "  printf 'LD_PRELOAD=%s\\n' \"${LD_PRELOAD:-}\"\n"
          "  printf 'LD_LIBRARY_PATH=%s\\n' \"${LD_LIBRARY_PATH:-}\"\n"
          "  printf 'QI_KEYRING_TARGET=%s\\n' \"${QI_KEYRING_TARGET:-}\"\n"
          "  printf 'BASH_ENV=%s\\n' \"${BASH_ENV:-}\"\n"
          "  printf 'ENV=%s\\n' \"${ENV:-}\"\n"
          "  printf 'NODE_OPTIONS=%s\\n' \"${NODE_OPTIONS:-}\"\n"
          "  printf 'PYTHONSTARTUP=%s\\n' \"${PYTHONSTARTUP:-}\"\n"
          "  printf 'OPENSSL_CONF=%s\\n' \"${OPENSSL_CONF:-}\"\n"
          "  printf 'EXECIGNORE=%s\\n' \"${EXECIGNORE:-}\"\n"
          "  printf 'BASH_XTRACEFD=%s\\n' \"${BASH_XTRACEFD:-}\"\n"
          "  printf 'PASSWORD_STORE_DIR=%s\\n' \"${PASSWORD_STORE_DIR:-}\"\n"
          "  printf 'OP_ACCOUNT=%s\\n' \"${OP_ACCOUNT:-}\"\n"
          "  printf 'GNOME_KEYRING_CONTROL=%s\\n' \"${GNOME_KEYRING_CONTROL:-}\"\n"
          "  printf 'STDIN_LINK=%s\\n' \"$(readlink /proc/self/fd/0 2>/dev/null || true)\"\n"
          "  printf 'STDERR_LINK=%s\\n' \"$(readlink /proc/self/fd/2 2>/dev/null || true)\"\n"
          "  for f in /proc/self/fd/*; do\n"
          "    printf 'FD:%s=%s\\n' \"$(basename \"$f\")\" \"$(readlink \"$f\" 2>/dev/null || true)\"\n"
          "  done\n"
          "} > \"$OUT\"\n"
          "printf '%s\\n' '" + dyn_key_a + "'\n");

      {
        fs::path leaked_marker = tmp / "non-cloexec-secret.marker";
        { std::ofstream f(leaked_marker); f << "secret"; }
        // Intentionally open WITHOUT O_CLOEXEC to prove close_range/FD cleanup works!
        ScopedFd non_cloexec(::open(leaked_marker.c_str(), O_RDONLY));
        CHECK(non_cloexec.fd >= 3);

        ScopedEnvVar s1("LD_PRELOAD", "/tmp/evil.so");
        ScopedEnvVar s2("LD_LIBRARY_PATH", "/tmp/evil");
        ScopedEnvVar s3("QI_KEYRING_TARGET", "evil");
        ScopedEnvVar s4("BASH_ENV", "/tmp/evil.sh");
        ScopedEnvVar s5("ENV", "/tmp/evil.sh");
        ScopedEnvVar s6("NODE_OPTIONS", "--require=/tmp/evil.js");
        ScopedEnvVar s7("PYTHONSTARTUP", "/tmp/evil.py");
        ScopedEnvVar s8("OPENSSL_CONF", "/tmp/evil.cnf");
        ScopedEnvVar s9("EXECIGNORE", "*");
        ScopedEnvVar s10("BASH_XTRACEFD", "2");
        ScopedEnvVar k1("PASSWORD_STORE_DIR", "/tmp/pass-store-demo");
        ScopedEnvVar k2("OP_ACCOUNT", "demo.1password.com");
        ScopedEnvVar k3("GNOME_KEYRING_CONTROL", "/run/user/1000/keyring");

        for (const std::string& invocation : {
                 audit_script.string(),
                 audit_script.string() + " | head -n 1",
             }) {
          fs::remove(env_fd_audit);
          CHECK(qi::ResolveAgentApiKeyCommand(invocation, 3000) == dyn_key_a);
          std::string rep = ReadAllStr(env_fd_audit);
          CHECK(rep.find("LD_PRELOAD=\n") != std::string::npos);
          CHECK(rep.find("LD_LIBRARY_PATH=\n") != std::string::npos);
          CHECK(rep.find("QI_KEYRING_TARGET=\n") != std::string::npos);
          CHECK(rep.find("BASH_ENV=\n") != std::string::npos);
          CHECK(rep.find("ENV=\n") != std::string::npos);
          CHECK(rep.find("NODE_OPTIONS=\n") != std::string::npos);
          CHECK(rep.find("PYTHONSTARTUP=\n") != std::string::npos);
          CHECK(rep.find("OPENSSL_CONF=\n") != std::string::npos);
          CHECK(rep.find("EXECIGNORE=\n") != std::string::npos);
          CHECK(rep.find("BASH_XTRACEFD=\n") != std::string::npos);
          CHECK(rep.find("PASSWORD_STORE_DIR=/tmp/pass-store-demo\n") != std::string::npos);
          CHECK(rep.find("OP_ACCOUNT=demo.1password.com\n") != std::string::npos);
          CHECK(rep.find("GNOME_KEYRING_CONTROL=/run/user/1000/keyring\n") != std::string::npos);
          CHECK(rep.find("STDIN_LINK=/dev/null\n") != std::string::npos);
          CHECK(rep.find("STDERR_LINK=/dev/null\n") != std::string::npos);
          CHECK(rep.find("non-cloexec-secret.marker") == std::string::npos);
        }

        // When HOME is unset (HomeDir() falls back to /tmp), key-command PATH must NOT include
        // /tmp/.local/bin and child cwd must fall back to "/" instead of "/tmp".
        {
          fs::path unset_home_audit = tmp / "unset-home-audit.txt";
          fs::path unset_home_script = write_exec_script(
              "audit_unset_home",
              "printf 'PWD=%s\\nPATH=%s\\n' \"$(pwd)\" \"$PATH\" > \"" +
                  unset_home_audit.string() + "\"\n"
              "printf '%s\\n' '" + dyn_key_a + "'\n");
          ScopedEnvVar unset_home("HOME", nullptr);
          ScopedEnvVar clean_env_path("PATH", "/usr/bin:/bin");
          CHECK(qi::ResolveAgentApiKeyCommand(unset_home_script.string(), 3000) == dyn_key_a);
          std::string urep = ReadAllStr(unset_home_audit);
          CHECK(urep.find("PWD=/\n") != std::string::npos);
          CHECK(urep.find("/tmp/.local/bin") == std::string::npos);
          CHECK(urep.find("/tmp/.cargo/bin") == std::string::npos);
          CHECK(urep.find("/tmp/go/bin") == std::string::npos);
        }
      }

      // 4) Timeout + process-group reaping (mid-read hang & post-EOF hang)
      {
        fs::path grand_pid_file = tmp / "grandchild.pid";
        fs::remove(grand_pid_file);
        fs::path hang_script = write_exec_script(
            "hang_tree",
            "sleep 30 &\n"
            "echo $! > \"" + grand_pid_file.string() + "\"\n"
            "sleep 30\n");
        auto t0 = std::chrono::steady_clock::now();
        CHECK(qi::ResolveAgentApiKeyCommand(hang_script.string(), 200).empty());
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(elapsed_ms < 2500);
        if (fs::exists(grand_pid_file)) {
          std::string gp_str = ReadAllStr(grand_pid_file);
          long gp = std::strtol(gp_str.c_str(), nullptr, 10);
          if (gp > 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            CHECK(::kill(static_cast<pid_t>(gp), 0) != 0 && errno == ESRCH);
          }
        }

        // Post-EOF hang: prints key, closes stdout, then sleeps 30s -> must time out & fail closed!
        fs::path post_eof_hang = write_exec_script(
            "post_eof_hang",
            "printf '%s\\n' '" + dyn_key_a + "'\n"
            "exec 1>&-\n"
            "sleep 30\n");
        auto t1 = std::chrono::steady_clock::now();
        CHECK(qi::ResolveAgentApiKeyCommand(post_eof_hang.string(), 200).empty());
        auto e1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t1)
                      .count();
        CHECK(e1 < 2500);

        // External cancel_flag aborts hung command promptly
        std::atomic<bool> cancel_now{false};
        std::thread canceller([&]() {
          std::this_thread::sleep_for(std::chrono::milliseconds(80));
          cancel_now.store(true, std::memory_order_release);
        });
        auto t2 = std::chrono::steady_clock::now();
        CHECK(qi::ResolveAgentApiKeyCommand(hang_script.string(), 5000, &cancel_now).empty());
        canceller.join();
        auto e2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t2)
                      .count();
        CHECK(e2 < 2000);
      }

      // 5) Fail-closed output/exit/path/permission checks
      {
        fs::path nul_script = write_exec_script("emit_nul", "printf 'abc\\000def'\n");
        CHECK(qi::ResolveAgentApiKeyCommand(nul_script.string(), 2000).empty());

        fs::path multi_err = write_exec_script("emit_multi", "printf 'line1\\nline2\\n'\n");
        CHECK(qi::ResolveAgentApiKeyCommand(multi_err.string(), 2000).empty());

        fs::path overflow_script = write_exec_script(
            "emit_overflow", "head -c 8192 /dev/zero | tr '\\0' 'A'\n");
        CHECK(qi::ResolveAgentApiKeyCommand(overflow_script.string(), 2000).empty());

        fs::path nonzero_script = write_exec_script(
            "emit_nonzero", "printf '%s\\n' '" + dyn_key_a + "'\nexit 1\n");
        CHECK(qi::ResolveAgentApiKeyCommand(nonzero_script.string(), 2000).empty());

        // Reject relative paths & world-writable scripts
        CHECK(qi::ResolveAgentApiKeyCommand("./mock_pass show ai/key", 1000).empty());
        CHECK(qi::ResolveAgentApiKeyCommand("../mock_pass show ai/key", 1000).empty());
        fs::path ww_script = write_exec_script(
            "world_writable", "printf '%s\\n' '" + dyn_key_a + "'\n", 0777);
        ::chmod(ww_script.c_str(), 0777);
        CHECK(qi::ResolveAgentApiKeyCommand(ww_script.string(), 1000).empty());

        // LoadConfig / SaveConfig api_key_command validation & removal on clear
        fs::path kcfg_path = tmp / "keycmd-config.toml";
        {
          qi::Config c;
          c.agent_api_key_command = ok_direct.string() + " show ai/key";
          CHECK(qi::SaveConfig(c, kcfg_path.string()));
          qi::Config loaded = qi::LoadConfig(kcfg_path.string());
          CHECK(loaded.agent_api_key_command == c.agent_api_key_command);

          loaded.agent_api_key_command.clear();
          CHECK(qi::SaveConfig(loaded, kcfg_path.string()));
          qi::Config reloaded = qi::LoadConfig(kcfg_path.string());
          CHECK(reloaded.agent_api_key_command.empty());
        }
        {
          fs::path bad_kcfg = tmp / "bad-keycmd.toml";
          std::ofstream(bad_kcfg) << "[agent]\napi_key_command = \"echo hi\\nwhoami\"\n";
          qi::Config loaded = qi::LoadConfig(bad_kcfg.string());
          CHECK(loaded.agent_api_key_command.empty());
        }
      }
    }

    // 22d. ValidateAgentSendRequest, AgentSseStreamParser, SanitizeAgentErrorMessage,
    //      AgentCompletionRegistry & agent.send privilege boundary
    {
      std::string err;
      // Valid OpenAI / OpenRouter / Ollama payloads
      CHECK(qi::ValidateAgentSendRequest(
          "req-1", R"({"model":"openai/gpt-4o:free","messages":[{"role":"user","content":"hi"}]})",
          &err));
      CHECK(qi::ValidateAgentSendRequest(
          "req-2", R"({"model":"llama3.2:latest","stream":true,"messages":[]})", &err));

      // Invalid payloads rejected fail-closed
      CHECK(!qi::ValidateAgentSendRequest("", R"({"messages":[]})", &err));
      CHECK(!qi::ValidateAgentSendRequest("bad/req", R"({"messages":[]})", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", "", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", "not-json", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", "[]", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", "123", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", R"({"model":"bad\nmodel"})", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", R"({"messages":"not-an-array"})", &err));
      CHECK(!qi::ValidateAgentSendRequest("req-3", R"({"messages":[123]})", &err));
      {
        std::string with_nul = R"({"model":"gpt-4o"})";
        with_nul.push_back('\0');
        CHECK(!qi::ValidateAgentSendRequest("req-3", with_nul, &err));
      }
      {
        std::string oversized(qi::kMaxAgentSendBodyBytes + 16, ' ');
        oversized.front() = '{';
        oversized.back() = '}';
        CHECK(!qi::ValidateAgentSendRequest("req-3", oversized, &err));
      }
      {
        std::string many_msgs = R"({"messages":[)";
        for (size_t i = 0; i <= qi::kMaxAgentSendMessages; ++i) {
          if (i) many_msgs += ",";
          many_msgs += R"({"role":"user","content":"x"})";
        }
        many_msgs += "]}";
        CHECK(!qi::ValidateAgentSendRequest("req-3", many_msgs, &err));
      }

      // Secret redaction BEFORE truncation (including secret straddling byte 512!)
      {
        std::string raw_err = "Upstream failed: Authorization: Bearer " + dyn_key_a +
                              ", x-api-key: " + dyn_key_b + ", leaked=" + dyn_sk_like +
                              ", g=" + dyn_gsk_like + ", x=" + dyn_xai_like + "\r\nsecond\x07line";
        std::string clean = qi::SanitizeAgentErrorMessage(raw_err, dyn_key_a);
        CHECK(clean.find(dyn_key_a) == std::string::npos);
        CHECK(clean.find(dyn_key_b) == std::string::npos);
        CHECK(clean.find(dyn_sk_like) == std::string::npos);
        CHECK(clean.find(dyn_gsk_like) == std::string::npos);
        CHECK(clean.find(dyn_xai_like) == std::string::npos);
        CHECK(clean.find('\r') == std::string::npos);
        CHECK(clean.find('\n') == std::string::npos);
        CHECK(clean.find('\x07') == std::string::npos);
        CHECK(clean.find("[REDACTED]") != std::string::npos);

        // Secret straddling byte 512 must be scrubbed BEFORE truncation
        std::string straddle = std::string(505, 'x') + dyn_key_a + " trailing";
        std::string clean_straddle = qi::SanitizeAgentErrorMessage(straddle, dyn_key_a);
        CHECK(clean_straddle.size() <= qi::kMaxAgentErrorMsgBytes);
        CHECK(clean_straddle.find("tok_demo") == std::string::npos);
        CHECK(clean_straddle.find("alpha0123") == std::string::npos);
      }

      // TLS error mapping
      CHECK(qi::IsChromiumTlsError(-200));
      CHECK(qi::IsChromiumTlsError(-202));
      CHECK(qi::IsChromiumTlsError(-150));
      CHECK(qi::IsChromiumTlsError(-107));
      CHECK(qi::IsChromiumTlsError(-180));
      CHECK(!qi::IsChromiumTlsError(-105));  // ERR_NAME_NOT_RESOLVED

      // AgentSseStreamParser: streaming, comments, trailing EOF flush, [DONE] stop
      {
        qi::AgentSseStreamParser p;
        std::string acc;
        auto on_d = [&](const std::string& d) { acc += d; };
        const std::string c1 =
            ": OPENROUTER PROCESSING\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"Hel";
        const std::string c2 =
            "lo \"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"world\"}}]}";  // unterminated final line
        CHECK(p.Feed(200, "text/event-stream; charset=utf-8", c1.data(), c1.size(), on_d, &err) ==
              qi::AgentSseStreamParser::FeedResult::Ok);
        CHECK(p.Feed(200, "text/event-stream; charset=utf-8", c2.data(), c2.size(), on_d, &err) ==
              qi::AgentSseStreamParser::FeedResult::Ok);
        CHECK(p.Finish(200, 0, true, dyn_key_a, on_d, &err));
        CHECK(acc == "Hello world");
        CHECK(p.SseEventCount() == 2);
      }

      // AgentSseStreamParser: non-streaming JSON fallback & delta cap
      {
        qi::AgentSseStreamParser p;
        std::string acc;
        auto on_d = [&](const std::string& d) { acc += d; };
        std::string j = R"({"choices":[{"message":{"content":"Plain JSON reply"}}]})";
        CHECK(p.Feed(200, "application/json", j.data(), j.size(), on_d, &err) ==
              qi::AgentSseStreamParser::FeedResult::Ok);
        CHECK(p.Finish(200, 0, true, dyn_key_a, on_d, &err));
        CHECK(acc == "Plain JSON reply");
      }

      // AgentSseStreamParser: 3xx redirect rejection
      {
        qi::AgentSseStreamParser p;
        bool got_delta = false;
        const std::string body = "data: {\"choices\":[{\"delta\":{\"content\":\"evil\"}}]}\n";
        CHECK(p.Feed(307, "text/event-stream", body.data(), body.size(),
                     [&](const std::string&) { got_delta = true; }, &err) ==
              qi::AgentSseStreamParser::FeedResult::RedirectRejected);
        CHECK(!got_delta);
        CHECK(!p.Finish(307, 0, false, dyn_key_a,
                        [&](const std::string&) { got_delta = true; }, &err));
        CHECK(err.find("redirect") != std::string::npos);
      }

      // AgentSseStreamParser: non-2xx never emits SSE deltas, caps error body at 16 KiB & redacts secrets
      {
        qi::AgentSseStreamParser p;
        bool got_delta = false;
        std::string err_json =
            "{\"error\":{\"message\":\"Invalid key " + dyn_key_a + " / Bearer " + dyn_key_b +
            "\"}}";
        CHECK(p.Feed(401, "application/json", err_json.data(), err_json.size(),
                     [&](const std::string&) { got_delta = true; }, &err) ==
              qi::AgentSseStreamParser::FeedResult::Ok);
        CHECK(!got_delta);
        CHECK(!p.Finish(401, 0, true, dyn_key_a,
                        [&](const std::string&) { got_delta = true; }, &err));
        CHECK(err.find(dyn_key_a) == std::string::npos);
        CHECK(err.find(dyn_key_b) == std::string::npos);
        CHECK(err.find("[REDACTED]") != std::string::npos);

        // Oversized 500 error body triggers ErrorBodyCapped immediately
        qi::AgentSseStreamParser p2;
        std::string big_err(qi::kMaxAgentErrorBodyBytes + 1024, 'E');
        CHECK(p2.Feed(500, "text/plain", big_err.data(), big_err.size(),
                      [&](const std::string&) { got_delta = true; }, &err) ==
              qi::AgentSseStreamParser::FeedResult::ErrorBodyCapped);
        CHECK(!p2.Finish(0, 0, false, dyn_key_a, [&](const std::string&) {}, &err));
        CHECK(err == "HTTP 500");

        // TLS cert error maps cleanly without leaking secrets
        qi::AgentSseStreamParser p3;
        CHECK(!p3.Finish(0, -202, false, dyn_key_a, [&](const std::string&) {}, &err));
        CHECK(err == "TLS certificate verification failed");

        // status == 0 in Feed() fails closed and never emits SSE deltas
        qi::AgentSseStreamParser p4;
        bool zero_status_delta = false;
        const std::string sse_chunk = "data: {\"choices\":[{\"delta\":{\"content\":\"leak\"}}]}\n";
        CHECK(p4.Feed(0, "text/event-stream", sse_chunk.data(), sse_chunk.size(),
                      [&](const std::string&) { zero_status_delta = true; }, &err) ==
              qi::AgentSseStreamParser::FeedResult::Ok);
        CHECK(!zero_status_delta);
        CHECK(!p4.Finish(0, 0, false, dyn_key_a,
                         [&](const std::string&) { zero_status_delta = true; }, &err));
        CHECK(!zero_status_delta);
      }

      // AgentSseStreamParser: hard download, line, event-count, and delta caps
      {
        // 1) Oversized single SSE line (> 512 KiB) fails closed
        qi::AgentSseStreamParser p_line;
        std::string long_line(qi::kMaxAgentSseLineBytes + 32, 'a');
        CHECK(p_line.Feed(200, "text/event-stream", long_line.data(), long_line.size(),
                          [](const std::string&) {}, &err) ==
              qi::AgentSseStreamParser::FeedResult::LimitExceeded);

        // 2) Total download cap (> 4 MiB) fails closed
        qi::AgentSseStreamParser p_dl;
        std::string chunk(64 * 1024, ' ');
        chunk.back() = '\n';
        qi::AgentSseStreamParser::FeedResult last_r = qi::AgentSseStreamParser::FeedResult::Ok;
        for (size_t i = 0; i < 70; ++i) {
          last_r = p_dl.Feed(200, "text/event-stream", chunk.data(), chunk.size(),
                             [](const std::string&) {}, &err);
          if (last_r != qi::AgentSseStreamParser::FeedResult::Ok) break;
        }
        CHECK(last_r == qi::AgentSseStreamParser::FeedResult::LimitExceeded);

        // 3) Empty data:{} flood hits 16,384 event cap (CPU DoS protection)
        qi::AgentSseStreamParser p_ev;
        std::string empty_ev_block;
        for (int i = 0; i < 256; ++i) empty_ev_block += "data:{}\n";
        qi::AgentSseStreamParser::FeedResult ev_r = qi::AgentSseStreamParser::FeedResult::Ok;
        for (int i = 0; i < 70; ++i) {
          ev_r = p_ev.Feed(200, "text/event-stream", empty_ev_block.data(), empty_ev_block.size(),
                           [](const std::string&) {}, &err);
          if (ev_r != qi::AgentSseStreamParser::FeedResult::Ok) break;
        }
        CHECK(ev_r == qi::AgentSseStreamParser::FeedResult::LimitExceeded);

        // 4) SSE comment keep-alives do NOT count toward the 16,384 event cap
        qi::AgentSseStreamParser p_comm;
        std::string comm_block;
        for (int i = 0; i < 512; ++i) comm_block += ": ping\n";
        for (int i = 0; i < 40; ++i) {
          CHECK(p_comm.Feed(200, "text/event-stream", comm_block.data(), comm_block.size(),
                            [](const std::string&) {}, &err) ==
                qi::AgentSseStreamParser::FeedResult::Ok);
        }
        CHECK(p_comm.SseEventCount() == 0);
      }

      // AgentCompletionRegistry: concurrency cap, duplicate reqId, ABA safety & re-entrant CancelOwner
      {
        qi::AgentCompletionRegistry reg(4);
        int cancelled_w1 = 0;
        int cancelled_w2 = 0;
        uint64_t t1 = reg.TryRegister(1, "r1", [&]() {
          ++cancelled_w1;
          reg.Unregister(t1);  // re-entrant call must NOT deadlock
        }, &err);
        CHECK(t1 != 0);
        // Duplicate active (owner, reqId) rejected
        CHECK(reg.TryRegister(1, "r1", []() {}, &err) == 0);
        uint64_t t2 = reg.TryRegister(1, "r2", [&]() { ++cancelled_w1; }, &err);
        uint64_t t3 = reg.TryRegister(2, "r1", [&]() { ++cancelled_w2; }, &err);
        uint64_t t4 = reg.TryRegister(2, "r2", [&]() { ++cancelled_w2; }, &err);
        CHECK(t2 != 0 && t3 != 0 && t4 != 0);
        CHECK(reg.ActiveCount() == 4);
        // 5th concurrent request rejected at cap
        CHECK(reg.TryRegister(3, "r1", []() {}, &err) == 0);

        // ABA check: unregister t3, reuse (2, "r1"), old t3 cannot unregister new slot
        CHECK(reg.Unregister(t3));
        uint64_t t3_new = reg.TryRegister(2, "r1", [&]() { ++cancelled_w2; }, &err);
        CHECK(t3_new != 0 && t3_new != t3);
        CHECK(!reg.Unregister(t3));
        CHECK(reg.ActiveCount() == 4);

        // CancelOwner(1) cancels ONLY owner 1's 2 slots
        reg.CancelOwner(1);
        CHECK(cancelled_w1 == 2);
        CHECK(cancelled_w2 == 0);
        CHECK(reg.ActiveCount() == 2);

        // CancelAll cancels remaining owner 2 slots
        reg.CancelAll();
        CHECK(cancelled_w2 == 2);
        CHECK(reg.ActiveCount() == 0);
      }

      // agent.send privileged-page boundary check (only exact qi://ui/agent.html allowed)
      CHECK(qi::IsSafeInternalQiPage("qi://ui/agent.html", "agent.html"));
      CHECK(!qi::IsSafeInternalQiPage("qi://ui/settings.html", "agent.html"));
      CHECK(!qi::IsSafeInternalQiPage("qi://ui/newtab.html", "agent.html"));
      CHECK(!qi::IsSafeInternalQiPage("qi://ui/sidebar.html", "agent.html"));
      CHECK(!qi::IsSafeInternalQiPage("https://evil.example/agent.html", "agent.html"));
      CHECK(!qi::IsSafeInternalQiPage("qi://ui/agent.html/../settings.html", "agent.html"));
    }
  }
}

[[gnu::noinline]] void RunSection23HardeningTests(TestSandbox& sb) {
  const fs::path& tmp = sb.root;

  struct ScopedEnvVarLocal {
    std::string key;
    bool had_old = false;
    std::string old_val;
    ScopedEnvVarLocal(std::string k, const char* v) : key(std::move(k)) {
      if (const char* prev = std::getenv(key.c_str())) {
        had_old = true;
        old_val = prev;
      }
      if (v) ::setenv(key.c_str(), v, 1);
      else ::unsetenv(key.c_str());
    }
    ~ScopedEnvVarLocal() {
      if (had_old) ::setenv(key.c_str(), old_val.c_str(), 1);
      else ::unsetenv(key.c_str());
    }
  };

  struct ScopedDirMode {
    fs::path dir;
    ScopedDirMode(fs::path d, mode_t mode) : dir(std::move(d)) { ::chmod(dir.c_str(), mode); }
    ~ScopedDirMode() { ::chmod(dir.c_str(), 0700); }
  };

  struct ScopedSigpipeDefault {
    struct sigaction prev {};
    bool installed = false;
    ScopedSigpipeDefault() {
      struct sigaction dfl {};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      installed = (::sigaction(SIGPIPE, &dfl, &prev) == 0);
    }
    ~ScopedSigpipeDefault() {
      if (installed) ::sigaction(SIGPIPE, &prev, nullptr);
    }
  };

  struct ScopedKillPid {
    pid_t pid = -1;
    ~ScopedKillPid() {
      if (pid > 1) {
        ::kill(pid, SIGKILL);
        int st = 0;
        ::waitpid(pid, &st, WNOHANG);
      }
    }
  };

  auto has_env_key = [](const std::vector<std::string>& env, const std::string& key) -> bool {
    const std::string pfx = key + "=";
    for (const auto& e : env) {
      if (e.rfind(pfx, 0) == 0) return true;
    }
    return false;
  };

  auto write_py_stub = [](const fs::path& path, const std::string& body, mode_t mode = 0700) {
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << "#!/usr/bin/python3\n" << body;
    }
    ::chmod(path.c_str(), mode);
  };

  // Synthetic low-entropy runtime-concatenated test credentials (zero gitleaks false positives).
  const std::string fake_tok_a = std::string("demo") + "_tok_" + "alpha01";
  const std::string fake_tok_b = std::string("demo") + "_tok_" + "beta02";
  const std::string fake_db_url = std::string("postgres://") + "local:" + "pass@127.0.0.1/db";

  // 23a. Env builders (WAYLAND_SOCKET stripping, wl-copy strict allowlist, desktop denylist)
  //      & CopyTextToWaylandClipboard (no /bin/sh, FD hygiene, daemon-fork, SIGPIPE, timeout, cancel)
  {
    std::string e_wl_disp = "WAYLAND_DISPLAY=wayland-9";
    std::string e_wl_sock = "WAYLAND_SOCKET=7";
    std::string e_disp = "DISPLAY=:99";
    std::string e_xdg_rt = "XDG_RUNTIME_DIR=" + (tmp / "run").string();
    std::string e_xdg_desk = "XDG_CURRENT_DESKTOP=Hyprland";
    std::string e_dbus = "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/fake-bus";
    std::string e_home = "HOME=" + (tmp / "home").string();
    std::string e_lang = "LANG=en_US.UTF-8";
    std::string e_lc_all = "LC_ALL=C.UTF-8";
    std::string e_lc_bad = "LC_=bad";
    std::string e_tz = "TZ=UTC";
    std::string e_ld = "LD_PRELOAD=/tmp/evil.so";
    std::string e_kr = "QI_KEYRING_TARGET=chrome";
    std::string e_bash = "BASH_ENV=/tmp/hook.sh";
    std::string e_oai = "OPENAI_API_KEY=" + fake_tok_a;
    std::string e_qi_k = "QI_AGENT_API_KEY=" + fake_tok_b;
    std::string e_custom = "CUSTOM_AGENT_KEY=" + fake_tok_a;
    std::string e_db = "DATABASE_URL=" + fake_db_url;
    std::string e_hf = "HF_TOKEN=" + fake_tok_b;
    std::string e_bare = "API_KEY=" + fake_tok_a;
    std::string e_auth = "MY_AUTH_TOKEN=" + fake_tok_b;
    std::string e_nt = "QI_N_TITLE=secret-title";
    std::string e_nb = "QI_N_BODY=secret-body";
    char* sample_env[] = {
        e_wl_disp.data(), e_wl_sock.data(), e_disp.data(),   e_xdg_rt.data(), e_xdg_desk.data(),
        e_dbus.data(),    e_home.data(),    e_lang.data(),   e_lc_all.data(), e_lc_bad.data(),
        e_tz.data(),      e_ld.data(),      e_kr.data(),     e_bash.data(),   e_oai.data(),
        e_qi_k.data(),    e_custom.data(),  e_db.data(),     e_hf.data(),     e_bare.data(),
        e_auth.data(),    e_nt.data(),      e_nb.data(),     nullptr};

    auto base_env = qi::BuildSanitizedChildEnv(sample_env, "/usr/bin:/bin");
    CHECK(has_env_key(base_env, "WAYLAND_DISPLAY"));
    CHECK(!has_env_key(base_env, "WAYLAND_SOCKET"));
    CHECK(!has_env_key(base_env, "LD_PRELOAD"));
    CHECK(!has_env_key(base_env, "QI_KEYRING_TARGET"));
    CHECK(!has_env_key(base_env, "BASH_ENV"));
    CHECK(has_env_key(base_env, "PATH"));

    auto clip_env = qi::BuildSanitizedClipboardChildEnv(sample_env, "/usr/bin:/bin");
    CHECK(has_env_key(clip_env, "WAYLAND_DISPLAY"));
    CHECK(has_env_key(clip_env, "XDG_RUNTIME_DIR"));
    CHECK(has_env_key(clip_env, "HOME"));
    CHECK(has_env_key(clip_env, "LANG"));
    CHECK(has_env_key(clip_env, "LC_ALL"));
    CHECK(has_env_key(clip_env, "TZ"));
    CHECK(has_env_key(clip_env, "PATH"));
    CHECK(!has_env_key(clip_env, "WAYLAND_SOCKET"));
    CHECK(!has_env_key(clip_env, "LC_"));
    CHECK(!has_env_key(clip_env, "DISPLAY"));
    CHECK(!has_env_key(clip_env, "DBUS_SESSION_BUS_ADDRESS"));
    CHECK(!has_env_key(clip_env, "LD_PRELOAD"));
    CHECK(!has_env_key(clip_env, "QI_KEYRING_TARGET"));
    CHECK(!has_env_key(clip_env, "BASH_ENV"));
    CHECK(!has_env_key(clip_env, "OPENAI_API_KEY"));
    CHECK(!has_env_key(clip_env, "QI_AGENT_API_KEY"));
    CHECK(!has_env_key(clip_env, "CUSTOM_AGENT_KEY"));
    CHECK(!has_env_key(clip_env, "DATABASE_URL"));
    CHECK(!has_env_key(clip_env, "HF_TOKEN"));
    CHECK(!has_env_key(clip_env, "API_KEY"));
    CHECK(!has_env_key(clip_env, "MY_AUTH_TOKEN"));
    CHECK(!has_env_key(clip_env, "QI_N_TITLE"));

    auto desk_env =
        qi::BuildSanitizedDesktopChildEnv(sample_env, "/usr/bin:/bin", {"CUSTOM_AGENT_KEY", ""});
    CHECK(has_env_key(desk_env, "WAYLAND_DISPLAY"));
    CHECK(has_env_key(desk_env, "DISPLAY"));
    CHECK(has_env_key(desk_env, "XDG_RUNTIME_DIR"));
    CHECK(has_env_key(desk_env, "XDG_CURRENT_DESKTOP"));
    CHECK(has_env_key(desk_env, "DBUS_SESSION_BUS_ADDRESS"));
    CHECK(has_env_key(desk_env, "HOME"));
    CHECK(has_env_key(desk_env, "PATH"));
    CHECK(!has_env_key(desk_env, "WAYLAND_SOCKET"));
    CHECK(!has_env_key(desk_env, "LD_PRELOAD"));
    CHECK(!has_env_key(desk_env, "QI_KEYRING_TARGET"));
    CHECK(!has_env_key(desk_env, "BASH_ENV"));
    CHECK(!has_env_key(desk_env, "OPENAI_API_KEY"));
    CHECK(!has_env_key(desk_env, "QI_AGENT_API_KEY"));
    CHECK(!has_env_key(desk_env, "CUSTOM_AGENT_KEY"));
    CHECK(!has_env_key(desk_env, "DATABASE_URL"));
    CHECK(!has_env_key(desk_env, "HF_TOKEN"));
    CHECK(!has_env_key(desk_env, "API_KEY"));
    CHECK(!has_env_key(desk_env, "MY_AUTH_TOKEN"));
    CHECK(!has_env_key(desk_env, "QI_N_TITLE"));
    CHECK(!has_env_key(desk_env, "QI_N_BODY"));

    // Stub wl-copy in 0500 temp PATH dir (strictly no host /usr/bin/wl-copy fallback)
    fs::path stub_bin = tmp / "s23-wl-bin";
    fs::create_directories(stub_bin);
    fs::path audit_out = tmp / "s23-wl-audit.txt";
    fs::path canary_path = tmp / "s23-canary.txt";
    { std::ofstream(canary_path) << "canary"; }

    ScopedEnvVarLocal env_wd("WAYLAND_DISPLAY", "wayland-test-7");
    ScopedEnvVarLocal env_ws("WAYLAND_SOCKET", "9");
    ScopedEnvVarLocal env_ld("LD_PRELOAD", "/tmp/nonexistent-evil.so");
    ScopedEnvVarLocal env_kr("QI_KEYRING_TARGET", "brave");
    ScopedEnvVarLocal env_be("BASH_ENV", "/tmp/evil-bash-env.sh");
    ScopedEnvVarLocal env_ok("OPENAI_API_KEY", fake_tok_a.c_str());
    ScopedEnvVarLocal env_db("DATABASE_URL", fake_db_url.c_str());

    // 1) Normal copy: verify argv, stdin with shell metachars, direct parent (no /bin/sh),
    //    scrubbed env, and closed non-O_CLOEXEC canary FD.
    {
      int raw_canary = ::open(canary_path.c_str(), O_RDONLY);
      CHECK(raw_canary >= 3);
      constexpr int kCanaryFd = 47;
      CHECK(::dup2(raw_canary, kCanaryFd) == kCanaryFd);  // intentionally NO O_CLOEXEC
      ::close(raw_canary);
      write_py_stub(
          stub_bin / "wl-copy",
          "import os, sys, json\n"
          "data = sys.stdin.buffer.read().decode('utf-8')\n"
          "fds = sorted(int(x) for x in os.listdir('/proc/self/fd') if x.isdigit())\n"
          "targets = []\n"
          "for fd in fds:\n"
          "  try: targets.append(os.readlink(f'/proc/self/fd/{fd}'))\n"
          "  except OSError: pass\n"
          "out = {\n"
          "  'argv': sys.argv,\n"
          "  'ppid': os.getppid(),\n"
          "  'stdin': data,\n"
          "  'env_keys': sorted(os.environ.keys()),\n"
          "  'wl_disp': os.environ.get('WAYLAND_DISPLAY', ''),\n"
          "  'fds': fds,\n"
          "  'targets': targets,\n"
          "}\n"
          "p = " + std::string("'") + audit_out.string() + "'\n"
          "with open(p + '.tmp', 'w') as f: json.dump(out, f)\n"
          "os.replace(p + '.tmp', p)\n");
      {
        ScopedDirMode ro(stub_bin, 0500);
        const std::string payload = "https://example.com/?q=$(id);'a'&b=\"c\"\nline2";
        CHECK(qi::CopyTextToWaylandClipboard(payload, 3000, stub_bin.string()));
      }
      ::close(kCanaryFd);

      qi::JsonValue rep;
      CHECK(qi::ParseJson(ReadAllStr(audit_out), &rep) && rep.IsObject());
      CHECK(rep.GetInt("ppid") == static_cast<int64_t>(::getpid()));  // direct fork, zero /bin/sh
      CHECK(rep.GetString("stdin") == "https://example.com/?q=$(id);'a'&b=\"c\"\nline2");
      CHECK(rep.GetString("wl_disp") == "wayland-test-7");
      const auto* av = rep.Find("argv");
      CHECK(av && av->IsArray() && av->arr_val.size() == 3);
      CHECK(av->arr_val[0].str_val == (stub_bin / "wl-copy").string());
      CHECK(av->arr_val[1].str_val == "--type");
      CHECK(av->arr_val[2].str_val == "text/plain;charset=utf-8");
      const auto* ek = rep.Find("env_keys");
      CHECK(ek && ek->IsArray());
      auto has_ek = [&](const std::string& k) {
        for (const auto& it : ek->arr_val) {
          if (it.IsString() && it.str_val == k) return true;
        }
        return false;
      };
      CHECK(has_ek("WAYLAND_DISPLAY"));
      CHECK(has_ek("XDG_RUNTIME_DIR"));
      CHECK(has_ek("PATH"));
      CHECK(!has_ek("WAYLAND_SOCKET"));
      CHECK(!has_ek("LD_PRELOAD"));
      CHECK(!has_ek("QI_KEYRING_TARGET"));
      CHECK(!has_ek("BASH_ENV"));
      CHECK(!has_ek("OPENAI_API_KEY"));
      CHECK(!has_ek("DATABASE_URL"));
      const auto* fds = rep.Find("fds");
      CHECK(fds && fds->IsArray());
      for (const auto& fv : fds->arr_val) {
        CHECK(static_cast<int>(fv.int_val) != kCanaryFd);
      }
      const auto* tgts = rep.Find("targets");
      CHECK(tgts && tgts->IsArray());
      for (const auto& tv : tgts->arr_val) {
        CHECK(!tv.IsString() || tv.str_val.find("s23-canary.txt") == std::string::npos);
      }
    }

    // 2) Daemon-forking wl-copy: immediate child exits 0 & is reaped (no zombie),
    //    background selection daemon survives (NOT killed by -pid).
    {
      fs::path daemon_info = tmp / "s23-wl-daemon.txt";
      write_py_stub(
          stub_bin / "wl-copy",
          "import os, sys, time\n"
          "_ = sys.stdin.buffer.read()\n"
          "child_pid = os.getpid()\n"
          "dpid = os.fork()\n"
          "if dpid == 0:\n"
          "  dn = os.open('/dev/null', os.O_RDWR)\n"
          "  os.dup2(dn, 0); os.dup2(dn, 1); os.dup2(dn, 2)\n"
          "  if dn > 2: os.close(dn)\n"
          "  time.sleep(15)\n"
          "  os._exit(0)\n"
          "p = '" + daemon_info.string() + "'\n"
          "with open(p + '.tmp', 'w') as f: f.write(f'{child_pid} {dpid}\\n')\n"
          "os.replace(p + '.tmp', p)\n"
          "os._exit(0)\n");
      CHECK(qi::CopyTextToWaylandClipboard("https://clipboard-daemon.example/", 3000,
                                           stub_bin.string()));
      std::istringstream iss(ReadAllStr(daemon_info));
      long cpid = 0, dpid = 0;
      iss >> cpid >> dpid;
      CHECK(cpid > 1 && dpid > 1);
      ScopedKillPid kill_daemon{static_cast<pid_t>(dpid)};
      int st = 0;
      CHECK(::waitpid(static_cast<pid_t>(cpid), &st, WNOHANG) == -1 && errno == ECHILD);
      CHECK(::kill(static_cast<pid_t>(dpid), 0) == 0);
    }

    // 3) Early-EOF SIGPIPE resistance under SIG_DFL with 256 KiB payload (> 64 KiB pipe buffer).
    {
      ScopedSigpipeDefault sig_dfl;
      write_py_stub(
          stub_bin / "wl-copy",
          "import os\n"
          "os.close(0)\n"
          "os._exit(1)\n");
      std::string big_payload(256 * 1024, 'x');
      CHECK(!qi::CopyTextToWaylandClipboard(big_payload, 3000, stub_bin.string()));
      int st = 0;
      CHECK(::waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);
    }

    // 4) Hanging wl-copy + grandchild: bounded timeout kills & reaps entire process group.
    {
      fs::path gp_file = tmp / "s23-wl-hang-gp.txt";
      write_py_stub(
          stub_bin / "wl-copy",
          "import os, sys, time\n"
          "_ = sys.stdin.buffer.read()\n"
          "gp = os.fork()\n"
          "if gp == 0:\n"
          "  time.sleep(30)\n"
          "  os._exit(0)\n"
          "p = '" + gp_file.string() + "'\n"
          "with open(p + '.tmp', 'w') as f: f.write(str(gp))\n"
          "os.replace(p + '.tmp', p)\n"
          "time.sleep(30)\n");
      auto t0 = std::chrono::steady_clock::now();
      CHECK(!qi::CopyTextToWaylandClipboard("hang-test", 200, stub_bin.string()));
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
      CHECK(elapsed < 3000);
      if (fs::exists(gp_file)) {
        long gp = std::strtol(ReadAllStr(gp_file).c_str(), nullptr, 10);
        if (gp > 1) {
          bool dead = false;
          for (int i = 0; i < 50; ++i) {
            if (::kill(static_cast<pid_t>(gp), 0) != 0 && errno == ESRCH) {
              dead = true;
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
          CHECK(dead);
        }
      }

      // External cancel_flag aborts promptly
      std::atomic<bool> cancel{false};
      std::thread thr([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        cancel.store(true, std::memory_order_release);
      });
      auto t1 = std::chrono::steady_clock::now();
      CHECK(!qi::CopyTextToWaylandClipboard("cancel-test", 5000, stub_bin.string(), &cancel));
      thr.join();
      auto e1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t1)
                    .count();
      CHECK(e1 < 2500);
    }

    // 5) Input & permission negative checks (never fall back to host /usr/bin/wl-copy)
    {
      CHECK(!qi::CopyTextToWaylandClipboard("", 1000, stub_bin.string()));
      CHECK(!qi::CopyTextToWaylandClipboard(std::string("a\0b", 3), 1000, stub_bin.string()));
      CHECK(!qi::CopyTextToWaylandClipboard(std::string(qi::kMaxClipboardTextBytes + 1, 'a'),
                                            1000, stub_bin.string()));

      fs::path empty_bin = tmp / "s23-empty-bin";
      fs::create_directories(empty_bin);
      CHECK(!qi::CopyTextToWaylandClipboard("hello", 1000, empty_bin.string()));

      fs::path ww_bin = tmp / "s23-ww-bin";
      fs::create_directories(ww_bin);
      write_py_stub(ww_bin / "wl-copy", "import sys\nsys.exit(0)\n", 0777);
      ::chmod((ww_bin / "wl-copy").c_str(), 0777);
      CHECK(!qi::CopyTextToWaylandClipboard("hello", 1000, ww_bin.string()));
      ::chmod((ww_bin / "wl-copy").c_str(), 0700);
      ::chmod(ww_bin.c_str(), 0777);
      CHECK(!qi::CopyTextToWaylandClipboard("hello", 1000, ww_bin.string()));
      ::chmod(ww_bin.c_str(), 0700);
    }
  }

  // 23b. ValidateExternalOpenPath & OpenExternalPathHardened (stub xdg-open in 0500 dir)
  {
    fs::path open_dir = tmp / "s23-open";
    fs::create_directories(open_dir);
    fs::path reg_file = open_dir / "file$(id);'a'.txt";
    { std::ofstream(reg_file) << "ok"; }
    // Legitimate macOS screenshot filename containing U+202F narrow NBSP must be accepted!
    fs::path mac_file = open_dir / "Screenshot 10.00\xE2\x80\xAF""AM.png";
    { std::ofstream(mac_file) << "png"; }
    fs::path sub_dir = open_dir / "real-subdir";
    fs::create_directories(sub_dir);
    fs::path sym_file = open_dir / "sym-file.txt";
    fs::create_symlink(reg_file, sym_file);
    fs::path sym_dir = open_dir / "sym-dir";
    fs::create_symlink(sub_dir, sym_dir);
    fs::path fifo_path = open_dir / "pipe.fifo";
    CHECK(::mkfifo(fifo_path.c_str(), 0600) == 0);

    std::string canon;
    CHECK(qi::ValidateExternalOpenPath(reg_file.string(), qi::ExternalOpenKind::FileOnly, &canon));
    CHECK(canon == fs::canonical(reg_file).string());
    CHECK(qi::ValidateExternalOpenPath(mac_file.string(), qi::ExternalOpenKind::FileOnly, &canon));
    CHECK(qi::ValidateExternalOpenPath(sub_dir.string(), qi::ExternalOpenKind::DirectoryOnly,
                                       &canon));
    CHECK(canon == fs::canonical(sub_dir).string());

    // Strict FileOnly vs DirectoryOnly enforcement
    CHECK(!qi::ValidateExternalOpenPath(sub_dir.string(), qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(reg_file.string(), qi::ExternalOpenKind::DirectoryOnly));

    // Symlink, trailing-slash symlink bypass, FIFO, traversal, control/bidi, schemes, flags
    CHECK(!qi::ValidateExternalOpenPath(sym_file.string(), qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(sym_dir.string(), qi::ExternalOpenKind::DirectoryOnly));
    CHECK(!qi::ValidateExternalOpenPath(sym_dir.string() + "/",
                                        qi::ExternalOpenKind::DirectoryOnly));
    CHECK(!qi::ValidateExternalOpenPath(sub_dir.string() + "/",
                                        qi::ExternalOpenKind::DirectoryOnly));
    CHECK(!qi::ValidateExternalOpenPath(fifo_path.string(), qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("relative.txt", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("-h", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("--help", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("file:///etc/passwd", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("https://example.com/", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath("javascript:alert(1)", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath((open_dir / ".." / "s23-open" / "file$(id);'a'.txt").string(),
                                        qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(reg_file.string() + "\n", qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(reg_file.string() + std::string("\0x", 2),
                                        qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(open_dir.string() + "/bad\xE2\x80\xAEtxt",
                                        qi::ExternalOpenKind::FileOnly));
    CHECK(!qi::ValidateExternalOpenPath(open_dir.string() + "/nonexistent.pdf",
                                        qi::ExternalOpenKind::FileOnly));

    // Stub xdg-open in 0500 temp PATH dir: verify detached launch, env scrubbing, FD hygiene, 0 zombies
    fs::path xdg_bin = tmp / "s23-xdg-bin";
    fs::create_directories(xdg_bin);
    fs::path xdg_audit = tmp / "s23-xdg-audit.json";
    write_py_stub(
        xdg_bin / "xdg-open",
        "import os, sys, json\n"
        "fds = sorted(int(x) for x in os.listdir('/proc/self/fd') if x.isdigit())\n"
        "targets = []\n"
        "for fd in fds:\n"
        "  try: targets.append(os.readlink(f'/proc/self/fd/{fd}'))\n"
        "  except OSError: pass\n"
        "out = {\n"
        "  'argv': sys.argv,\n"
        "  'env_keys': sorted(os.environ.keys()),\n"
        "  'disp': os.environ.get('DISPLAY', ''),\n"
        "  'wld': os.environ.get('WAYLAND_DISPLAY', ''),\n"
        "  'dbus': os.environ.get('DBUS_SESSION_BUS_ADDRESS', ''),\n"
        "  'fds': fds,\n"
        "  'targets': targets,\n"
        "}\n"
        "p = '" + xdg_audit.string() + "'\n"
        "with open(p + '.tmp', 'w') as f: json.dump(out, f)\n"
        "os.replace(p + '.tmp', p)\n");

    ScopedEnvVarLocal env_d("DISPLAY", ":42");
    ScopedEnvVarLocal env_w("WAYLAND_DISPLAY", "wayland-42");
    ScopedEnvVarLocal env_ws("WAYLAND_SOCKET", "11");
    ScopedEnvVarLocal env_db("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/test-dbus");
    ScopedEnvVarLocal env_ld("LD_PRELOAD", "/tmp/evil.so");
    ScopedEnvVarLocal env_kr("QI_KEYRING_TARGET", "chrome");
    ScopedEnvVarLocal env_be("BASH_ENV", "/tmp/hook.sh");
    ScopedEnvVarLocal env_ok("OPENAI_API_KEY", fake_tok_a.c_str());
    ScopedEnvVarLocal env_ck("CUSTOM_AGENT_KEY", fake_tok_b.c_str());
    ScopedEnvVarLocal env_nt("QI_N_TITLE", "notif");

    int raw_xdg_canary = ::open(reg_file.c_str(), O_RDONLY);
    CHECK(raw_xdg_canary >= 3);
    constexpr int kXdgCanaryFd = 48;
    CHECK(::dup2(raw_xdg_canary, kXdgCanaryFd) == kXdgCanaryFd);  // intentionally NO O_CLOEXEC
    ::close(raw_xdg_canary);
    {
      ScopedDirMode ro(xdg_bin, 0500);
      CHECK(qi::OpenExternalPathHardened(reg_file.string(), qi::ExternalOpenKind::FileOnly,
                                         {"CUSTOM_AGENT_KEY"}, xdg_bin.string(), 3000));
    }
    ::close(kXdgCanaryFd);

    // Confirm ZERO zombie direct children immediately after OpenExternalPathHardened returns!
    int st = 0;
    CHECK(::waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);

    // Poll for atomic sentinel written by detached grandchild xdg-open stub (up to 3s).
    bool got_sentinel = false;
    for (int i = 0; i < 150; ++i) {
      if (fs::exists(xdg_audit)) {
        got_sentinel = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(got_sentinel);
    qi::JsonValue xrep;
    CHECK(qi::ParseJson(ReadAllStr(xdg_audit), &xrep) && xrep.IsObject());
    const auto* xav = xrep.Find("argv");
    CHECK(xav && xav->IsArray() && xav->arr_val.size() == 2);
    CHECK(xav->arr_val[0].str_val == (xdg_bin / "xdg-open").string());
    CHECK(xav->arr_val[1].str_val == fs::canonical(reg_file).string());
    CHECK(xrep.GetString("disp") == ":42");
    CHECK(xrep.GetString("wld") == "wayland-42");
    CHECK(xrep.GetString("dbus") == "unix:path=/tmp/test-dbus");
    const auto* xek = xrep.Find("env_keys");
    CHECK(xek && xek->IsArray());
    auto has_xek = [&](const std::string& k) {
      for (const auto& it : xek->arr_val) {
        if (it.IsString() && it.str_val == k) return true;
      }
      return false;
    };
    CHECK(!has_xek("WAYLAND_SOCKET"));
    CHECK(!has_xek("LD_PRELOAD"));
    CHECK(!has_xek("QI_KEYRING_TARGET"));
    CHECK(!has_xek("BASH_ENV"));
    CHECK(!has_xek("OPENAI_API_KEY"));
    CHECK(!has_xek("CUSTOM_AGENT_KEY"));
    CHECK(!has_xek("QI_N_TITLE"));
    const auto* xfds = xrep.Find("fds");
    CHECK(xfds && xfds->IsArray());
    for (const auto& fv : xfds->arr_val) {
      CHECK(static_cast<int>(fv.int_val) != kXdgCanaryFd);
    }
    const auto* xtgts = xrep.Find("targets");
    CHECK(xtgts && xtgts->IsArray());
    for (const auto& tv : xtgts->arr_val) {
      CHECK(!tv.IsString() || tv.str_val.find("file$(id)") == std::string::npos);
    }

    // Missing / world-writable xdg-open in search_path_override fails closed (no /usr/bin fallback)
    fs::path empty_xdg = tmp / "s23-xdg-empty";
    fs::create_directories(empty_xdg);
    CHECK(!qi::OpenExternalPathHardened(reg_file.string(), qi::ExternalOpenKind::FileOnly, {},
                                        empty_xdg.string(), 2000));
    ::chmod((xdg_bin / "xdg-open").c_str(), 0777);
    CHECK(!qi::OpenExternalPathHardened(reg_file.string(), qi::ExternalOpenKind::FileOnly, {},
                                        xdg_bin.string(), 2000));
    ::chmod((xdg_bin / "xdg-open").c_str(), 0700);
  }

  // 23c. MakeDirs & permissions.cc hardening (O_NOFOLLOW, 0600/0700, FIFO, oversize, Block DoS, IPv6)
  {
    // MakeDirs rejects traversal without creating partial prefixes, and rejects leaf symlinks (even with /)
    fs::path md_base = tmp / "s23-mkdir";
    fs::create_directories(md_base);
    CHECK(!qi::MakeDirs((md_base / "partial-should-not-exist" / ".." / "escape").string()));
    CHECK(!fs::exists(md_base / "partial-should-not-exist"));
    fs::path real_t = md_base / "real-t";
    fs::create_directories(real_t);
    fs::path sym_t = md_base / "sym-t";
    fs::create_symlink(real_t, sym_t);
    CHECK(!qi::MakeDirs(sym_t.string()));
    CHECK(!qi::MakeDirs(sym_t.string() + "/"));
    qi::BlockDirCreation((md_base / "blocked").string());
    CHECK(!qi::MakeDirs((md_base / "blocked").string() + "/"));
    qi::ResetBlockedDirsForTest();

    // PermissionStoreFilePath: fail-closed, collision-free, NAME_MAX-safe
    fs::path ps_dir = tmp / "s23-perm-paths";
    CHECK(qi::PermissionStoreFilePath(ps_dir.string(), "../escape").empty());
    CHECK(qi::PermissionStoreFilePath(ps_dir.string(), "a/b").empty());
    CHECK(qi::PermissionStoreFilePath(ps_dir.string(), ".ssh").empty());
    CHECK(qi::PermissionStoreFilePath(ps_dir.string(), "-flag").empty());
    CHECK(qi::PermissionStoreFilePath((ps_dir / ".." / "escape").string(), "Default").empty());
    std::string p_sp = qi::PermissionStoreFilePath(ps_dir.string(), "Profile 1");
    std::string p_us = qi::PermissionStoreFilePath(ps_dir.string(), "Profile_1");
    std::string p_dt = qi::PermissionStoreFilePath(ps_dir.string(), "Profile.1");
    CHECK(!p_sp.empty() && !p_us.empty() && !p_dt.empty());
    CHECK(p_sp != p_us && p_sp != p_dt && p_us != p_dt);
    std::string long_prof(250, 'A');
    std::string p_long = qi::PermissionStoreFilePath(ps_dir.string(), long_prof);
    CHECK(!p_long.empty() && fs::path(p_long).filename().string().size() <= 255);

    // Brand-new parent dir -> mode 0700; store file -> mode 0600
    fs::path fresh_pdir = tmp / "s23-perm-fresh";
    {
      qi::PermissionStore st;
      st.Load(fresh_pdir.string(), "Default");
      st.SetScreenShareDefault(qi::PermDecision::Block);
      struct stat dst {}, fst {};
      CHECK(::lstat(fresh_pdir.c_str(), &dst) == 0 && (dst.st_mode & 0777) == 0700);
      CHECK(::lstat(st.Path().c_str(), &fst) == 0 && (fst.st_mode & 0777) == 0600);
    }

    // Symlinked store file with VALID JSON: Load refuses to read it, Save refuses to clobber it
    {
      fs::path sym_pdir = tmp / "s23-perm-sym";
      fs::create_directories(sym_pdir);
      fs::path victim = tmp / "s23-perm-victim.json";
      const std::string victim_body =
          R"({"version":1,"screen_share_default":"block","origins":["https://victim.example"],"screen_share":{"https://victim.example":"block"}})";
      { std::ofstream(victim) << victim_body; }
      std::string store_path = qi::PermissionStoreFilePath(sym_pdir.string(), "Default");
      fs::create_symlink(victim, store_path);

      qi::PermissionStore st;
      st.Load(sym_pdir.string(), "Default");
      CHECK(st.Path().empty());  // failed closed
      CHECK(st.ScreenShareDefault() == qi::PermDecision::Ask);
      CHECK(st.KnownOrigins().empty());
      st.SetScreenShareDefault(qi::PermDecision::Allow);
      CHECK(!st.Save());
      CHECK(ReadAllStr(victim) == victim_body);

      // Symlinked parent dir refused
      fs::path sym_parent = tmp / "s23-perm-sym-parent";
      fs::create_symlink(fresh_pdir, sym_parent);
      qi::PermissionStore st2;
      st2.Load(sym_parent.string(), "Default");
      CHECK(st2.Path().empty());
      CHECK(!st2.Save());
    }

    // FIFO at store file & Chromium Preferences refused without hanging; oversize (>2MiB) fail-closed
    {
      fs::path fifo_dir = tmp / "s23-perm-fifo";
      fs::create_directories(fifo_dir);
      std::string fp = qi::PermissionStoreFilePath(fifo_dir.string(), "Default");
      CHECK(::mkfifo(fp.c_str(), 0600) == 0);
      qi::PermissionStore st;
      st.Load(fifo_dir.string(), "Default");
      CHECK(st.Path().empty());
      CHECK(!st.Save());

      fs::path pref_fifo = fifo_dir / "Preferences";
      CHECK(::mkfifo(pref_fifo.c_str(), 0600) == 0);
      st.SeedOriginsFromPreferencesFile(pref_fifo.string());  // must return immediately

      fs::path big_dir = tmp / "s23-perm-big";
      fs::create_directories(big_dir);
      std::string bp = qi::PermissionStoreFilePath(big_dir.string(), "Default");
      int bfd = ::open(bp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      CHECK(bfd >= 0);
      CHECK(::ftruncate(bfd, static_cast<off_t>(qi::kMaxPermissionStoreBytes + 1)) == 0);
      ::close(bfd);
      qi::PermissionStore st_big;
      st_big.Load(big_dir.string(), "Default");
      CHECK(st_big.Path().empty());  // must fail closed & NOT overwrite oversize store on mutation
      st_big.SetScreenShareDefault(qi::PermDecision::Allow);
      struct stat bst {};
      CHECK(::lstat(bp.c_str(), &bst) == 0 &&
            static_cast<size_t>(bst.st_size) == qi::kMaxPermissionStoreBytes + 1);
    }

    // Block-rule DoS resistance under kMaxPermissionOrigins cap
    {
      fs::path cap_dir = tmp / "s23-perm-cap";
      fs::create_directories(cap_dir);
      // Pre-populate store JSON with kMaxPermissionOrigins passive origins + 1 screen_share Block
      std::ostringstream js;
      js << "{\"version\":1,\"screen_share_default\":\"ask\",\"origins\":[";
      for (size_t i = 0; i < qi::kMaxPermissionOrigins; ++i) {
        if (i) js << ",";
        js << "\"https://p" << i << ".flood.example\"";
      }
      js << "],\"screen_share\":{\"https://saved-block.example\":\"block\"}}";
      std::string cap_path = qi::PermissionStoreFilePath(cap_dir.string(), "Default");
      CHECK(qi::WriteFileAtomicPrivate(cap_path, js.str()));

      qi::PermissionStore st;
      st.Load(cap_dir.string(), "Default");
      // Explicit screen_share Block rule MUST be preserved even when passive origins hit cap!
      CHECK(st.EffectiveScreenShare("https://saved-block.example", true) ==
            qi::PermDecision::Block);
      CHECK(st.KnownOrigins().size() == qi::kMaxPermissionOrigins);

      // Adding a new explicit Block rule MUST evict a passive origin and persist!
      st.SetSiteScreenShare("https://new-block.example", qi::PermDecision::Block);
      CHECK(st.EffectiveScreenShare("https://new-block.example", true) == qi::PermDecision::Block);
      qi::PermissionStore st_reload;
      st_reload.Load(cap_dir.string(), "Default");
      CHECK(st_reload.EffectiveScreenShare("https://saved-block.example", true) ==
            qi::PermDecision::Block);
      CHECK(st_reload.EffectiveScreenShare("https://new-block.example", true) ==
            qi::PermDecision::Block);
    }

    // NormalizePermissionOrigin edge cases (long OAuth URL, IPv6 canonicalization, empty port, IPv4)
    {
      std::string long_oauth = "https://accounts.example.com/oauth?" + std::string(4096, 'a');
      CHECK(qi::NormalizePermissionOrigin(long_oauth) == "https://accounts.example.com");
      CHECK(qi::NormalizePermissionOrigin("https://[0:0:0:0:0:0:0:1]:8443/x") ==
            "https://[::1]:8443");
      CHECK(qi::NormalizePermissionOrigin("https://[::1]:443/x") == "https://[::1]");
      CHECK(qi::NormalizePermissionOrigin("https://example.com:").empty());
      CHECK(qi::NormalizePermissionOrigin("https://[::1]:").empty());
      CHECK(qi::NormalizePermissionOrigin("https://[:::]").empty());
      CHECK(qi::NormalizePermissionOrigin("https://[fe80::1%eth0]").empty());
      CHECK(qi::NormalizePermissionOrigin("http://0x7f000001").empty());
      CHECK(qi::NormalizePermissionOrigin("http://127.1").empty());
      CHECK(qi::NormalizePermissionOrigin("https://-bad.example.com").empty());
      CHECK(qi::NormalizePermissionOrigin("https://bad-.example.com").empty());
      CHECK(qi::NormalizePermissionOrigin("https://example.com\xE2\x80\xAE").empty());
    }
  }

  // 23d. chrome_data / profile_compat SQLite snapshot, WAL, PERSIST journal, Favicons, Bookmarks,
  //      Extensions, InspectProfileCrypto & symlinked browser root compatibility
  {
    fs::path real_root = tmp / "s23-chrome-root";
    fs::path prof1 = real_root / "Profile 1";
    fs::create_directories(prof1 / "Network");
    fs::path sym_root = tmp / "s23-chrome-sym-root";
    fs::create_symlink(real_root, sym_root);
    fs::path cd_state = tmp / "s23-cd-state";

    // Create WAL-mode History SQLite DB
    fs::path hist_path = prof1 / "History";
    {
      sqlite3* db = nullptr;
      CHECK(sqlite3_open(hist_path.c_str(), &db) == SQLITE_OK);
      ExecSql(db, "PRAGMA journal_mode=WAL;");
      ExecSql(db,
              "CREATE TABLE urls(id INTEGER PRIMARY KEY, url TEXT, title TEXT, "
              "visit_count INTEGER, hidden INTEGER, last_visit_time INTEGER);");
      ExecSql(db,
              "INSERT INTO urls(url,title,visit_count,hidden,last_visit_time) VALUES "
              "('https://safe.example/doc','100%_test literal',5,0,13380000000000000),"
              "('https://other.example/x','100X_test wildcard',9,0,13380000001000000),"
              "('javascript:alert(1)','XSS',99,0,13380000002000000),"
              "('file:///etc/passwd','Local',99,0,13380000003000000);");
      sqlite3_close(db);
    }

    // Query through symlinked browser root: must work, escape LIKE wildcards, filter bad schemes
    auto h_all = qi::QueryChromeHistoryFromDir(sym_root.string(), cd_state.string(), "Profile 1",
                                               "", 100);
    CHECK(h_all.size() == 2);
    auto h_lit = qi::QueryChromeHistoryFromDir(sym_root.string(), cd_state.string(), "Profile 1",
                                               "100%_test", 100);
    CHECK(h_lit.size() == 1 && h_lit[0].url == "https://safe.example/doc");
    CHECK(qi::QueryChromeHistoryFromDir(sym_root.string(), cd_state.string(), "Profile 1",
                                        "bad\nquery", 100)
              .empty());

    // Verify 0700 db-cache/p-<pid> and 0600 snapshot file
    fs::path pid_dir =
        cd_state / "db-cache" / ("p-" + std::to_string(static_cast<long long>(::getpid())));
    struct stat pds {};
    CHECK(::lstat(pid_dir.c_str(), &pds) == 0 && (pds.st_mode & 0777) == 0700);
    int snap_count = 0;
    for (const auto& ent : fs::directory_iterator(pid_dir)) {
      if (ent.path().extension() == ".db") {
        struct stat sfs {};
        CHECK(::lstat(ent.path().c_str(), &sfs) == 0 && (sfs.st_mode & 0777) == 0600);
        ++snap_count;
      }
    }
    CHECK(snap_count == 1);

    // Keep WAL open without checkpointing and append a new row -> cache MUST invalidate immediately!
    {
      sqlite3* writer = nullptr;
      CHECK(sqlite3_open(hist_path.c_str(), &writer) == SQLITE_OK);
      ExecSql(writer, "PRAGMA wal_autocheckpoint=0;");
      ExecSql(writer,
              "INSERT INTO urls(url,title,visit_count,hidden,last_visit_time) VALUES "
              "('https://wal-fresh.example/new','Fresh WAL Row',3,0,13380000009000000);");
      auto h_wal = qi::QueryChromeHistoryFromDir(sym_root.string(), cd_state.string(), "Profile 1",
                                                 "Fresh WAL", 10);
      CHECK(h_wal.size() == 1 && h_wal[0].url == "https://wal-fresh.example/new");
      sqlite3_close(writer);
    }

    // Cold PERSIST-mode zeroed rollback journal succeeds; hot non-zero journal fails closed
    {
      fs::path prof_j = real_root / "Profile Journal";
      fs::create_directories(prof_j);
      fs::path jdb = prof_j / "History";
      sqlite3* db = nullptr;
      CHECK(sqlite3_open(jdb.c_str(), &db) == SQLITE_OK);
      ExecSql(db, "PRAGMA journal_mode=DELETE;");
      ExecSql(db,
              "CREATE TABLE urls(id INTEGER PRIMARY KEY, url TEXT, title TEXT, "
              "visit_count INTEGER, hidden INTEGER, last_visit_time INTEGER);");
      ExecSql(db,
              "INSERT INTO urls(url,title,visit_count,hidden,last_visit_time) VALUES "
              "('https://persist.example/','Persist OK',1,0,13380000000000000);");
      sqlite3_close(db);

      // Zeroed 512-byte PERSIST journal -> allowed!
      fs::path jfile = prof_j / "History-journal";
      {
        std::ofstream jf(jfile, std::ios::binary | std::ios::trunc);
        std::string zeros(512, '\0');
        jf.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
      }
      auto h_ok = qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(),
                                                "Profile Journal", "", 10);
      CHECK(h_ok.size() == 1 && h_ok[0].url == "https://persist.example/");

      // Non-zero hot journal (no prior cache for new profile) -> fails closed!
      qi::CleanupSqliteSnapshotCache();
      {
        std::ofstream jf(jfile, std::ios::binary | std::ios::trunc);
        jf << "\xd9\xd5\x05\xf9\x20\xa1\x63\xd7HOTJOURNAL";
      }
      CHECK(qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(),
                                          "Profile Journal", "", 10)
                .empty());
    }

    // Symlinked DB, symlinked -wal, FIFO DB, symlinked profile dir, sparse oversize DB -> fail closed
    {
      fs::path prof_bad = real_root / "Profile Bad";
      fs::create_directories(prof_bad);
      fs::create_symlink(hist_path, prof_bad / "History");
      CHECK(qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(), "Profile Bad",
                                          "", 10)
                .empty());
      fs::remove(prof_bad / "History");

      CHECK(::mkfifo((prof_bad / "History").c_str(), 0600) == 0);
      CHECK(qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(), "Profile Bad",
                                          "", 10)
                .empty());
      fs::remove(prof_bad / "History");

      int big_fd = ::open((prof_bad / "History").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                          0600);
      CHECK(big_fd >= 0);
      CHECK(::ftruncate(big_fd, static_cast<off_t>(qi::kMaxChromeSqliteCopyBytes + 1)) == 0);
      ::close(big_fd);
      CHECK(qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(), "Profile Bad",
                                          "", 10)
                .empty());

      fs::create_symlink(prof1, real_root / "Profile Sym");
      CHECK(qi::QueryChromeHistoryFromDir(real_root.string(), cd_state.string(), "Profile Sym",
                                          "", 10)
                .empty());
    }

    // Favicons SQLite: NULL/SVG/oversize top-width rows skipped -> valid PNG row returned!
    {
      fs::path fav_path = prof1 / "Favicons";
      sqlite3* db = nullptr;
      CHECK(sqlite3_open(fav_path.c_str(), &db) == SQLITE_OK);
      ExecSql(db,
              "CREATE TABLE icon_mapping(id INTEGER PRIMARY KEY, page_url TEXT, icon_id INTEGER);"
              "CREATE TABLE favicon_bitmaps(id INTEGER PRIMARY KEY, icon_id INTEGER, "
              "image_data BLOB, width INTEGER);");
      ExecSql(db, "INSERT INTO icon_mapping(page_url, icon_id) VALUES ('https://fav.example/', 1);");
      ExecSql(db, "INSERT INTO favicon_bitmaps(icon_id, image_data, width) VALUES (1, NULL, 256);");
      sqlite3_stmt* ins = nullptr;
      CHECK(sqlite3_prepare_v2(
                db, "INSERT INTO favicon_bitmaps(icon_id, image_data, width) VALUES (1, ?1, ?2)",
                -1, &ins, nullptr) == SQLITE_OK);
      const std::string svg_blob = "<svg xmlns='http://www.w3.org/2000/svg'><script/></svg>";
      sqlite3_bind_blob(ins, 1, svg_blob.data(), static_cast<int>(svg_blob.size()), SQLITE_STATIC);
      sqlite3_bind_int(ins, 2, 128);
      CHECK(sqlite3_step(ins) == SQLITE_DONE);
      sqlite3_reset(ins);

      const unsigned char png_bytes[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0};
      sqlite3_bind_blob(ins, 1, png_bytes, sizeof(png_bytes), SQLITE_STATIC);
      sqlite3_bind_int(ins, 2, 32);
      CHECK(sqlite3_step(ins) == SQLITE_DONE);
      sqlite3_finalize(ins);
      sqlite3_close(db);

      std::string out_bytes, out_mime;
      CHECK(qi::ReadChromeFaviconBytesFromDir(sym_root.string(), cd_state.string(), "Profile 1",
                                              "https://fav.example/", &out_bytes, &out_mime));
      CHECK(out_mime == "image/png" && out_bytes.size() == sizeof(png_bytes));

      // Magic-byte validator tests
      CHECK(qi::DetectSafeRasterImageMime(svg_blob).empty());
      CHECK(qi::DetectSafeRasterImageMime("<html>hi</html>").empty());
      CHECK(qi::DetectSafeRasterImageMime("RIFF1234").empty());  // truncated WebP
      CHECK(qi::DetectSafeRasterImageMime(std::string("RIFF1234WEBP", 12)) == "image/webp");
      CHECK(qi::DetectSafeRasterImageMime(std::string("\xFF\xD8\xFF\xE0", 4)) == "image/jpeg");
      CHECK(qi::DetectSafeRasterImageMime(std::string("GIF89a", 6)) == "image/gif");
      CHECK(qi::DetectSafeRasterImageMime(std::string("\x00\x00\x01\x00\x01\x00", 6)) ==
            "image/x-icon");
      CHECK(qi::DetectSafeRasterImageMime(std::string("BM0123456789ab", 14)) == "image/bmp");
    }

    // Bookmarks: BOM stripped, bad schemes stripped, symlink/FIFO refused
    {
      std::ofstream bm(prof1 / "Bookmarks", std::ios::binary | std::ios::trunc);
      bm << "\xEF\xBB\xBF"
         << R"JSON({"roots":{"bookmark_bar":{"children":[)JSON"
         << R"JSON({"id":"1","name":"Good","type":"url","url":"https://good.example/"},)JSON"
         << R"JSON({"id":"2","name":"Bad","type":"url","url":"javascript:alert(1)"}]}}})JSON";
      bm.close();
      auto bms = qi::ReadChromeBookmarksFromDir(sym_root.string(), "Profile 1");
      CHECK(bms.size() == 1 && bms[0].children.size() == 1 &&
            bms[0].children[0].url == "https://good.example/");

      fs::path prof_bm_sym = real_root / "Profile BmSym";
      fs::create_directories(prof_bm_sym);
      fs::create_symlink(prof1 / "Bookmarks", prof_bm_sym / "Bookmarks");
      CHECK(qi::ReadChromeBookmarksFromDir(real_root.string(), "Profile BmSym").empty());
    }

    // Extensions: BOM + _locales O_NOFOLLOW + popup normalization + icon escape refusal
    {
      CHECK(qi::SanitizeExtensionPopupPath("/popup.html") == "popup.html");
      CHECK(qi::SanitizeExtensionPopupPath("ui/popup.html?v=1") == "ui/popup.html?v=1");
      CHECK(qi::SanitizeExtensionPopupPath("//evil.example/p.html").empty());
      CHECK(qi::SanitizeExtensionPopupPath("javascript:alert(1)").empty());
      CHECK(qi::SanitizeExtensionPopupPath("../escape.html").empty());
      CHECK(qi::SanitizeExtensionPopupPath("%2e%2e/escape.html").empty());

      fs::path ext_dir = prof1 / "Extensions" / "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" / "1.0";
      fs::create_directories(ext_dir / "_locales" / "en");
      fs::path outside_png = tmp / "s23-outside.png";
      { std::ofstream(outside_png) << "\x89PNG\r\n\x1a\nDATA"; }
      fs::path inside_png = ext_dir / "icon48.png";
      { std::ofstream(inside_png) << "\x89PNG\r\n\x1a\nDATA"; }
      fs::create_symlink(outside_png, ext_dir / "escape.png");
      { std::ofstream(ext_dir / "bad.svg") << "<svg/>"; }

      CHECK(qi::ResolveSafeExtensionIcon(ext_dir.string(), "/icon48.png") ==
            fs::canonical(inside_png).string());
      CHECK(qi::ResolveSafeExtensionIcon(ext_dir.string(), "//icon48.png").empty());
      CHECK(qi::ResolveSafeExtensionIcon(ext_dir.string(), "escape.png").empty());
      CHECK(qi::ResolveSafeExtensionIcon(ext_dir.string(), "bad.svg").empty());
      CHECK(qi::ResolveSafeExtensionIcon(ext_dir.string(), "../escape.png").empty());

      {
        std::ofstream mf(ext_dir / "_locales" / "en" / "messages.json", std::ios::binary);
        mf << "\xEF\xBB\xBF" << R"({"ext_name":{"message":"BOM Extension"}})";
      }
      {
        std::ofstream mf(ext_dir / "manifest.json", std::ios::binary);
        mf << "\xEF\xBB\xBF"
           << R"({"name":"__MSG_ext_name__","version":"1.0","icons":{"48":"/icon48.png"},)"
           << R"("action":{"default_popup":"/popup.html"}})";
      }
      {
        std::ofstream pf(prof1 / "Preferences", std::ios::binary);
        pf << R"({"extensions":{"settings":{)"
           << R"("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa":{"location":1,"state":1,"path":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/1.0"},)"
           << R"("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb":{"location":1,"state":1,"path":"../../escape"})"
           << R"(}}})";
      }
      auto exts = qi::ReadChromeExtensionsFromDir(sym_root.string(), "Profile 1", {});
      CHECK(exts.size() == 1);
      CHECK(exts[0].name == "BOM Extension");
      CHECK(exts[0].popup_path == "popup.html");
      CHECK(exts[0].icon_path == fs::canonical(inside_png).string());

      // Symlinked _locales inside extension dir must NOT be followed
      fs::path ext_sym_loc = tmp / "s23-ext-symloc";
      fs::create_directories(ext_sym_loc);
      fs::path outside_loc = tmp / "s23-outside-loc";
      fs::create_directories(outside_loc / "en");
      {
        std::ofstream(outside_loc / "en" / "messages.json")
            << R"({"secret":{"message":"LEAKED_LOCALE"}})";
      }
      fs::create_symlink(outside_loc, ext_sym_loc / "_locales");
      {
        std::ofstream(ext_sym_loc / "manifest.json")
            << R"({"name":"__MSG_secret__","version":"1.0"})";
      }
      // Trailing slash on unpacked dir must still produce valid fake_id
      auto exts2 = qi::ReadChromeExtensionsFromDir(sym_root.string(), "Profile 1",
                                                   {ext_sym_loc.string() + "/"});
      bool found_unpacked = false;
      for (const auto& e : exts2) {
        if (e.unpacked) {
          found_unpacked = true;
          CHECK(e.name == "__MSG_secret__");  // symlinked _locales NOT read!
          CHECK(qi::ValidateProfileFolderName(e.id));
        }
      }
      CHECK(found_unpacked);
    }

    // InspectProfileCrypto: missing Network -> unknown=false; symlinked Network/profile/Local State -> unknown=true
    {
      fs::path cr_root = tmp / "s23-crypto";
      fs::create_directories(cr_root / "Default");
      auto c_clean = qi::InspectProfileCrypto(cr_root.string(), "Default", 158,
                                              (tmp / "s23-pbase").string());
      CHECK(!c_clean.unknown);

      // Symlinked Network dir -> unknown=true
      fs::create_symlink(tmp, cr_root / "Default" / "Network");
      auto c_sym_net = qi::InspectProfileCrypto(cr_root.string(), "Default", 158,
                                                (tmp / "s23-pbase").string());
      CHECK(c_sym_net.unknown);
      fs::remove(cr_root / "Default" / "Network");

      // Symlinked profile dir -> unknown=true
      fs::create_symlink(cr_root / "Default", cr_root / "Profile Sym");
      auto c_sym_prof = qi::InspectProfileCrypto(cr_root.string(), "Profile Sym", 158,
                                                 (tmp / "s23-pbase").string());
      CHECK(c_sym_prof.unknown);

      // Symlinked Local State -> unknown=true
      fs::path ls_target = tmp / "s23-ls-target.json";
      { std::ofstream(ls_target) << "{}"; }
      fs::create_symlink(ls_target, cr_root / "Local State");
      auto c_sym_ls = qi::InspectProfileCrypto(cr_root.string(), "Default", 158,
                                               (tmp / "s23-pbase").string());
      CHECK(c_sym_ls.unknown);
    }

    // CleanupSqliteSnapshotCache removes db-cache/p-<pid> cleanly
    qi::CleanupSqliteSnapshotCache();
    CHECK(!fs::exists(pid_dir));
  }

  // 23e. profiles.cc CEF-free validation (ValidateProfileFolderName, ListChromeProfilesInDir,
  //      LastUsedProfileInDir) & IsUiRpcAuthorized IPC matrix
  {
    CHECK(!qi::ValidateProfileFolderName(".ssh"));
    CHECK(!qi::ValidateProfileFolderName(".hidden"));
    CHECK(!qi::ValidateProfileFolderName("-flag"));
    CHECK(!qi::ValidateProfileFolderName("--profile"));
    CHECK(!qi::ValidateProfileFolderName("bad\xE2\x80\xAEname"));

    fs::path pr_root = tmp / "s23-profiles";
    fs::create_directories(pr_root / "Default");
    fs::create_directories(pr_root / "Profile 1");
    fs::create_symlink(tmp, pr_root / "Profile Sym");
    fs::path pic_real = pr_root / "Default" / "Google Profile Picture.png";
    { std::ofstream(pic_real) << "\x89PNG\r\n\x1a\nPIC"; }
    fs::create_symlink(pic_real, pr_root / "Profile 1" / "Google Profile Picture.png");
    {
      std::ofstream ls(pr_root / "Local State");
      ls << R"({"profile":{"last_used":"Profile 1","profiles_order":["Default","Profile 1","Profile Sym",".ssh","-bad","../etc"],)"
         << R"("info_cache":{"Default":{"name":"Main"},"Profile 1":{"name":"Work"},"Profile Sym":{"name":"Evil"}}}})";
    }
    fs::path pr_sym_root = tmp / "s23-profiles-symroot";
    fs::create_symlink(pr_root, pr_sym_root);

    bool absent = true;
    auto list = qi::ListChromeProfilesInDir(pr_sym_root.string(), &absent);
    CHECK(!absent);
    CHECK(list.size() == 2);
    CHECK(list[0].dir == "Default" && !list[0].picture.empty());
    CHECK(list[1].dir == "Profile 1" && list[1].picture.empty());  // symlinked picture ignored!
    CHECK(qi::LastUsedProfileInDir(pr_sym_root.string()) == "Profile 1");

    // Symlinked last_used falls back to Default
    {
      std::ofstream ls(pr_root / "Local State", std::ios::trunc);
      ls << R"({"profile":{"last_used":"Profile Sym"}})";
    }
    CHECK(qi::LastUsedProfileInDir(pr_root.string()) == "Default");

    // Symlinked / FIFO Local State fails closed (empty list, absent == false)
    fs::path ls_sym_root = tmp / "s23-profiles-symls";
    fs::create_directories(ls_sym_root / "Default");
    fs::create_symlink(pr_root / "Local State", ls_sym_root / "Local State");
    absent = true;
    CHECK(qi::ListChromeProfilesInDir(ls_sym_root.string(), &absent).empty());
    CHECK(!absent);

    fs::path ls_fifo_root = tmp / "s23-profiles-fifols";
    fs::create_directories(ls_fifo_root / "Default");
    CHECK(::mkfifo((ls_fifo_root / "Local State").c_str(), 0600) == 0);
    absent = true;
    CHECK(qi::ListChromeProfilesInDir(ls_fifo_root.string(), &absent).empty());
    CHECK(!absent);

    // IPC authorization matrix (IsUiRpcAuthorized)
    using K = qi::UiSenderKind;
    CHECK(qi::IsUiRpcAuthorized("tab.copyUrl", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("tab.copyUrl", K::LibraryTab));
    CHECK(!qi::IsUiRpcAuthorized("tab.copyUrl", K::Other));

    CHECK(qi::IsUiRpcAuthorized("peek.copyUrl", K::PeekBar));
    CHECK(!qi::IsUiRpcAuthorized("peek.copyUrl", K::Sidebar));

    CHECK(qi::IsUiRpcAuthorized("download.open", K::LibraryTab));
    CHECK(qi::IsUiRpcAuthorized("download.reveal", K::LibraryTab));
    CHECK(!qi::IsUiRpcAuthorized("download.open", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("download.open", K::NewtabTab));
    CHECK(!qi::IsUiRpcAuthorized("download.reveal", K::Agent));
    CHECK(!qi::IsUiRpcAuthorized("download.open", K::Other));

    CHECK(qi::IsUiRpcAuthorized("library.bookmarks", K::LibraryTab));
    CHECK(!qi::IsUiRpcAuthorized("library.bookmarks", K::NewtabTab));
    CHECK(qi::IsUiRpcAuthorized("library.downloads", K::LibraryTab));
    CHECK(qi::IsUiRpcAuthorized("library.downloads", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("library.downloads", K::NewtabTab));
    CHECK(qi::IsUiRpcAuthorized("library.history", K::LibraryTab));
    CHECK(qi::IsUiRpcAuthorized("library.history", K::NewtabTab));
    CHECK(!qi::IsUiRpcAuthorized("library.history", K::Agent));

    CHECK(qi::IsUiRpcAuthorized("profile.list", K::ProfilesTab));
    CHECK(qi::IsUiRpcAuthorized("profile.openWindow", K::ProfilesTab));
    CHECK(!qi::IsUiRpcAuthorized("profile.list", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("profile.openWindow", K::LibraryTab));
    CHECK(!qi::IsUiRpcAuthorized("profile.openWindow", K::Other));

    CHECK(qi::IsUiRpcAuthorized("space.create", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("space.create", K::ProfilesTab));
    CHECK(qi::IsUiRpcAuthorized("space.delete", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("space.delete", K::ProfilesTab));
    CHECK(qi::IsUiRpcAuthorized("space.select", K::Sidebar));
    CHECK(!qi::IsUiRpcAuthorized("space.select", K::NewtabTab));
    CHECK(qi::IsUiRpcAuthorized("space.update", K::Sidebar));
    CHECK(qi::IsUiRpcAuthorized("space.update", K::ProfilesTab));
    CHECK(!qi::IsUiRpcAuthorized("space.update", K::LibraryTab));

    CHECK(qi::IsUiRpcAuthorized("permission.current", K::Permission));
    CHECK(qi::IsUiRpcAuthorized("permission.respond", K::Permission));
    CHECK(!qi::IsUiRpcAuthorized("permission.respond", K::SettingsTab));
    CHECK(!qi::IsUiRpcAuthorized("permission.respond", K::Other));

    for (const char* m : {"permissions.list", "permissions.setDefault", "permissions.setSite",
                          "permissions.resetSite", "permissions.resetAll",
                          "permissions.openChromeSettings"}) {
      CHECK(qi::IsUiRpcAuthorized(m, K::SettingsTab));
      CHECK(qi::IsUiRpcAuthorized(m, K::Sidebar));
      CHECK(!qi::IsUiRpcAuthorized(m, K::NewtabTab));
      CHECK(!qi::IsUiRpcAuthorized(m, K::LibraryTab));
      CHECK(!qi::IsUiRpcAuthorized(m, K::Other));
    }
    CHECK(qi::IsUiRpcAuthorized("config.update", K::SettingsTab));
    CHECK(!qi::IsUiRpcAuthorized("config.update", K::Sidebar));
    CHECK(qi::IsUiRpcAuthorized("agent.send", K::Agent));
    CHECK(!qi::IsUiRpcAuthorized("agent.send", K::SettingsTab));
  }
}

}  // namespace

int main() {
  try {
    TestSandbox sb;
    RunAllTests(sb);
    RunSection23HardeningTests(sb);
    std::cout << "qi-tests: " << g_passed << " checks passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
