// Qi: Arc-inspired browser for Omarchy / Hyprland on CEF 158 Chrome Runtime.
// Opens real Chrome/Chromium profiles safely (auto-backup when live, seamless
// automatic snapshot fallback when Chromium is currently open).
#include "acp.h"
#include "config.h"
#include "keyring_dbus.h"
#include "profile_compat.h"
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
#include <vector>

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

ProfileCryptoInfo InspectRootCrypto(const ChromeRoot& root, const std::string& primary_profile) {
  if (IsFlatpakOrSnapPath(root.dir)) {
    ProfileCryptoInfo info;
    info.is_sandboxed_path = true;
    return info;
  }
  ProfileCryptoInfo info = InspectProfileCrypto(root.dir, primary_profile, CHROME_VERSION_MAJOR);
  if (info.has_v11 || info.is_portal_isolated() || info.schema_too_new) return info;
  int checked = 0;
  for (const auto& p : ProfilesIn(root)) {
    if (p.dir == primary_profile) continue;
    if (++checked > 3) break;
    ProfileCryptoInfo extra = InspectProfileCrypto(root.dir, p.dir, CHROME_VERSION_MAJOR);
    info.has_cookies_db = info.has_cookies_db || extra.has_cookies_db;
    info.has_login_db = info.has_login_db || extra.has_login_db;
    info.has_v10 = info.has_v10 || extra.has_v10;
    info.has_v11 = info.has_v11 || extra.has_v11;
    info.has_portal_prefix = info.has_portal_prefix || extra.has_portal_prefix;
    info.has_portal_token = info.has_portal_token || extra.has_portal_token;
    info.schema_too_new = info.schema_too_new || extra.schema_too_new;
    info.unknown = info.unknown || extra.unknown;
    if (extra.cookie_last_compatible_version > info.cookie_last_compatible_version) {
      info.cookie_last_compatible_version = extra.cookie_last_compatible_version;
    }
    if (info.has_v11 || info.is_portal_isolated() || info.schema_too_new) break;
  }
  return info;
}

std::string AvailableProfilesText(const ChromeRoot& root) {
  std::ostringstream ss;
  auto list = ProfilesIn(root);
  for (size_t i = 0; i < list.size(); ++i) {
    if (i) ss << ", ";
    ss << list[i].dir;
    if (!list[i].name.empty() && list[i].name != list[i].dir) {
      ss << " (" << list[i].name << ")";
    }
  }
  return ss.str();
}

