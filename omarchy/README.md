# Qi

A keyboard-first, Arc and Yab inspired browser built natively for [Omarchy](https://omarchy.org) and Hyprland on Wayland.

Qi combines Chromium Embedded Framework (CEF, Chrome Runtime, built with proprietary H.264 and AAC codecs) with an Omarchy-themed WebUI chrome layer. It opens your real Chromium / Chrome / Brave / Vivaldi user profiles, plays H.264/AAC/VP9/AV1 media with hardware decoding (plus Widevine CDM when installed), and runs real Chrome extensions (including LastPass and Chrome Web Store installs) out of the box, while replacing stock browser clutter with a frameless Wayland window, vertical Spaces and Folders, an on-demand Command Bar, Yab Peek, Split View, Reading Mode, ad and tracker blocking, and an AI Agent side panel.

Qi is a derived work of [Yab](https://github.com/yetanotherbrowser/yab) by Serafim Korablev (Apache-2.0). It uses its own name and icon, and leaves upstream Yab's macOS, iPhone, and Android sources untouched.

## Architecture

- **Single unified browser (`qi`).** Replaces the earlier split between a Qt WebEngine prototype (where real Chrome extensions did not work) and a raw CEF Views button prototype.
- **CEF Chrome Runtime with H.264/AAC media (`core/`).** Native Wayland (`ozone-platform=wayland`, `app_id = qi`), frameless `CefWindow` hosting a Chrome-style primary `CefBrowserView` (full Chrome extension APIs, Chrome Web Store, `chrome://extensions`, and reparented native Chrome `ToolbarView` for LastPass and extension popups) alongside lightweight Alloy-style tab views, Split View, and overlays. `fetch-cef.sh` fetches a proprietary-codecs (`H.264`, `AAC`, MSE) CEF distribution by default for `linuxarm64` and `linux64`, and `install.sh` links `/opt/WidevineCdm/chromium` when present.
- **Real Chrome profiles with safety (`core/safety.cc`, `core/profiles.cc`, `core/profile_compat.cc`, `core/keyring_dbus.cc`).**
  - Detects installed Chromium, Google Chrome, Chrome Beta, Brave, and Vivaldi roots automatically (plus Flatpak and Snap roots marked as portal-isolated).
  - Maps Linux Secret Service (`org.freedesktop.secrets`) and KWallet (`org.kde.KWallet`) read lookups from CEF's `chromium` identity to `chrome` (`Chrome Safe Storage`) or `brave` (`Brave Safe Storage`) via a strictly read-only process-local shim (`libqi_keyring.so`), while blocking all keyring writes on foreign roots so Qi can never overwrite Chrome or Brave's encryption key.
  - Checks `SingletonLock` and pre-flight keyring/schema compatibility before opening a live profile. If another browser holds the lock, or if a `v11` profile's keyring is locked or missing its key, `qi` automatically falls back to a fast copy-on-write btrfs reflink snapshot under `~/.cache/qi-cef/snapshot-<browser>`. Pass `--strict-live` to fail instead of falling back to a snapshot.
  - Takes a daily backup of a live profile (minus caches) to `~/.local/share/qi/chrome-backups/` before opening it with a new CEF version, keeping the newest three per browser.
  - Preserves Chromium's session files (`Sessions`, `Current Session`, etc.) on exit so Qi never overwrites your browser tabs, and isolates Qi Spaces and windows per browser root under `~/.local/state/qi/workspaces/`.
- **Omarchy WebUI chrome (`ui/`).** Built with TypeScript and CSS bundled by Bun into `ui/dist/` and served over the isolated `qi://ui/*` scheme with a strict V8 Promise IPC bridge (`window.qi` is exposed only to `qi://ui/*` main frames, never to web pages).

## Features

- **Live Omarchy system theme.** Reads `~/.local/state/omarchy/current/theme/colors.toml` (Omarchy 4) or `~/.config/omarchy/current/theme/colors.toml` (Omarchy 3), with `alacritty.toml` fallback and `omarchy-theme-color` derivations. Detects the system monospace font via fontconfig, Alacritty, or Ghostty. Watches the theme directory with Linux `inotify` and recolors the entire browser and Chrome color scheme live with no restart.
- **Arc / Yab Sidebar.** Docked full mode, compact icon rail, or hidden edge-to-edge mode (`Super+S` to pin/unpin, `Super+Shift+B` to cycle). Includes quiet URL pill, per-site shield and copy controls, live camera/microphone indicators, real Chrome extension icon strip, cross-space Favorites grid, Spaces bound to real Chrome profiles with Omarchy palette colors, collapsible Folders, Pinned tabs (closing puts them to sleep and preserves their original pinned URL), Today's tabs with Clear and Auto-Archive, drag-and-drop, and right-click menus.
- **Yab Peek.**
  - **Link Peek:** `Shift+Click` any link on a webpage, press `Shift+Enter` in the Command Bar, or open an external link from a Pinned tab to load the page in a centered floating modal card with live cookies and logins, plus Back/Forward/Reload, Copy URL, Split, Open as Tab, and `Esc` to dismiss.
  - **Link Preview Card:** `Shift+Hover` any link to fetch `<head>` metadata in the background and show a Shadow-DOM preview card with title, host, description, and preview image.
  - **Sidebar Peek:** When the sidebar is hidden, moving the pointer to the left edge slides the sidebar in as a floating overlay card without reflowing the page.
- **Arc Command Bar (`Super+L`, `Super+T`, `Super+K`).** Single centered overlay for URLs, web search, open-tab switching, Chrome bookmarks and history, and keyboard-searchable browser actions (`Tab` toggles Actions mode, `Shift+Enter` opens in Peek).
- **Native Chrome Extensions Bar (`Super+Shift+E`).** Toggles Chrome's native `ToolbarView` across the top of any tab for one-click access to LastPass, pinned extension popups, the Chrome Extensions puzzle menu, and the Chrome Web Store.
- **Privacy & Security (`Super+.` -> Privacy & Security).** Per-site and default controls for Camera, Microphone, Notifications, and Wayland PipeWire Screen Share, an interactive permission prompt overlay, live media-in-use indicators, and quick links to `chrome://settings/privacy` and `chrome://settings/content`.
- **Split View (`Super+Shift+S`).** Side-by-side 50/50 split panes with a hairline divider and per-pane focus.
- **Reading Mode (`Super+Alt+R`).** Shadow-DOM reader view styled with your active Omarchy palette and adjustable font size.
- **Ad & Tracker Blocker + Element Hider (`Super+Shift+H`).** Network-level request blocking before requests leave the engine, per-site allowlist, and persistent per-site visual element hiding.
- **AI Agent Panel (`Super+Shift+A`).** Official Agent Client Protocol (ACP) side panel with an installed-ACP selector, live per-harness default model and reasoning effort pickers, streaming responses, thought and tool activity, interactive permission prompts, and optional active-tab context.
- **Library (`Super+H`, `Super+Alt+B`, `Super+Shift+O`, `Super+Shift+Y`).** Real Chrome History (excluding internal `qi://` surfaces), Chrome Bookmarks, Downloads with Mako (`notify-send`) alerts, and Auto-Archived tabs.
- **Chrome Profiles (`Super+Shift+M`) & Settings (`Super+.`).** Manage real browser profiles, search engine, Peek toggles, live theme inspection, extensions, blocker rules, privacy permissions, AI Agent endpoint, and shortcuts. Writes to `~/.config/qi/config.toml` preserve your comments.

## Keyboard Shortcuts

Qi uses macOS-style `Super` (Cmd) chords for all browser actions, leaving `Ctrl` chords (`Ctrl+C`, `Ctrl+V`, `Ctrl+X`, `Ctrl+A`, `Ctrl+Z`, `Ctrl+Y`) to page content and text fields as Omarchy expects.

| Action | Shortcut |
| --- | --- |
| Command Bar (URL / Search) | `Super+L`, `F6` |
| New Tab / Switch Tab | `Super+T` |
| Command Bar (Actions) | `Super+K` |
| Pin / Unpin Sidebar | `Super+S` |
| Cycle Sidebar (Full / Icons / Hidden) | `Super+Shift+B` |
| Toggle Chrome Extensions Bar (LastPass) | `Super+Shift+E` |
| Link Peek | `Shift+Click` link, or `Shift+Enter` in Command Bar |
| Link Preview Card | `Shift+Hover` link |
| Toggle Split View | `Super+Shift+S` |
| Toggle Reading Mode | `Super+Alt+R` |
| Hide Element on Page (Zap) | `Super+Shift+H` |
| Toggle AI Agent Panel | `Super+Shift+A` |
| Close Tab or Peek | `Super+W` |
| Close Window | `Super+Q`, `Super+Shift+W` |
| Reopen Closed Tab | `Super+Shift+T` |
| Duplicate Tab | `Super+Alt+T` |
| Pin / Unpin Tab | `Super+Shift+D` |
| Add / Remove Favorite | `Super+D` |
| Mute / Unmute Tab | `Super+M` |
| Copy Page URL | `Super+Shift+C` |
| Copy Page URL as Markdown | `Super+Alt+Shift+C` |
| Next / Previous Tab | `Super+Alt+J` / `Super+Alt+K`, `Super+Alt+Down` / `Up` |
| Tab 1..9 (9 = Last Tab) | `Super+1..9` |
| Next / Previous Space | `Super+Alt+Right` / `Super+Alt+Left` |
| New Space | `Super+Alt+N` |
| Back / Forward | `Super+Delete` / `Super+\`, `Super+[` / `Super+]` |
| Reload / Hard Reload | `Super+R` / `Super+Shift+R` |
| Find in Page | `Super+F` |
| Find Next / Previous | `Super+J` / `Super+Shift+J` |
| History | `Super+H`, `Super+Alt+H` |
| Downloads | `Super+Shift+O` |
| Bookmarks / Archive | `Super+Alt+B` / `Super+Shift+Y` |
| Chrome Profiles | `Super+Shift+M` |
| Chrome Extensions (`chrome://extensions`) | `Super+Shift+X` |
| Settings | `Super+.` |
| View Page Source | `Super+U` |
| Print Page | `Super+P` |
| DevTools | `Super+Shift+I`, `F12` |
| New Window / Private Window | `Super+N` / `Super+Shift+N` |
| Zoom In / Out / Reset | `Super+=` / `Super+-` / `Super+Alt+Shift+0` |
| Fullscreen | `F11` |
| Quit Qi | Command Palette (`Super+K` -> Quit Qi) |

## Local Build (x86_64 and ARM64)

Prerequisites on Arch Linux / Omarchy: `cmake`, `gcc`/`g++`, `make`, `pkgconf`, `dbus`, `sqlite`, `fontconfig`, `bun`, `curl`, `unzip`, `wl-clipboard` (`wl-copy`), and `libnotify` (`notify-send`). On Debian/Ubuntu install `libdbus-1-dev` and `libsqlite3-dev`; on Fedora install `dbus-devel` and `sqlite-devel`.

1. Fetch the pinned proprietary-codecs CEF binary (H.264/AAC enabled by default, SHA-256 verified for both `linux64` x86_64 and `linuxarm64` ARM64, cached in `~/.cache/qi-cef/`). Pass `--spotify` for Spotify's open-codec CEF build (note that its unstripped 1+ GB `libcef.so` triggers a `strip` pass during `make install`):

```bash
cd omarchy
./fetch-cef.sh
```

2. Build and run the full test suite (`qi-tests`, ELF D-Bus binding verification, and `qi.sh` crash-recovery tests). On hosts with 8 GiB RAM or less, `Makefile` automatically caps `NPROC` to `2` to avoid OOM during C++20 compilation; you can also pass `NPROC=2` and `nice -n 10` explicitly:

```bash
nice -n 10 make test NPROC=2
```

For fast C++ unit-test iterations without rebundling the UI:

```bash
make unit-tests NPROC=2
```

3. Install to `~/.local/lib/qi/`, `~/.local/bin/qi`, and `~/.local/share/applications/qi.desktop`:

```bash
make install
```

4. Optional: set Qi as your default browser on Omarchy/Hyprland:

```bash
make default-browser
```

5. Optional: include the Hyprland window rules in [`data/hyprland.conf`](data/hyprland.conf).

## Chrome, Brave, and Vivaldi Profile Troubleshooting

On Linux, Chromium-family browsers encrypt cookies (`Cookies`) and saved passwords (`Login Data`) using a `v11` key stored in `gnome-keyring` (Freedesktop Secret Service) or KWallet, or a `v10` fallback key (`basic`). Google Chrome stores its key under `application=chrome` (`Chrome Safe Storage` / `Chrome Keys`), Brave stores its key under `application=brave` (`Brave Safe Storage` / `Brave Keys`), and unbranded CEF defaults to `application=chromium` (`Chromium Safe Storage` / `Chromium Keys`).

Qi links a small shared library (`libqi_keyring.so`) directly ahead of `libcef.so` to remap CEF's read-only keyring lookups (`SearchItems`, KWallet `hasFolder`/`hasEntry`/`readPassword`) to the active browser's identity, while blocking all keyring writes on foreign browser roots so Qi can never overwrite Chrome or Brave's encryption key.

If a Google Chrome, Brave, or Vivaldi profile opens logged out:

1. Inspect detected profiles and keyring state without triggering an unlock prompt:
   ```bash
   qi --list-profiles
   qi --list-profiles --json
   ```
2. Check the `keyring=` field:
   - `unlocked`: the browser's Safe Storage key was found and is readable.
   - `locked`: unlock your desktop keyring (`gnome-keyring` / KWallet) and relaunch. Qi automatically opens a snapshot when a `v11` profile's keyring is locked or unavailable so it never mixes `v10` and `v11` cookies in your live profile.
   - `missing key (chrome)` or `missing key (brave)`: sign in once in Chrome or Brave with `gnome-keyring` running so the browser creates its own Safe Storage key, then reopen in Qi.
   - `no Secret Service on D-Bus`: ensure `gnome-keyring-daemon --components=secrets` (or KWallet) is running in your session.
   - `portal-isolated` or `sandboxed (snapshot only)`: Flatpak (`~/.var/app/...`) and Snap (`~/snap/...`) profiles always open in snapshot mode. When they use `org.freedesktop.portal.Secret` (`v12`/`pe` encryption), the OS portal isolates secrets per sandbox app ID, so unsandboxed Qi cannot decrypt sandbox-bound cookies or passwords (bookmarks, history, and extensions still open in snapshot mode).
3. Check your flags file (`~/.config/chrome-flags.conf`, `~/.config/brave-flags.conf` or `brave-browser-flags.conf`, `~/.config/chromium-flags.conf`). On standalone Wayland compositors like Hyprland, Chromium defaults to `basic` (`v10`) if `--password-store` is omitted; Qi forwards your flags file and also auto-selects `gnome-libsecret` or `kwallet6`/`kwallet5` when `v11` data is present.
4. For custom `--user-data-dir` paths or Vivaldi `v11` setups (Qi defaults Vivaldi to snapshot when `v11` is present unless you specify the keyring identity), pass `--keyring-app=chrome`, `--keyring-app=brave`, or `--keyring-app=chromium` explicitly.
5. Spaces and windows are stored per browser root under `~/.local/state/qi/workspaces/` so Chromium, Google Chrome, and Brave instances never overwrite each other's tabs or Spaces. Existing `~/.local/state/qi/workspace.json` files migrate automatically once (preserving `workspace.json.bak`). Note that snapshot windows share Spaces and Favorites but do not persist their tabs into live session restore on exit.

## CLI Flags

```bash
qi                          # Open live profile (or automatic snapshot if locked/protected)
qi --version                # Print Qi and CEF versions
qi --theme                  # Print resolved Omarchy theme, colors, and font
qi --list-profiles          # List detected profiles with cookie, store, and keyring status
qi --list-profiles --json   # Same output as JSON for scripts
qi --list-acps              # List official ACP harnesses detected on this system
qi --agent                  # Open Qi with the AI Agent panel visible
qi --agent-settings         # Open Settings directly on the AI Agent (ACP) tab
qi --browser=chromium       # Select browser root (chromium, chrome/google-chrome, chrome-beta, brave, vivaldi, *-flatpak, chromium-snap, qi)
qi --profile=Default        # Select Chrome profile directory or display name
qi --keyring-app=chrome     # Override Linux keyring lookup identity (chrome, brave, chromium)
qi --snapshot               # Force running on a copy of the profile
qi --keep-snapshot          # Reuse existing snapshot without recopying
qi --strict-live            # Refuse to start if the live profile cannot be opened safely
qi --no-backup              # Skip daily live-profile backup
qi --private                # Open an in-memory private window
qi --extensions             # Open chrome://extensions directly
qi --picker                 # Open the Chrome Profiles screen
```

## Configuration and Paths

- Config: `~/.config/qi/config.toml` (see [`config.example.toml`](config.example.toml))
- Workspace state (per browser root): `~/.local/state/qi/workspaces/<root>-<hash>/workspace.json`
- Blocker rules & hidden elements: `~/.local/share/qi/`
- Daily Chrome profile backups: `~/.local/share/qi/chrome-backups/`
- Auto-snapshot copies: `~/.cache/qi-cef/snapshot-<browser>/`
- Installed runtime: `~/.local/lib/qi/` (including `libqi_keyring.so`) and `~/.local/bin/qi`
