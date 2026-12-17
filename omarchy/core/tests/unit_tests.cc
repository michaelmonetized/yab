#include "acp.h"
#include "blocker.h"
#include "config.h"
#include "keyring_dbus.h"
#include "mini_json.h"
#include "paths.h"
#include "profile_compat.h"
#include "qi_features.h"
#include "safety.h"
#include "theme.h"
#include "workspace.h"

#include <dbus/dbus.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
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
    std::error_code ec;
    fs::remove_all(root, ec);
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
}

}  // namespace

int main() {
  try {
    TestSandbox sb;
    RunAllTests(sb);
    std::cout << "qi-tests: " << g_passed << " checks passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
