# Qi

A keyboard-first, Arc and Yab inspired browser built natively for [Omarchy](https://omarchy.org) and Hyprland on Wayland.

Qi combines Chromium Embedded Framework (CEF, Chrome Runtime, built with proprietary H.264 and AAC codecs) with an Omarchy-themed WebUI chrome layer. It opens your real Chromium / Chrome / Brave / Vivaldi user profiles, plays H.264/AAC/VP9/AV1 media with hardware decoding (plus Widevine CDM when installed), and runs real Chrome extensions (including LastPass and Chrome Web Store installs) out of the box, while replacing stock browser clutter with a frameless Wayland window, vertical Spaces and Folders, an on-demand Command Bar, Yab Peek, Split View, Reading Mode, ad and tracker blocking, and an AI Agent side panel.

Qi is a derived work of [Yab](https://github.com/yetanotherbrowser/yab) by Serafim Korablev (Apache-2.0). It uses its own name and icon, and leaves upstream Yab's macOS, iPhone, and Android sources untouched.

## Architecture

- **Single unified browser (`qi`).** Replaces the earlier split between a Qt WebEngine prototype (where real Chrome extensions did not work) and a raw CEF Views button prototype.
- **CEF Chrome Runtime with H.264/AAC media (`core/`).** Native Wayland (`ozone-platform=wayland`, `app_id = qi`), frameless `CefWindow` hosting a Chrome-style primary `CefBrowserView` (full Chrome extension APIs, Chrome Web Store, `chrome://extensions`, and reparented native Chrome `ToolbarView` for LastPass and extension popups) alongside lightweight Alloy-style tab views, Split View, and overlays. `fetch-cef.sh` fetches a proprietary-codecs (`H.264`, `AAC`, MSE) CEF distribution by default for `linuxarm64` and `linux64`, and `install.sh` links `/opt/WidevineCdm/chromium` when present.
- **Real Chrome profiles with safety (`core/safety.cc`, `core/profiles.cc`).**
  - Detects installed Chromium, Google Chrome, Brave, and Vivaldi roots automatically.
  - Checks `SingletonLock` before opening a live profile. If Chromium is currently running, `qi` automatically creates a fast copy-on-write btrfs reflink snapshot under `~/.cache/qi-cef/snapshot-<browser>` so you can run Qi beside Chromium without corrupting your live profile. Pass `--strict-live` to fail instead of falling back to a snapshot.
  - Takes a daily backup of a live profile (minus caches) to `~/.local/share/qi/chrome-backups/` before opening it with a new CEF version, keeping the newest three per browser.
  - Preserves Chromium's session files (`Sessions`, `Current Session`, etc.) on exit so Qi never overwrites your Chromium tabs.
- **Omarchy WebUI chrome (`ui/`).** Built with TypeScript and CSS bundled by Bun into `ui/dist/` and served over the isolated `qi://ui/*` scheme with a strict V8 Promise IPC bridge (`window.qi` is exposed only to `qi://ui/*` main frames, never to web pages).

## Features

- **Live Omarchy system theme.** Reads `~/.local/state/omarchy/current/theme/colors.toml` (Omarchy 4) or `~/.config/omarchy/current/theme/colors.toml` (Omarchy 3), with `alacritty.toml` fallback and `omarchy-theme-color` derivations. Detects the system monospace font via fontconfig, Alacritty, or Ghostty. Watches the theme directory with Linux `inotify` and recolors the entire browser and Chrome color scheme live with no restart.
- **Arc / Yab Sidebar.** Docked full mode, compact icon rail, or hidden edge-to-edge mode (`Ctrl+S` to pin/unpin, `Ctrl+Shift+B` to cycle). Includes quiet URL pill, per-site shield and copy controls, real Chrome extension icon strip, cross-space Favorites grid, Spaces bound to real Chrome profiles with Omarchy palette colors, collapsible Folders, Pinned tabs (closing puts them to sleep and preserves their original pinned URL), Today's tabs with Clear and Auto-Archive, drag-and-drop, and right-click menus.
- **Yab Peek.**
  - **Link Peek:** `Shift+Click` any link on a webpage, press `Shift+Enter` in the Command Bar, or open an external link from a Pinned tab to load the page in a centered floating modal card with live cookies and logins, plus Back/Forward/Reload, Copy URL, Split, Open as Tab, and `Esc` to dismiss.
  - **Link Preview Card:** `Shift+Hover` any link to fetch `<head>` metadata in the background and show a Shadow-DOM preview card with title, host, description, and preview image.
  - **Sidebar Peek:** When the sidebar is hidden, moving the pointer to the left edge slides the sidebar in as a floating overlay card without reflowing the page.
- **Arc Command Bar (`Ctrl+L`, `Ctrl+T`, `Ctrl+K`).** Single centered overlay for URLs, web search, open-tab switching, Chrome bookmarks and history, and keyboard-searchable browser actions (`Tab` toggles Actions mode, `Shift+Enter` opens in Peek).
- **Native Chrome Extensions Bar (`Ctrl+Shift+E`).** Toggles Chrome's native `ToolbarView` across the top of any tab for one-click access to LastPass, pinned extension popups, the Chrome Extensions puzzle menu, and the Chrome Web Store.
- **Split View (`Ctrl+Alt+S`).** Side-by-side 50/50 split panes with a hairline divider and per-pane focus.
- **Reading Mode (`Ctrl+Alt+R`).** Shadow-DOM reader view styled with your active Omarchy palette and adjustable font size.
- **Ad & Tracker Blocker + Element Hider (`Ctrl+Shift+H`).** Network-level request blocking before requests leave the engine, per-site allowlist, and persistent per-site visual element hiding.
- **AI Agent Panel (`Ctrl+Shift+A`).** Official Agent Client Protocol (ACP) side panel with an installed-ACP selector, live per-harness default model and reasoning effort pickers, streaming responses, thought and tool activity, interactive permission prompts, and optional active-tab context.
- **Library (`Ctrl+H`, `Ctrl+Alt+B`, `Ctrl+Shift+J`, `Ctrl+Alt+A`).** Real Chrome History (excluding internal `qi://` surfaces), Chrome Bookmarks, Downloads with Mako (`notify-send`) alerts, and Auto-Archived tabs.
- **Chrome Profiles (`Ctrl+Shift+M`) & Settings (`Ctrl+,`).** Manage real browser profiles, search engine, Peek toggles, live theme inspection, extensions, blocker rules, AI Agent endpoint, and shortcuts. Writes to `~/.config/qi/config.toml` preserve your comments.

## Keyboard Shortcuts

Qi supports macOS-style `Super` chords natively alongside standard Linux `Ctrl` / `Alt` chords, with no external browser extension or native messaging bridge required.

| Action | Shortcut |
| --- | --- |
| Command Bar (URL / Search) | `Super+L`, `Ctrl+L`, `Alt+D`, `F6` |
| New Tab / Switch Tab | `Super+T`, `Ctrl+T` |
| Command Bar (Actions) | `Ctrl+K` |
| Pin / Unpin Sidebar | `Super+S`, `Ctrl+S` |
| Cycle Sidebar (Full / Icons / Hidden) | `Super+Shift+B`, `Ctrl+Shift+B` |
| Toggle Chrome Extensions Bar (LastPass) | `Ctrl+Shift+E` |
| Link Peek | `Shift+Click` link, or `Shift+Enter` in Command Bar |
| Link Preview Card | `Shift+Hover` link |
| Toggle Split View | `Ctrl+Alt+S` |
| Toggle Reading Mode | `Ctrl+Alt+R` |
| Hide Element on Page (Zap) | `Ctrl+Shift+H` |
| Toggle AI Agent Panel | `Ctrl+Shift+A` |
| Close Tab or Peek | `Super+W`, `Ctrl+W` |
| Close Window | `Super+Shift+W`, `Ctrl+Shift+W` |
| Reopen Closed Tab | `Super+Shift+T`, `Ctrl+Shift+T` |
| Duplicate Tab | `Ctrl+D` |
| Pin / Unpin Tab | `Super+Shift+D`, `Ctrl+Shift+D` |
| Add / Remove Favorite | `Super+D` |
| Mute / Unmute Tab | `Super+M`, `Ctrl+M` |
| Copy Page URL | `Super+Shift+C`, `Ctrl+Shift+C` |
| Copy Page URL as Markdown | `Super+Alt+Shift+C`, `Ctrl+Alt+Shift+C` |
| Previous / Next Tab | `Super+Alt+Up` / `Down`, `Ctrl+Shift+Tab` / `Ctrl+Tab`, `Ctrl+PageUp` / `PageDown` |
| Tab 1..9 (9 = Last Tab) | `Super+1..9`, `Ctrl+1..9`, `Alt+1..9` |
| Switch Space 1..9 | `Ctrl+Alt+1` .. `9` |
| Next / Previous Space | `Ctrl+Alt+Right` / `Left` |
| New Space | `Ctrl+Alt+N` |
| Back / Forward | `Super+[` / `Super+]`, `Alt+Left` / `Alt+Right` |
| Reload / Hard Reload | `Super+R` / `Super+Shift+R`, `Ctrl+R` / `Ctrl+Shift+R` |
| Find in Page | `Super+F`, `Ctrl+F` |
| Find Next / Previous | `Super+J` / `Super+K`, `Ctrl+G` / `Ctrl+Shift+G` |
| History | `Super+H`, `Super+Alt+H`, `Ctrl+H` |
| Downloads | `Super+Shift+E`, `Ctrl+Shift+J`, `Ctrl+J` |
| Bookmarks / Archive | `Ctrl+Alt+B` / `Ctrl+Alt+A` |
| Chrome Profiles | `Ctrl+Shift+M` |
| Chrome Extensions (`chrome://extensions`) | `Ctrl+Shift+X` |
| Settings | `Ctrl+,` |
| View Page Source | `Super+Alt+J`, `Ctrl+U` |
| Print Page | `Super+P`, `Ctrl+P` |
| DevTools | `Super+Shift+I`, `Ctrl+Shift+I`, `F12` |
| New Window / Private Window | `Super+N` / `Super+Shift+N`, `Ctrl+N` / `Ctrl+Shift+N` |
| Zoom In / Out / Reset | `Super+=` / `Super+-` / `Super+Alt+Shift+0`, `Ctrl+=` / `Ctrl+-` / `Ctrl+0` |
| Fullscreen | `F11` |
| Quit Qi | `Ctrl+Q` |

## Build and Install

Prerequisites on Arch Linux / Omarchy: `cmake`, `gcc`/`g++`, `sqlite`, `fontconfig`, `bun`, `wl-clipboard` (`wl-copy`), and `libnotify` (`notify-send`).

1. Fetch the pinned proprietary-codecs CEF binary (H.264/AAC enabled by default; cached in `~/.cache/qi-cef/`, or pass `--spotify` for Spotify's open-codec build):

```bash
cd omarchy
./fetch-cef.sh
```

2. Build, run unit tests, and install to `~/.local/bin/qi` and `~/.local/share/applications/qi.desktop`:

```bash
make test
make install
```

3. Optional: set Qi as your default browser on Omarchy/Hyprland:

```bash
make default-browser
```

4. Optional: include the Hyprland window rules in [`data/hyprland.conf`](data/hyprland.conf).

## CLI Flags

```bash
qi                          # Open live profile (or automatic snapshot if Chromium is running)
qi --version                # Print Qi and CEF versions
qi --theme                  # Print resolved Omarchy theme, colors, and font
qi --list-profiles          # List detected Chromium/Chrome/Brave/Vivaldi profiles
qi --list-acps              # List official ACP harnesses detected on this system
qi --agent                  # Open Qi with the AI Agent panel visible
qi --agent-settings         # Open Settings directly on the AI Agent (ACP) tab
qi --browser=chromium       # Select browser root (chromium, chrome, brave, vivaldi)
qi --profile=Default        # Select Chrome profile directory or display name
qi --snapshot               # Force running on a copy of the profile
qi --keep-snapshot          # Reuse existing snapshot without recopying
qi --strict-live            # Refuse to start if the live profile is locked
qi --no-backup              # Skip daily live-profile backup
qi --private                # Open an in-memory private window
qi --extensions             # Open chrome://extensions directly
qi --picker                 # Open the Chrome Profiles screen
```

## Configuration and Paths

- Config: `~/.config/qi/config.toml` (see [`config.example.toml`](config.example.toml))
- Workspace state: `~/.local/state/qi/workspace.json`
- Blocker rules & hidden elements: `~/.local/share/qi/`
- Daily Chrome profile backups: `~/.local/share/qi/chrome-backups/`
- Auto-snapshot copies: `~/.cache/qi-cef/snapshot-<browser>/`
- Installed runtime: `~/.local/lib/qi/` and `~/.local/bin/qi`
