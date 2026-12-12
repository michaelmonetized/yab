#include "acp.h"
#include "blocker.h"
#include "config.h"
#include "mini_json.h"
#include "qi_features.h"
#include "theme.h"
#include "workspace.h"

#include <sys/stat.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

static int g_passed = 0;
#define CHECK(expr)                                                               \
  do {                                                                            \
    if (!(expr)) {                                                                \
      std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " #expr "\n";   \
      std::exit(1);                                                               \
    }                                                                             \
    ++g_passed;                                                                   \
  } while (0)

int main() {
  // 1. Theme hex normalization, mixing, luminance & colors.toml parsing
  CHECK(qi::NormalizeHex("0xAABBCC") == "#aabbcc");
  CHECK(qi::NormalizeHex("#abc") == "#aabbcc");
  CHECK(qi::NormalizeHex("#11223344") == "#112233");
  CHECK(qi::NormalizeHex("not-a-color").empty());
  CHECK(qi::LuminanceHex("#000000") < 0.01);
  CHECK(qi::LuminanceHex("#ffffff") > 0.99);
  CHECK(qi::ContrastHex("#ffffff", "#000000") > 20.0);

  fs::path tmp = fs::temp_directory_path() / "qi-unit-test-dir";
  fs::remove_all(tmp);
  fs::create_directories(tmp);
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
  {
    std::ifstream in(cfg_path);
    std::string body((std::istreambuf_iterator<char>(in)), {});
    CHECK(body.find("# Keep this comment") != std::string::npos);
  }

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
    CHECK(qi::ParseJson(R"({"id":7,"ok":true,"arr":[1,"hi\u0021",null],"nested":{"k":"v"}})", &parsed, &err));
    CHECK(parsed.GetInt("id") == 7);
    CHECK(parsed.GetBool("ok"));
    CHECK(parsed.Find("arr")->arr_val.size() == 3);
    CHECK(parsed.Find("arr")->arr_val[1].str_val == "hi!");
    CHECK(parsed.Find("nested")->GetString("k") == "v");
    qi::JsonValue roundtrip;
    CHECK(qi::ParseJson(parsed.Dump(), &roundtrip));
    CHECK(roundtrip.GetInt("id") == 7);
  }

  // 7. Official ACP discovery (real binaries vs lazy mise wrappers vs npx official adapters)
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
      chmod(p.c_str(), 0755);
    };
    make_exec(fake_bin / "agy", "#!/bin/sh\nexit 0\n");
    make_exec(fake_bin / "npx", "#!/bin/sh\nexit 0\n");
    make_exec(fake_bin / "claude",
              "#!/bin/bash\nmise use -g --quiet \"claude\" || exit 1\nexec mise x \"claude\" -- \"claude\" \"$@\"\n");
    make_exec(fake_bin / "codex",
              "#!/bin/bash\nmise use -g --quiet \"codex\" || exit 1\nexec mise x \"codex\" -- \"codex\" \"$@\"\n");
    // Uninstalled lazy mise wrapper for copilot: must NOT be reported as installed!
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

  // 8. ACP session capability parsing (configOptions, bracketed Codex models, Grok _meta efforts)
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

    const char* err_json = R"JSON({"code":-32603,"message":"Internal error","data":{"message":"Quota exceeded"}})JSON";
    qi::JsonValue rpc_err;
    CHECK(qi::ParseJson(err_json, &rpc_err));
    CHECK(qi::ExtractAcpRpcError(rpc_err) == "Quota exceeded");
  }

  // 9. End-to-end live ACP stdio JSON-RPC 2.0 session against a mock ACP agent
  {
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
    chmod(mock_acp.c_str(), 0755);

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

  // 9. Multi-window workspace round-trip, merge, and the clean-exit marker.
  {
    auto read_file = [](const fs::path& p) {
      std::ifstream in(p);
      return std::string((std::istreambuf_iterator<char>(in)), {});
    };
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
      CHECK(a.ActiveTabId() == a.Tabs().front().id);
      qi::ClosedTab closed;
      CHECK(a.PopClosedTab(&closed));
      CHECK(closed.url == "https://closed.example/");
      qi::Workspace b;
      b.Load(round.string(), "Default", "win-b");
      CHECK(b.WindowId() == "win-b");
      CHECK(b.Tabs().size() == 1);
      CHECK(has_url(b, "https://b.example/"));
      CHECK(b.SplitRatio() > 0.34 && b.SplitRatio() < 0.36);
      CHECK(a.FindTab(b.Tabs().front().id) == nullptr);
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
      auto& fav = a.AddFavorite("https://fav.example/", "Fav");
      kept_fav = fav.id;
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
      std::string err;
      CHECK(qi::ParseJson(read_file(merge / "workspace.json"), &root, &err));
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
      {
        std::ofstream out(merge / "workspace.json", std::ios::trunc);
        out << root.Dump() << "\n";
      }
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
      bool saw_ext = false;
      bool saw_old = false;
      for (const auto& u : urls) {
        if (u == "https://ext.example/") saw_ext = true;
        if (u == "https://fav.example/") saw_old = true;
      }
      CHECK(saw_ext);
      CHECK(!saw_old);
      auto ids = qi::Workspace::SessionWindowIds();
      CHECK(ids.size() == 3);
      b.DropWindow();
      b.Save();
    }
    qi::Workspace::ResetStore();
    {
      auto ids = qi::Workspace::SessionWindowIds();
      CHECK(ids.empty());  // store was reset and not loaded
      qi::Workspace::PrepareSession(merge.string(), "Default");
      ids = qi::Workspace::SessionWindowIds();
      bool saw_b = false;
      bool saw_a = false;
      bool saw_c = false;
      for (const auto& id : ids) {
        if (id == "win-a") saw_a = true;
        if (id == "win-b") saw_b = true;
        if (id == "win-c") saw_c = true;
      }
      CHECK(saw_a);
      CHECK(saw_c);
      CHECK(!saw_b);
    }

    fs::path legacy = tmp / "ws-legacy";
    fs::create_directories(legacy);
    {
      std::ofstream out(legacy / "workspace.json");
      out << R"({"active_space_id":"space-personal","active_tab_id":"tab-old","spaces":[{"id":"space-personal","name":"Personal","icon":"P","color_key":"accent","profile":"Default"}],"favorites":[],"folders":[],"tabs":[{"id":"tab-old","space_id":"space-personal","url":"https://old.example/","title":"Old","pinned":false,"last_active":10},{"id":"tab-old-2","space_id":"space-personal","url":"https://old2.example/","title":"Old 2","pinned":false,"last_active":11}],"archive":[]})";
    }
    qi::Workspace::ResetStore();
    CHECK(qi::Workspace::PrepareSession(legacy.string(), "Default"));
    auto legacy_ids = qi::Workspace::SessionWindowIds();
    CHECK(legacy_ids.size() == 1);
    CHECK(legacy_ids[0] == "win-1");
    {
      qi::Workspace w;
      w.Load(legacy.string(), "Default", "win-1");
      CHECK(w.Tabs().size() == 2);
      CHECK(has_url(w, "https://old.example/"));
      CHECK(w.ActiveTabId() == "tab-old");
      w.Save();
    }
    qi::Workspace::ResetStore();
    qi::Workspace::PrepareSession(legacy.string(), "Default");
    CHECK(qi::Workspace::SessionWindowIds().size() == 1);
    CHECK(qi::Workspace::SessionWindowIds()[0] == "win-1");

    fs::path clean = tmp / "ws-clean";
    fs::create_directories(clean);
    {
      std::ofstream out(clean / "workspace.json");
      out << "{\"clean_exit\":true,\"windows\":[]}\n";
      std::ofstream marker(clean / "clean-exit");
      marker << "1\n";
    }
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

  fs::remove_all(tmp);
  std::cout << "qi-tests: " << g_passed << " checks passed\n";
  return 0;
}
