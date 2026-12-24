#include "shortcuts.h"
#include "theme.h"

#include <sstream>

namespace qi {
namespace {

// Windows Virtual-Key codes used by CEF (never mix ASCII punctuation codes,
// which collide with VKEY_LWIN='[', VKEY_RWIN='\\', VKEY_APPS=']', VKEY_INSERT='-').
constexpr int kVkBack = 0x08;
constexpr int kVkTab = 0x09;
constexpr int kVkEnd = 0x23;
constexpr int kVkHome = 0x24;
constexpr int kVkLeft = 0x25;
constexpr int kVkUp = 0x26;
constexpr int kVkRight = 0x27;
constexpr int kVkDown = 0x28;
constexpr int kVkPageUp = 0x21;
constexpr int kVkPageDown = 0x22;
constexpr int kVkInsert = 0x2D;
constexpr int kVkDelete = 0x2E;
constexpr int kVkF4 = 0x73;
constexpr int kVkF5 = 0x74;
constexpr int kVkF6 = 0x75;
constexpr int kVkF11 = 0x7A;
constexpr int kVkF12 = 0x7B;
constexpr int kVkOemPlus = 0xBB;      // = / +
constexpr int kVkOemMinus = 0xBD;     // - / _
constexpr int kVkOemPeriod = 0xBE;    // . / >
constexpr int kVkOem4 = 0xDB;         // [ / {
constexpr int kVkOem5 = 0xDC;         // \ / | (US)
constexpr int kVkOem6 = 0xDD;         // ] / }
constexpr int kVkOem102 = 0xE2;       // \ / | (ISO)

}  // namespace

const std::vector<ShortcutDef>& AllShortcutBindings() {
  static const std::vector<ShortcutDef> kBindings = {
      // ---- Function keys (no modifiers) ----
      {kVkF6, false, false, false, false, "focus-address", "Focus Address Bar", "Super+L",
       "address url bar", true},
      {kVkF11, false, false, false, false, "fullscreen", "Toggle Fullscreen", "F11",
       "screen", true},
      {kVkF12, false, false, false, false, "devtools", "Toggle Developer Tools", "Super+Shift+I",
       "inspect console", true},

      // ---- Super+Alt+Shift chords ----
      {'C', true, false, true, true, "copy-url-markdown", "Copy URL as Markdown",
       "Super+Alt+Shift+C", "clipboard markdown link", true},
      {'0', true, false, true, true, "zoom-reset", "Reset Zoom", "Super+Alt+Shift+0",
       "zoom default 100", true},

      // ---- Super+Alt chords ----
      {'J', true, false, true, false, "next-tab", "Next Tab", "Super+Alt+J",
       "tab down cycle", true},
      {'K', true, false, true, false, "prev-tab", "Previous Tab", "Super+Alt+K",
       "tab up cycle", true},
      {kVkDown, true, false, true, false, "next-tab", "Next Tab", "Super+Alt+J",
       "tab down cycle", true},
      {kVkUp, true, false, true, false, "prev-tab", "Previous Tab", "Super+Alt+K",
       "tab up cycle", true},
      {'H', true, false, true, false, "open-history", "Open History", "Super+H",
       "library", true},
      {'R', true, false, true, false, "toggle-reader", "Toggle Reading Mode", "Super+Alt+R",
       "reader article", true},
      {'B', true, false, true, false, "open-bookmarks", "Open Bookmarks", "Super+Alt+B",
       "library", true},
      {'T', true, false, true, false, "duplicate-tab", "Duplicate Current Tab", "Super+Alt+T",
       "clone tab", true},
      {'N', true, false, true, false, "new-space", "New Space", "Super+Alt+N",
       "space workspace", true},
      {kVkLeft, true, false, true, false, "prev-space", "Previous Space", "Super+Alt+Left",
       "space workspace", true},
      {kVkRight, true, false, true, false, "next-space", "Next Space", "Super+Alt+Right",
       "space workspace", true},

      // ---- Super+Shift chords ----
      {'T', true, false, false, true, "reopen-tab", "Reopen Closed Tab", "Super+Shift+T",
       "undo close", true},
      {'R', true, false, false, true, "reload-hard", "Hard Reload (Bypass Cache)", "Super+Shift+R",
       "refresh", true},
      {'N', true, false, false, true, "private-window", "New Private Window", "Super+Shift+N",
       "incognito", true},
      {'W', true, false, false, true, "close-window", "Close Window", "Super+Shift+W",
       "window close", true},
      {'D', true, false, false, true, "pin-tab", "Pin / Unpin Current Tab", "Super+Shift+D",
       "pin tab", true},
      {'C', true, false, false, true, "copy-url", "Copy Current URL", "Super+Shift+C",
       "clipboard link", true},
      {'E', true, false, false, true, "toggle-ext-bar", "Toggle Chrome Extensions Bar (LastPass)",
       "Super+Shift+E", "extensions lastpass toolbar", true},
      {'O', true, false, false, true, "open-downloads", "Open Downloads", "Super+Shift+O",
       "library files", true},
      {'B', true, false, false, true, "cycle-sidebar", "Cycle Sidebar (Full / Icons / Hidden)",
       "Super+Shift+B", "compact rail", true},
      {'S', true, false, false, true, "split-toggle", "Toggle Split View", "Super+Shift+S",
       "side by side", true},
      {'H', true, false, false, true, "start-zap", "Hide Element on Page (Boost Zap)",
       "Super+Shift+H", "zap block hide", true},
      {'A', true, false, false, true, "toggle-agent", "Toggle AI Agent Panel", "Super+Shift+A",
       "ai chat assistant acp harness model", true},
      {'M', true, false, false, true, "open-profiles", "Switch Chrome Profile", "Super+Shift+M",
       "profiles account", true},
      {'X', true, false, false, true, "open-extensions", "Manage Chrome Extensions",
       "Super+Shift+X", "chrome://extensions", true},
      {'Y', true, false, false, true, "open-archive", "Open Archived Tabs", "Super+Shift+Y",
       "library archive", true},
      {'J', true, false, false, true, "find-prev", "Find Previous Match", "Super+Shift+J",
       "search previous", true},
      {'I', true, false, false, true, "devtools", "Toggle Developer Tools", "Super+Shift+I",
       "inspect console", true},

      // ---- Plain Super chords ----
      {'L', true, false, false, false, "focus-address", "Focus Address Bar", "Super+L",
       "address url bar", true},
      {'T', true, false, false, false, "new-tab", "New Tab", "Super+T",
       "open tab", true},
      {'K', true, false, false, false, "open-actions", "Command Bar (Actions)", "Super+K",
       "commands actions palette", true},
      {'W', true, false, false, false, "close-tab", "Close Tab / Peek", "Super+W",
       "close tab", true},
      {'Q', true, false, false, false, "close-window", "Close Window", "Super+Q",
       "close window", true},
      {'R', true, false, false, false, "reload", "Reload Page", "Super+R",
       "refresh", true},
      {'N', true, false, false, false, "new-window", "New Window", "Super+N",
       "window", true},
      {'M', true, false, false, false, "mute-tab", "Mute / Unmute Current Tab", "Super+M",
       "audio sound", true},
      {'H', true, false, false, false, "open-history", "Open History", "Super+H",
       "library", true},
      {'F', true, false, false, false, "find-in-page", "Find in Page", "Super+F",
       "search text", true},
      {'J', true, false, false, false, "find-next", "Find Next Match", "Super+J",
       "search next", true},
      {'D', true, false, false, false, "toggle-favorite", "Add / Remove Favorite", "Super+D",
       "bookmark star favorite", true},
      {'P', true, false, false, false, "print", "Print Page", "Super+P",
       "pdf", true},
      {'S', true, false, false, false, "toggle-sidebar", "Toggle Sidebar", "Super+S",
       "sidebar hide pin", true},
      {'U', true, false, false, false, "view-source", "View Page Source", "Super+U",
       "html", true},
      {kVkOemPeriod, true, false, false, false, "open-settings", "Open Settings", "Super+.",
       "preferences config", true},
      {kVkOem4, true, false, false, false, "nav-back", "Back", "Super+Delete / Super+[",
       "history back", true},
      {kVkDelete, true, false, false, false, "nav-back", "Back", "Super+Delete / Super+[",
       "history back", false},
      {kVkBack, true, false, false, false, "nav-back", "Back", "Super+Delete / Super+[",
       "history back", false},
      {kVkOem5, true, false, false, false, "nav-forward", "Forward", "Super+\\ / Super+]",
       "history forward", true},
      {kVkOem102, true, false, false, false, "nav-forward", "Forward", "Super+\\ / Super+]",
       "history forward", true},
      {kVkOem6, true, false, false, false, "nav-forward", "Forward", "Super+\\ / Super+]",
       "history forward", true},
      {kVkOemPlus, true, false, false, false, "zoom-in", "Zoom In", "Super+=",
       "zoom", true},
      {kVkOemMinus, true, false, false, false, "zoom-out", "Zoom Out", "Super+-",
       "zoom", true},
      {'1', true, false, false, false, "tab-1", "Tab 1", "Super+1", "", true},
      {'2', true, false, false, false, "tab-2", "Tab 2", "Super+2", "", true},
      {'3', true, false, false, false, "tab-3", "Tab 3", "Super+3", "", true},
      {'4', true, false, false, false, "tab-4", "Tab 4", "Super+4", "", true},
      {'5', true, false, false, false, "tab-5", "Tab 5", "Super+5", "", true},
      {'6', true, false, false, false, "tab-6", "Tab 6", "Super+6", "", true},
      {'7', true, false, false, false, "tab-7", "Tab 7", "Super+7", "", true},
      {'8', true, false, false, false, "tab-8", "Tab 8", "Super+8", "", true},
      {'9', true, false, false, false, "tab-9", "Tab 9", "Super+9", "", true},
  };
  return kBindings;
}

const std::vector<UiShortcutRow>& AllUiShortcuts() {
  static const std::vector<UiShortcutRow> kRows = {
      {"focus-address", "Address / Command Bar", "Super+L / F6", "address url bar", true, false},
      {"new-tab", "New Tab", "Super+T", "open tab", true, true},
      {"open-actions", "Actions & Commands", "Super+K", "commands actions palette", true, false},
      {"toggle-sidebar", "Toggle Sidebar", "Super+S", "sidebar hide pin", true, true},
      {"cycle-sidebar", "Cycle Sidebar (Full / Icons / Hidden)", "Super+Shift+B", "compact rail", true, true},
      {"toggle-ext-bar", "Toggle Chrome Extensions Bar (LastPass)", "Super+Shift+E", "extensions lastpass toolbar", true, true},
      {"link-peek", "Link Peek", "Shift+Click link", "peek modal", true, false},
      {"link-preview", "Link Preview Card", "Shift+Hover link", "preview card", true, false},
      {"split-toggle", "Toggle Split View", "Super+Shift+S", "side by side", true, true},
      {"toggle-reader", "Toggle Reading Mode", "Super+Alt+R", "reader article", true, true},
      {"start-zap", "Hide Element on Page (Boost Zap)", "Super+Shift+H", "zap block hide", true, true},
      {"toggle-agent", "Toggle AI Agent Panel", "Super+Shift+A", "ai chat assistant acp harness model", true, true},
      {"open-agent-settings", "Configure AI Agent (ACP)", "", "ai agent acp harness model effort settings", false, true},
      {"open-privacy-settings", "Privacy and Security Settings", "", "privacy security camera microphone notifications screen share permissions", false, true},
      {"close-tab", "Close Tab / Peek", "Super+W", "close tab", true, false},
      {"close-window", "Close Window", "Super+Q / Super+Shift+W", "window close", true, true},
      {"reopen-tab", "Reopen Closed Tab", "Super+Shift+T", "undo close", true, true},
      {"duplicate-tab", "Duplicate Current Tab", "Super+Alt+T", "clone tab", true, true},
      {"pin-tab", "Pin / Unpin Current Tab", "Super+Shift+D", "pin tab", true, true},
      {"toggle-favorite", "Add / Remove Favorite", "Super+D", "bookmark star favorite", true, true},
      {"mute-tab", "Mute / Unmute Current Tab", "Super+M", "audio sound", true, true},
      {"clear-today", "Clear Today's Tabs to Archive", "", "archive clean", false, true},
      {"copy-url", "Copy Current URL", "Super+Shift+C", "clipboard link", true, true},
      {"copy-url-markdown", "Copy URL as Markdown", "Super+Alt+Shift+C", "clipboard markdown link", true, true},
      {"next-prev-tab", "Next / Previous Tab", "Super+Alt+J / Super+Alt+K (or Up / Down)", "tab cycle up down", true, false},
      {"tab-numbers", "Tab 1..9 (9 = Last Tab)", "Super+1..9", "switch tab number", true, false},
      {"space-cycle", "Next / Previous Space", "Super+Alt+Right / Super+Alt+Left", "space workspace", true, false},
      {"new-space", "New Space", "Super+Alt+N", "space workspace", true, false},
      {"nav-history", "Back / Forward", "Super+Delete / Super+\\ (or Super+[ / Super+])", "history back forward", true, false},
      {"reload", "Reload Page", "Super+R", "refresh", true, true},
      {"reload-hard", "Hard Reload (Bypass Cache)", "Super+Shift+R", "refresh", true, true},
      {"find-in-page", "Find in Page", "Super+F", "search text", true, true},
      {"find-next", "Find Next Match", "Super+J", "search next", true, true},
      {"find-prev", "Find Previous Match", "Super+Shift+J", "search previous", true, true},
      {"open-history", "Open History", "Super+H", "library", true, true},
      {"open-downloads", "Open Downloads", "Super+Shift+O", "library files", true, true},
      {"open-bookmarks", "Open Bookmarks", "Super+Alt+B", "library", true, true},
      {"open-archive", "Open Archived Tabs", "Super+Shift+Y", "library archive", true, true},
      {"open-profiles", "Switch Chrome Profile", "Super+Shift+M", "profiles account", true, true},
      {"open-extensions", "Manage Chrome Extensions", "Super+Shift+X", "chrome://extensions", true, true},
      {"open-webstore", "Open Chrome Web Store", "", "install extensions", false, true},
      {"open-settings", "Open Settings", "Super+.", "preferences config", true, true},
      {"view-source", "View Page Source", "Super+U", "html", true, true},
      {"print", "Print Page", "Super+P", "pdf", true, true},
      {"devtools", "Toggle Developer Tools", "Super+Shift+I / F12", "inspect console", true, true},
      {"new-window", "New Window", "Super+N", "window", true, true},
      {"private-window", "New Private Window", "Super+Shift+N", "incognito", true, true},
      {"zoom", "Zoom In / Out / Reset", "Super+= / Super+- / Super+Alt+Shift+0", "zoom", true, false},
      {"fullscreen", "Toggle Fullscreen", "F11", "screen", true, true},
      {"quit", "Quit Qi", "", "exit close quit", false, true},
  };
  return kRows;
}

const ShortcutDef* MatchShortcut(int key,
                                 bool super,
                                 bool ctrl,
                                 bool alt,
                                 bool shift,
                                 bool focus_on_editable_field) {
  for (const auto& b : AllShortcutBindings()) {
    if (b.key == key && b.super == super && b.ctrl == ctrl && b.alt == alt && b.shift == shift) {
      if (focus_on_editable_field && !b.allow_in_editable) return nullptr;
      return &b;
    }
  }
  return nullptr;
}

bool IsReservedChromeCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift) {
  if (!ctrl || super || alt) return false;
  if (!shift) {
    switch (key) {
      case 'W':
      case kVkF4:
      case 'T':
      case 'N':
      case 'Q':
      case kVkTab:
      case kVkPageUp:
      case kVkPageDown:
        return true;
      default:
        return false;
    }
  }
  switch (key) {
    case 'N':
    case 'T':
    case 'W':
    case 'Q':
    case kVkTab:
      return true;
    default:
      return false;
  }
}

