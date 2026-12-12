// Qi: Arc-inspired browser for Omarchy / Hyprland on CEF 158 Chrome Runtime.
// Opens real Chrome/Chromium profiles safely (auto-backup when live, seamless
// automatic snapshot fallback when Chromium is currently open).
#include "acp.h"
#include "config.h"
#include "qi.h"
#include "theme.h"
#include "workspace.h"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/cef_version.h"

namespace qi {
CefRefPtr<CefApp> CreateApp();
}

using namespace qi;

namespace {

std::string ReadAll(const std::string& path) {
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

bool SingleFolder(const std::string& name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find('/') == std::string::npos && name.find('\\') == std::string::npos;
}

std::string LastUsedProfile(const std::string& dir) {
  auto v = CefParseJSON(ReadAll(dir + "/Local State"), JSON_PARSER_RFC);
  if (v && v->GetType() == VTYPE_DICTIONARY) {
    if (auto p = v->GetDictionary()->GetDictionary("profile")) {
      std::string last = p->GetString("last_used");
      if (SingleFolder(last) && IsDirectory(dir + "/" + last)) return last;
    }
  }
  return "Default";
}

bool ClaimDenied(ProfileClaim claim, const std::string& dir, const std::string& what) {
  if (claim == ProfileClaim::Preparing ||
      (claim == ProfileClaim::Busy && !LockHeldByQi(dir))) {
    Tell(what + " is still being prepared. Wait for that launch to finish.");
    return true;
  }
  if (claim == ProfileClaim::Error) {
    Tell("couldn't lock " + what + ", so it wasn't opened.");
    return true;
  }
  return false;
}

}  // namespace

namespace qi {

void Notify(const std::string& title, const std::string& body) {
  setenv("QI_N_TITLE", title.c_str(), 1);
  setenv("QI_N_BODY", body.c_str(), 1);
  if (std::system("notify-send -a Qi \"$QI_N_TITLE\" \"$QI_N_BODY\" 2>/dev/null") != 0) {}
}

void Tell(const std::string& msg) {
  std::cerr << "qi: " << msg << "\n";
  if (!isatty(2)) Notify("Qi", msg);
}

}  // namespace qi

static int RunBrowser(int argc, char* argv[], const CefMainArgs& main_args,
                      CefRefPtr<CefApp> app);

// Zygote children run with --change-stack-guard-on-fork, so main() must not
// use a stack canary across CefExecuteProcess().
__attribute__((no_stack_protector)) int main(int argc, char* argv[]) {
  CefMainArgs main_args(argc, argv);
  CefRefPtr<CefApp> app = CreateApp();

  int code = CefExecuteProcess(main_args, app, nullptr);
  if (code >= 0) {
    app = nullptr;
    std::exit(code);
  }
  return RunBrowser(argc, argv, main_args, app);
}

static int RunBrowser(int argc, char* argv[], const CefMainArgs& main_args,
                      CefRefPtr<CefApp> app) {
  MigrateLegacyDirs();

  CefRefPtr<CefCommandLine> cl = CefCommandLine::CreateCommandLine();
  cl->InitFromArgv(argc, argv);

  if (cl->HasSwitch("version")) {
    std::cout << "qi 2.1.0 (CEF " << CEF_VERSION << ")\n";
    return 0;
  }
  if (cl->HasSwitch("theme")) {
    const OmarchyTheme& t = CurrentTheme();
    std::cout << "Theme: " << t.name << " (" << (t.dark ? "dark" : "light") << ")\n"
              << "Source: " << t.source << "\n"
              << "Font: " << t.font << "\n";
    for (const auto& [k, v] : t.colors) {
      std::cout << "  " << k << " = " << v << "\n";
    }
    return 0;
  }
  if (cl->HasSwitch("apply-startup-prefs")) {
    return ApplyStartupPrefFile(cl->GetSwitchValue("apply-startup-prefs")) ? 0 : 1;
  }
  if (cl->HasSwitch("list-acps")) {
    for (const auto& h : DiscoverAcpHarnesses(CurrentConfig())) {
      std::cout << (h.installed ? "installed" : "missing  ") << "\t" << h.id << "\t" << h.name
                << "\t" << h.command_display
                << (h.source_path.empty() ? "" : "\t" + h.source_path) << "\n";
    }
    return 0;
  }
  if (cl->HasSwitch("probe-acp")) {
    std::string id = cl->GetSwitchValue("probe-acp").ToString();
    auto list = DiscoverAcpHarnesses(CurrentConfig());
    AcpHarness target;
    for (const auto& h : list) {
      if (h.id == id || (id.empty() && h.installed)) {
        target = h;
        break;
      }
    }
    if (target.id.empty()) {
      std::cerr << "qi: unknown ACP harness: " << id << "\n";
      return 2;
    }
    AcpManager mgr("", HomeDir());
    std::string err;
    mgr.ConnectSync(target, "", "", &err);
    std::cout << AcpSessionStateToJson(mgr.SessionSnapshot()) << "\n";
    mgr.Shutdown();
    return 0;
  }
  if (cl->HasSwitch("list-profiles")) {
    for (auto& r : KnownRoots()) {
      std::cout << r.label << "  " << r.dir << "\n";
      SetActiveRoot(r, r.dir);
      for (auto& p : ProfilesIn(r)) {
        std::cout << "  " << p.dir << "\t" << p.name
                  << (p.gaia_name.empty() ? "" : "\t" + p.gaia_name) << "\n";
      }
    }
    return 0;
  }

  // Pick Chrome/Chromium root
  ChromeRoot root;
  if (cl->HasSwitch("browser")) {
    root = RootById(cl->GetSwitchValue("browser"));
    if (root.id.empty()) {
      Tell("unknown --browser (use chromium, google-chrome, google-chrome-beta, brave, or qi)");
      return 2;
    }
  } else if (cl->HasSwitch("user-data-dir")) {
    root = {"custom", "Chrome", AbsolutePath(cl->GetSwitchValue("user-data-dir")), ""};
  } else {
    root = KnownRoots().front();
  }

  // Safety first: never corrupt a live Chrome profile.
  // If another browser holds SingletonLock on root.dir, seamlessly fall back
  // to a safe snapshot copy unless --strict-live was explicitly requested.
  std::string data_dir = root.dir;
  bool snapshot = cl->HasSwitch("snapshot");
  std::string snapshot_reason;
  const bool strict_live = cl->HasSwitch("strict-live");
  bool owns_profile = false;

  if (snapshot && root.id == "qi") {
    Tell("--snapshot does not apply to Qi's own profile.");
    return 2;
  }

  if (root.id != "qi" && !snapshot && !LockHeldByQi(root.dir)) {
    std::string holder = LiveLockHolder(root.dir);
    if (!holder.empty()) {
      if (strict_live) {
        Tell(root.label + " is open (" + holder + "). Quit it first or run with --snapshot.");
        return 3;
      }
      // Seamless automatic snapshot so Qi works out of the box even while Chromium is open!
      snapshot = true;
      snapshot_reason = root.label + " is open (" + holder + "), running a safe profile snapshot";
      std::cerr << "qi: " << snapshot_reason << "\n";
    }
  }

  if (root.id == "qi") {
    if (!LockHeldByQi(root.dir)) {
      std::string holder = LiveLockHolder(root.dir);
      if (!holder.empty()) {
        Tell("Qi is open on this profile (" + holder + ").");
        return 3;
      }
      ProfileClaim claim = ClaimProfile(root.dir);
      if (ClaimDenied(claim, root.dir, "Qi's profile")) return 4;
      if (claim == ProfileClaim::Owner) {
        MakeDirs(root.dir);
        owns_profile = true;
      }
    }
  } else if (snapshot) {
    data_dir = SnapshotDirFor(root);
    SetSnapshotMode(true, snapshot_reason.empty() ? "Snapshot of " + root.label : snapshot_reason);
    if (!LockHeldByQi(data_dir)) {
      std::string holder = LiveLockHolder(data_dir);
      if (!holder.empty()) {
        Tell("a snapshot of " + root.label + " is already open (" + holder + ").");
        return 3;
      }
      ProfileClaim claim = ClaimProfile(data_dir);
      if (ClaimDenied(claim, data_dir, "the snapshot")) return 4;
      if (claim == ProfileClaim::Owner) {
        if (SnapshotClobbersSource(root.dir, data_dir)) {
          ReleaseProfileClaim();
          Tell("the snapshot would delete " + root.dir);
          return 4;
        }
        const bool reuse =
            cl->HasSwitch("keep-snapshot") && SnapshotCanReuse(data_dir, root.dir);
        if (!reuse) {
          std::error_code ec;
          std::filesystem::remove_all(data_dir, ec);
          std::string err;
          if (!CopyUserDataDir(root.dir, data_dir, &err)) {
            std::filesystem::remove_all(data_dir, ec);
            ReleaseProfileClaim();
            Tell("couldn't copy " + root.dir + ": " + err);
            return 4;
          }
          if (!WriteSnapshotMarker(data_dir, root.dir, root.label)) {
            std::filesystem::remove_all(data_dir, ec);
            ReleaseProfileClaim();
            Tell("couldn't mark snapshot of " + root.dir);
            return 4;
          }
        }
        owns_profile = true;
      }
    }
  } else if (!LockHeldByQi(root.dir)) {
    ProfileClaim claim = ClaimProfile(root.dir);
    if (ClaimDenied(claim, root.dir, root.dir)) return 4;
    if (claim == ProfileClaim::Owner) {
      if (root.id == "custom" && !MakeDirs(root.dir)) {
        ReleaseProfileClaim();
        Tell("couldn't create " + root.dir);
        return 4;
      }
      if (!cl->HasSwitch("no-backup")) {
        std::string err;
        std::string backup = BackupUserDataDir(root, &err);
        if (backup.empty()) {
          ReleaseProfileClaim();
          Tell("couldn't back up " + root.dir + " (" + err + "), so it wasn't opened.");
          return 4;
        }
        std::cerr << "qi: profile backup saved at " << backup << "\n";
      }
      owns_profile = true;
    }
  }

  SetActiveRoot(root, data_dir);

  std::string startup;
  for (const char* key : {"profile-directory", "profile"}) {
    if (startup.empty() && cl->HasSwitch(key))
      startup = ResolveProfileDir(cl->GetSwitchValue(key));
  }
  if (startup.empty() && cl->HasSwitch("space"))
    startup = ResolveSpaceSwitch(cl->GetSwitchValue("space"));
  if (startup.empty()) startup = LastUsedProfile(data_dir);
  SetStartupProfile(startup);

  if (owns_profile) {
    if (!RememberStartupPrefs(data_dir) || !HoldBrowserSessions(data_dir)) {
      DiscardStartupPrefs();
      ReleaseBrowserSessions(data_dir);
      ReleaseProfileClaim();
      Tell("couldn't set Chrome's session aside, so the profile wasn't opened.");
      return 4;
    }
  }

  const std::string last_version_path = data_dir + "/Last Version";
  const std::string last_version = ReadAll(last_version_path);

  const OmarchyTheme& theme = CurrentTheme();
  CefSettings settings;
  CefString(&settings.root_cache_path) = data_dir;
  CefString(&settings.cache_path) = data_dir + "/" + startup;
  settings.persist_session_cookies = true;
  settings.background_color = theme.Argb("background", 0xFF1A1B26u);
  MakeDirs(StateDir());
  CefString(&settings.log_file) = StateDir() + "/cef.log";
  settings.log_severity = LOGSEVERITY_WARNING;

  if (!CefInitialize(main_args, settings, app, nullptr)) {
    if (owns_profile) {
      DiscardStartupPrefs();
      ReleaseBrowserSessions(data_dir);
      ReleaseProfileClaim();
    }
    return CefGetExitCode();
  }

  // Reclaim SIGTERM before Chrome's shutdown path can force-close a Chrome
  // view and abort. A caught signal keeps the session file and skips the
  // clean-exit marker so the next launch can restore every window.
  Workspace::InstallCrashHandlers();

  CefRunMessageLoop();

  StopThemeWatcher();
  ShutdownShellSystem();

  if (owns_profile) {
    RestoreOpenStartupPrefs();
    RestoreStartupPrefsOnDisk();
    ReleaseBrowserSessions(data_dir);
  }
  CefShutdown();
  if (owns_profile) ReleaseProfileClaim();

  if (!snapshot && !last_version.empty() && ReadAll(last_version_path) != last_version) {
    std::ofstream(last_version_path) << last_version;
  }
  return 0;
}
