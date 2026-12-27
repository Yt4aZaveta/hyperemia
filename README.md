<p align="center">
  <img src="assets/AppIcon.png" width="128" height="128" alt="Hyperemia icon">
</p>

<h1 align="center">HYPEREMIA</h1>

<p align="center">
  <strong>Fast, layout-independent macOS app launcher &amp; Hyper key utility — written in <a href="https://blood-lang.org/">Blood</a>.</strong>
</p>

<p align="center">
  <a href="https://github.com/Yt4aZaveta/hyperemia/releases/latest">Download DMG (Apple Silicon)</a> ·
  <a href="#features">Features</a> ·
  <a href="#installation">Installation</a> ·
  <a href="#building-from-source">Build from Source</a>
</p>

---

**Hyperemia** (*from Greek: "rush of blood"*) is a lightweight, native macOS menu bar utility built with the [Blood](https://blood-lang.org/) systems programming language (`v0.0.25`) — featuring a 100% native GPU-rendered UI (`pkg/ui` + `pkg/ui/app`, zero WebKit) and a thin macOS C shim (`IOKit` + `CoreGraphics` + `NSWorkspace`).

Press one shortcut to **launch an app or instantly focus it** (including across Spaces and Finder) — regardless of your current keyboard layout.

## Screenshots

| Shortcuts | Settings |
| :---: | :---: |
| ![Shortcuts window](docs/screenshot-shortcuts.png) | ![Settings window](docs/screenshot-settings.png) |

## Features

- **Launch-or-focus apps**: jumps straight to a running app (switching Spaces automatically, including Finder) or launches it if closed.
- **Layout-independent shortcuts**: matches hardware macOS `CGKeyCode` (`kVK_ANSI_*`), so `hyper+t` works identically on English, Russian, or any other keyboard layout.
- **Remappable Hyper key**:
  - Supports **CapsLock** (remapped at the `IOKit HID` level to `F18` so native CapsLock LED/latch never triggers, and cleanly restored on exit) as well as **Right ⌘**, **Right ⌥**, **Right ⌃**, **Left ⌃**, and **Right ⇧**.
  - Configurable chord (`⌃⌥⇧⌘` or `⌃⌥⌘`) and single-tap action on CapsLock (`none` / `escape` / `capslock`).
  - Rewrites non-matched Hyper combos into system modifier flags so other apps see your Hyper key too.
- **Native UI in the menu bar**: click the menu bar icon → **Configure Shortcuts…** (`⌘,`) to search apps, record/reassign/clear shortcuts live without restarting, configure the Hyper key, and manage custom application scan folders.
- **CLI + JSON config**: full CLI (`add`, `remove`, `list`, `hyper`, `focus`, `check`, `run`) backed by `~/.config/hyperemia/config.json`.

## Installation

### From DMG (macOS 15+ Apple Silicon)

1. Download the latest **`Hyperemia-*-arm64.dmg`** from [Releases](https://github.com/Yt4aZaveta/hyperemia/releases/latest).
2. Open the DMG and drag **Hyperemia.app** into **Applications**.
3. If macOS Gatekeeper warns about an unsigned/local app, remove the quarantine attribute once:
   ```bash
   xattr -cr /Applications/Hyperemia.app
   ```
4. Grant Accessibility permission to `/Applications/Hyperemia.app` (for all apps):
   - **macOS 27.3+**: `System Settings → Privacy & Security → System & App Protection Override`
   - **macOS 27.0–27.2**: `System Settings → Privacy & Security → Device Control and Data Access`
   - **macOS 26 and earlier**: `System Settings → Privacy & Security → Accessibility`

   Quick open:
   ```bash
   open "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"
   ```
5. Launch **Hyperemia** from Applications (or `open -a Hyperemia`) and click the **✦** icon in the menu bar → **Configure Shortcuts…**.

## Building from Source

Requires **macOS 15+ (Apple Silicon)**, Xcode Command Line Tools (`clang`), and [Blood](https://blood-lang.org/) (`v0.0.25`):

```bash
# Install Blood
curl -fsSLO https://github.com/anomalyco/blood/raw/HEAD/tools/install/install.sh && sh install.sh
export PATH="$HOME/.blood/bin:$PATH"

# Clone and build /Applications/Hyperemia.app
git clone https://github.com/Yt4aZaveta/hyperemia.git
cd hyperemia
./build-app.sh

# Or build a distributable DMG in dist/
./build-dmg.sh
```

> **Tip (keeping permissions across rebuilds):** create a local self-signed Code Signing certificate in `login.keychain` and pass `HYPEREMIA_SIGN_ID="Your Cert Name" ./build-app.sh` so macOS TCC ties the permission to your certificate instead of the binary's ad-hoc `cdhash`.

## CLI & AI Agent Integration

A full CLI is bundled directly inside `Hyperemia.app` alongside an agent guide ([AGENTS.md](AGENTS.md), also copied to `/Applications/Hyperemia.app/Contents/Resources/AGENTS.md`):

```bash
HYPEREMIA="/Applications/Hyperemia.app/Contents/Resources/bin/hyperemia"

# Inspect status and config as JSON
"$HYPEREMIA" status --json
"$HYPEREMIA" list --json

# Add/remove shortcuts (live-reloads running Hyperemia.app via SIGUSR1)
"$HYPEREMIA" add hyper+t com.apple.Terminal
"$HYPEREMIA" add hyper+f com.apple.finder
"$HYPEREMIA" remove cmd+alt+s

# Configure Hyper key & application folders live
"$HYPEREMIA" hyper on --key=capslock --shift=on --quick-press=escape
"$HYPEREMIA" dirs add ~/Applications

# Focus an app immediately or force-reload config
"$HYPEREMIA" focus com.apple.finder
"$HYPEREMIA" reload
```

See [AGENTS.md](AGENTS.md) for the complete automation reference.

## Architecture

- **`ui_app.blood`**: native GPU-rendered macOS settings window built with Blood's own `pkg/ui` + `pkg/ui/app` (zero WebKit), loading app icons directly into Metal textures (`Window.upload_image`).
- **`main.blood`, `engine.blood`, `keys.blood`, `config.blood`, `apps.blood`, `macos.blood`**: written in Blood — CLI with `--json` output, `@derive(std.Json)` config, directory scanning (`std.sys.Fs.list`), layout-independent hardware keycode table, Hyper state machine, direct `extern service` calls to `CoreGraphics`/`ApplicationServices`, and `/usr/bin/open` via `std.sys.Process`.
- **`native/macos_bridge.c`**: minimal C shim for `IOKit HID` CapsLock remap, `CGEventTap`, `NSWorkspace` launch-or-focus, menu bar status item (`setTemplate: YES`), `NSOpenPanel`, and `SIGUSR1` live reload.

## License

[MIT](LICENSE)