bool IsAllowedPageEditingCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift) {
  if (!ctrl || super || alt) return false;
  if (!shift) {
    switch (key) {
      case 'C':
      case 'V':
      case 'X':
      case 'A':
      case 'Z':
      case 'Y':
      case kVkLeft:
      case kVkRight:
      case kVkUp:
      case kVkDown:
      case kVkHome:
      case kVkEnd:
      case kVkBack:
      case kVkDelete:
      case kVkInsert:
        return true;
      default:
        return false;
    }
  }
  switch (key) {
    case 'Z':
    case 'V':
    case kVkLeft:
    case kVkRight:
    case kVkUp:
    case kVkDown:
    case kVkHome:
    case kVkEnd:
    case kVkBack:
    case kVkDelete:
    case kVkInsert:
      return true;
    default:
      return false;
  }
}

bool ShouldSwallowUnhandledCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift) {
  // Never interfere with Super chords or non-Ctrl events (e.g. Shift+Insert paste).
  if (super || !ctrl) return false;
  if (IsAllowedPageEditingCtrlChord(key, super, ctrl, alt, shift)) return false;
  return true;
}

std::string ShortcutLabelForAction(const std::string& action_id) {
  for (const auto& r : AllUiShortcuts()) {
    if (r.action_id == action_id) return r.keys;
  }
  return "";
}

std::string ShortcutsBootstrapJson() {
  std::ostringstream o;
  o << "[";
  bool first = true;
  for (const auto& r : AllUiShortcuts()) {
    if (!r.show_in_settings) continue;
    if (!first) o << ",";
    first = false;
    o << "{\"id\":\"" << JsonEscape(r.action_id)
      << "\",\"label\":\"" << JsonEscape(r.label)
      << "\",\"keys\":\"" << JsonEscape(r.keys) << "\"}";
  }
  o << "]";
  return o.str();
}

}  // namespace qi
