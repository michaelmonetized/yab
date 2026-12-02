// Runtime Omarchy theme manager: live inotify watcher + CEF RequestContext tinting.
#include "theme.h"
#include "qi.h"

#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <atomic>
#include <iostream>
#include <mutex>
#include <thread>

#include "include/cef_task.h"
#include "include/cef_values.h"

namespace qi {
namespace {

std::mutex g_theme_mu;
OmarchyTheme g_theme;
bool g_theme_loaded = false;

std::atomic<bool> g_watch_stop{false};
std::thread g_watch_thread;

class ThemeNotifyTask : public CefTask {
 public:
  explicit ThemeNotifyTask(std::function<void()> cb) : cb_(std::move(cb)) {}
  void Execute() override {
    if (cb_) cb_();
  }
 private:
  std::function<void()> cb_;
  IMPLEMENT_REFCOUNTING(ThemeNotifyTask);
};

}  // namespace

const OmarchyTheme& CurrentTheme() {
  std::lock_guard<std::mutex> lock(g_theme_mu);
  if (!g_theme_loaded) {
    g_theme = LoadActiveTheme();
    g_theme_loaded = true;
  }
  return g_theme;
}

bool ReloadThemeIfChanged() {
  OmarchyTheme fresh = LoadActiveTheme();
  std::lock_guard<std::mutex> lock(g_theme_mu);
  if (g_theme_loaded &&
      fresh.name == g_theme.name &&
      fresh.font == g_theme.font &&
      fresh.dark == g_theme.dark &&
      fresh.colors == g_theme.colors) {
    return false;
  }
  g_theme = std::move(fresh);
  g_theme_loaded = true;
  return true;
}

void ApplyTheme(CefRefPtr<CefRequestContext> ctx) {
  if (!ctx) return;
  const OmarchyTheme& t = CurrentTheme();
  uint32_t accent = t.Argb("accent", 0xFF7AA2F7u);
  ctx->SetChromeColorScheme(
      t.dark ? CEF_COLOR_VARIANT_DARK : CEF_COLOR_VARIANT_LIGHT, accent);
  ctx->SetChromeColorScheme(CEF_COLOR_VARIANT_TONAL_SPOT, accent);

  // Keep unpacked extensions enabled (Chrome style disables them with bit 24
  // when developer mode is off).
  if (ctx->CanSetPreference("extensions.ui.developer_mode")) {
    CefString error;
    auto on = CefValue::Create();
    on->SetBool(true);
    if (!ctx->SetPreference("extensions.ui.developer_mode", on, error)) {
      std::cerr << "qi: couldn't enable extension developer mode: " << error.ToString() << "\n";
    }
  }
}

void StartThemeWatcher(std::function<void()> on_changed) {
  if (g_watch_thread.joinable()) return;
  g_watch_stop.store(false);

  g_watch_thread = std::thread([cb = std::move(on_changed)]() {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    auto arm_watches = [&](int ifd) {
      if (ifd < 0) return;
      for (const auto& dir : ThemeWatchDirs()) {
        inotify_add_watch(ifd, dir.c_str(),
                          IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE |
                              IN_ATTRIB | IN_MOVE_SELF);
      }
    };
    arm_watches(fd);

    char buf[4096];
    while (!g_watch_stop.load()) {
      bool triggered = false;
      if (fd >= 0) {
        struct pollfd pfd{fd, POLLIN, 0};
        int rc = poll(&pfd, 1, 2500);
        if (rc > 0 && (pfd.revents & POLLIN)) {
          while (read(fd, buf, sizeof(buf)) > 0) {}
          triggered = true;
          // Re-arm in case Omarchy swapped the directory via atomic rename.
          arm_watches(fd);
        }
      } else {
        usleep(2500 * 1000);
      }

      if (g_watch_stop.load()) break;
      if (triggered) usleep(80 * 1000);  // debounce atomic theme swap
      if (ReloadThemeIfChanged() && cb) {
        CefPostTask(TID_UI, new ThemeNotifyTask(cb));
      }
    }
    if (fd >= 0) close(fd);
  });
}

void StopThemeWatcher() {
  g_watch_stop.store(true);
  if (g_watch_thread.joinable()) g_watch_thread.join();
}

}  // namespace qi