void MaybeMigrateLegacyWorkspace(const ChromeRoot& active_root) {
  const std::string target_ws_dir = WorkspaceDirForRoot(StateDir(), active_root.id, active_root.dir);
  SetWorkspaceStateDir(target_ws_dir);
  if (!Exists(StateDir() + "/workspace.json")) return;

  std::vector<std::string> dirs;
  for (const auto& p : ProfilesIn(active_root)) dirs.push_back(p.dir);
  auto roots = KnownRoots();
  const bool is_fallback = !roots.empty() && roots.front().id == active_root.id &&
                           CanonicalPathStr(roots.front().dir) == CanonicalPathStr(active_root.dir);
  MigrateLegacyWorkspaceIfNeeded(StateDir(), target_ws_dir, dirs, is_fallback);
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
    const bool as_json = cl->HasSwitch("json");
    const char* desk_env = std::getenv("XDG_CURRENT_DESKTOP");
    const std::string desktop = desk_env ? desk_env : "";
    auto roots = KnownRoots();
    if (as_json) std::cout << "[";
    for (size_t ri = 0; ri < roots.size(); ++ri) {
      auto& r = roots[ri];
      SetActiveRoot(r, r.dir);
      auto profs = ProfilesIn(r);
      const std::string probe_prof = profs.empty() ? "Default" : profs.front().dir;
      ProfileCryptoInfo crypto = (r.id == "qi") ? ProfileCryptoInfo{} : InspectRootCrypto(r, probe_prof);
      std::string fstore = ExtractPasswordStoreFromFlagsFile(r.flags_file);
      KeyringIdentity kid = KeyringIdentityForRoot(r.id, r.dir, "");
      KeyringProbeResult kprobe =
          (r.id == "qi") ? KeyringProbeResult{} : ProbeKeyringStatus(kid.app_name, 300);
      LaunchDecision dec = DecideProfileLaunch(
          r.id, r.label, r.dir, "", fstore, "", desktop, crypto, kprobe, false);
      std::string holder = LiveLockHolder(r.dir);
      const bool will_snapshot = !holder.empty() || dec.force_snapshot;
      if (as_json) {
        if (ri) std::cout << ",";
        std::cout << "{\"id\":\"" << JsonEscape(r.id)
                  << "\",\"label\":\"" << JsonEscape(r.label)
                  << "\",\"dir\":\"" << JsonEscape(r.dir)
                  << "\",\"store\":\"" << JsonEscape(dec.effective_password_store.empty() ? "default" : dec.effective_password_store)
                  << "\",\"keyring_app\":\"" << JsonEscape(dec.keyring.app_name)
                  << "\",\"keyring_status\":\"" << JsonEscape(dec.keyring_status)
                  << "\",\"portal_isolated\":" << (crypto.is_portal_isolated() ? "true" : "false")
                  << ",\"force_snapshot\":" << (will_snapshot ? "true" : "false")
                  << ",\"force_snapshot_reason\":\""
                  << JsonEscape(!holder.empty() ? ("In use by " + holder) : dec.force_snapshot_reason)
                  << "\",\"lock_holder\":\"" << JsonEscape(holder)
                  << "\",\"profiles\":[";
        for (size_t pi = 0; pi < profs.size(); ++pi) {
          if (pi) std::cout << ",";
          std::cout << "{\"dir\":\"" << JsonEscape(profs[pi].dir)
                    << "\",\"name\":\"" << JsonEscape(profs[pi].name)
                    << "\",\"gaia_name\":\"" << JsonEscape(profs[pi].gaia_name) << "\"}";
        }
        std::cout << "]}";
      } else {
        std::cout << r.label << "  " << r.dir << "  [" << dec.summary_line;
        if (!holder.empty()) std::cout << ", in use by " << holder << " -> snapshot";
        else if (dec.force_snapshot) std::cout << " -> snapshot";
        std::cout << "]\n";
        for (auto& p : profs) {
          std::cout << "  " << p.dir << "\t" << p.name
                    << (p.gaia_name.empty() ? "" : "\t" + p.gaia_name) << "\n";
        }
      }
    }
    if (as_json) std::cout << "]\n";
    return 0;
  }

  // Pick Chrome/Chromium root
  ChromeRoot root;
  if (cl->HasSwitch("browser")) {
    root = RootById(cl->GetSwitchValue("browser"));
    if (root.id.empty()) {
      Tell("unknown --browser (use chromium, google-chrome/chrome, google-chrome-beta, brave, vivaldi, google-chrome-flatpak, brave-flatpak, vivaldi-flatpak, chromium-snap, or qi)");
      return 2;
    }
  } else if (cl->HasSwitch("user-data-dir")) {
    root = {"custom", "Chrome", AbsolutePath(cl->GetSwitchValue("user-data-dir")), ""};
  } else {
    root = KnownRoots().front();
  }

  // Scope workspace state per browser root (keyed on canonical root.dir, so live
  // and snapshot share Spaces while distinct browser roots never collide).
  SetActiveRoot(root, root.dir);
  MaybeMigrateLegacyWorkspace(root);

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

  // If Qi already owns a snapshot of this root and --strict-live wasn't asked,
  // reuse that running Qi snapshot instance immediately without re-probing.
  const bool qi_holds_live = LockHeldByQi(root.dir);
  const bool qi_holds_snap = (root.id != "qi") && LockHeldByQi(SnapshotDirFor(root));
  if (!snapshot && !strict_live && !qi_holds_live && qi_holds_snap) {
    snapshot = true;
  }

  if (root.id != "qi" && !snapshot && !qi_holds_live) {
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

  // Pre-flight crypto and keyring compatibility check (skipped for Qi's own root
  // and secondary relaunches to keep handoffs instant).
  LaunchDecision launch_decision;
  bool preflight_ran = false;
  auto run_preflight = [&](bool current_snapshot) {
    std::string probe_prof;
    for (const char* key : {"profile-directory", "profile"}) {
      if (probe_prof.empty() && cl->HasSwitch(key)) {
        probe_prof = ResolveProfileDir(cl->GetSwitchValue(key));
      }
    }
    if (probe_prof.empty()) probe_prof = LastUsedProfile(root.dir);

    const std::string cli_store =
        cl->HasSwitch("password-store") ? cl->GetSwitchValue("password-store").ToString() : "";
    const std::string flags_store = ExtractPasswordStoreFromFlagsFile(root.flags_file);
    std::string keyring_override;
    for (const char* k : {"keyring-app", "keyring"}) {
      if (keyring_override.empty() && cl->HasSwitch(k)) {
        keyring_override = cl->GetSwitchValue(k).ToString();
      }
    }
    const char* desk_env = std::getenv("XDG_CURRENT_DESKTOP");
    const std::string desktop = desk_env ? desk_env : "";

    ProfileCryptoInfo crypto = InspectRootCrypto(root, probe_prof);
    KeyringIdentity kid = KeyringIdentityForRoot(root.id, root.dir, keyring_override);
    KeyringProbeResult kprobe;
    if (crypto.has_v11 || kid.needs_remap() || DesktopDefaultStore(desktop) != "basic" ||
        (!cli_store.empty() && cli_store != "basic") ||
        (!flags_store.empty() && flags_store != "basic")) {
      kprobe = ProbeKeyringStatus(kid.app_name, 300);
    }

    LaunchDecision dec = DecideProfileLaunch(
        root.id, root.label, root.dir, cli_store, flags_store, keyring_override, desktop,
        crypto, kprobe, current_snapshot);
    preflight_ran = true;
    return dec;
  };

  const bool already_running_in_qi = qi_holds_live || qi_holds_snap;
  if (root.id != "qi" && !already_running_in_qi) {
    launch_decision = run_preflight(snapshot);
    if (!snapshot && launch_decision.force_snapshot) {
      if (strict_live) {
        Tell(launch_decision.force_snapshot_reason + " (--strict-live refused to open live).");
        return 3;
      }
      snapshot = true;
      snapshot_reason = launch_decision.force_snapshot_reason;
      std::cerr << "qi: " << snapshot_reason << "\n";
      launch_decision = run_preflight(true);
    }
    SetLaunchDecision(launch_decision);
    std::cerr << "qi: " << root.label << " (" << (snapshot ? "snapshot" : "live") << "): "
              << launch_decision.summary_line << "\n";
  } else {
    SetLaunchDecision(launch_decision);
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
          if (!CopyUserDataDir(root.dir, data_dir, &err, true)) {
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
        std::string backup = BackupUserDataDir(root, &err, CEF_VERSION);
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

  // Handle TOCTOU race where the earlier Qi process exited between the fast-path
  // lock check and ClaimProfile(): ensure preflight always runs before owning a profile.
  if (owns_profile && root.id != "qi" && !preflight_ran) {
    launch_decision = run_preflight(snapshot);
    if (!snapshot && launch_decision.force_snapshot) {
      ReleaseProfileClaim();
      Tell(launch_decision.force_snapshot_reason + " (relaunch Qi to open a safe snapshot).");
      return 3;
    }
    SetLaunchDecision(launch_decision);
    std::cerr << "qi: " << root.label << " (" << (snapshot ? "snapshot" : "live") << "): "
              << launch_decision.summary_line << "\n";
  }

  SetActiveRoot(root, data_dir);

  std::string startup;
  std::string requested_profile;
  for (const char* key : {"profile-directory", "profile"}) {
    if (requested_profile.empty() && cl->HasSwitch(key)) {
      requested_profile = cl->GetSwitchValue(key).ToString();
      startup = ResolveProfileDir(requested_profile);
    }
  }
  if (startup.empty() && cl->HasSwitch("space"))
    startup = ResolveSpaceSwitch(cl->GetSwitchValue("space"));
  if (startup.empty()) {
    startup = LastUsedProfile(data_dir);
    if (!requested_profile.empty()) {
      Tell("profile '" + requested_profile + "' not found in " + root.label +
           " (available: " + AvailableProfilesText(root) + "); opening " + startup);
    }
  }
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

  RememberLastVersion(data_dir, snapshot);

  // Activate strictly read-only keyring identity mapping ONLY in the browser
  // process after CefExecuteProcess() < 0 and only when opening a foreign root
  // with a keyring-backed password store.
  if (launch_decision.activate_keyring_shim) {
    qi_keyring_configure(launch_decision.keyring.app_name.c_str(),
                         launch_decision.keyring.key_name.c_str(),
                         launch_decision.keyring.kwallet_folder.c_str());
  } else {
    qi_keyring_configure(nullptr, nullptr, nullptr);
  }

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
    qi_keyring_configure(nullptr, nullptr, nullptr);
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
  RestoreLastVersion();
  if (owns_profile) ReleaseProfileClaim();
  return 0;
}
