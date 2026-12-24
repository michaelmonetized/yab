// Single source of truth for Qi keyboard shortcuts, action labels, and Chrome
// Ctrl-chord filtering. Compiled into both the Qi binary and unit tests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qi {

struct ShortcutDef {
  int key = 0;  // Windows VKEY code (never ASCII punctuation or lowercase letters)
  bool super = false;
  bool ctrl = false;
  bool alt = false;
  bool shift = false;
  const char* action_id = "";
  const char* title = "";
  const char* keys_label = "";  // Human-readable primary shortcut label
  const char* aliases = "";     // Command palette search aliases
  bool allow_in_editable = true;
};

struct UiShortcutRow {
  std::string action_id;
  std::string label;
  std::string keys;
  std::string aliases;
  bool show_in_settings = false;
  bool show_in_palette = false;
};

// All keybindings owned by Qi.
const std::vector<ShortcutDef>& AllShortcutBindings();

// Canonical action rows for Settings -> Keyboard and the Command Palette.
const std::vector<UiShortcutRow>& AllUiShortcuts();

// Match a key press against Qi's shortcut table.
// Returns nullptr if not handled (or suppressed because focus_on_editable_field
// is true for an editable-guarded chord like Super+BackSpace / Super+Delete).
const ShortcutDef* MatchShortcut(int key,
                                 bool super,
                                 bool ctrl,
                                 bool alt,
                                 bool shift,
                                 bool focus_on_editable_field = false);

// Chrome's BrowserView::PreHandleKeyboardEvent intercepts these Ctrl browser
// chords before the renderer sees them. Swallowing them in OnPreKeyEvent keeps
// old Ctrl browser shortcuts inert on chrome_view while preserving Chrome's
// toolbar buttons and context menu actions.
bool IsReservedChromeCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift);

// Editing and text-navigation Ctrl chords that must reach Blink / web content
// untouched (including Omarchy's Super+C/V/X -> Ctrl+Insert/Shift+Insert/Ctrl+C/V/X).
bool IsAllowedPageEditingCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift);

// Returns true for an unhandled Ctrl chord (no Super) that should be swallowed
// in CefKeyboardHandler::OnKeyEvent before Chrome's fallback accelerator table.
bool ShouldSwallowUnhandledCtrlChord(int key, bool super, bool ctrl, bool alt, bool shift);

// Look up the primary UI shortcut string for an action_id (empty if none).
std::string ShortcutLabelForAction(const std::string& action_id);

// JSON array of Settings/UI shortcut rows for bootstrap JSON.
std::string ShortcutsBootstrapJson();

}  // namespace qi
