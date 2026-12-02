#include "blocker.h"
#include "config.h"
#include "qi_features.h"
#include "theme.h"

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
  CHECK(qi::SaveConfig(cfg, cfg_path.string()));
  auto cfg2 = qi::LoadConfig(cfg_path.string());
  CHECK(cfg2.sidebar_width == 300);
  CHECK(!cfg2.peek_enabled);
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

  fs::remove_all(tmp);
  std::cout << "qi-tests: " << g_passed << " checks passed\n";
  return 0;
}
