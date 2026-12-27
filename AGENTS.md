# Hyperemia — Agent Control Guide

This document explains how AI agents and automation scripts can inspect and control **Hyperemia** on macOS using the CLI bundled directly inside `Hyperemia.app`.

## CLI Binary Path

The CLI is built into the app bundle — no separate installation is required:

```bash
HYPEREMIA="/Applications/Hyperemia.app/Contents/Resources/bin/hyperemia"
# (symlink to /Applications/Hyperemia.app/Contents/MacOS/Hyperemia)
```

Optional: symlink into `PATH` for short commands:
```bash
ln -sf /Applications/Hyperemia.app/Contents/Resources/bin/hyperemia /usr/local/bin/hyperemia
```

## Live Reload Behavior

Every mutating CLI command (`add`, `remove`, `hyper`, `dirs`) writes `~/.config/hyperemia/config.json` and automatically sends `SIGUSR1` to the running `Hyperemia.app` process. The running app reloads its hotkey table, Hyper key state (including IOKit CapsLock remap if toggled), and open Settings UI immediately — **do not kill or restart `Hyperemia.app`** after config changes.

## Commands

### 1. Inspect Status & Current Config (JSON-friendly)

```bash
# Daemon PID, Accessibility trust, Hyper key state, shortcut count
"$HYPEREMIA" status --json

# Full config JSON (hyper, shortcuts, app_dirs)
"$HYPEREMIA" list --json

# Human-readable views
"$HYPEREMIA" status
"$HYPEREMIA" list
```

### 2. Manage App Shortcuts

Shortcuts match **physical ANSI macOS `CGKeyCode`** (layout-independent across EN/RU/etc.).
Apps can be specified by **bundle ID** (recommended, e.g. `com.apple.Safari`), **app name** (`"Google Chrome"`), or **`.app` path** (`/Applications/Cursor.app`).

```bash
# Add or reassign a shortcut (replaces any existing binding on that shortcut)
"$HYPEREMIA" add hyper+t com.apple.Terminal
"$HYPEREMIA" add hyper+b "Google Chrome"
"$HYPEREMIA" add cmd+alt+n com.apple.Notes

# Remove a shortcut
"$HYPEREMIA" remove cmd+alt+n

# List supported physical key names and modifiers
"$HYPEREMIA" keys
```

### 3. Configure Hyper Key

```bash
# Enable / disable Hyper key
"$HYPEREMIA" hyper on
"$HYPEREMIA" hyper off

# Change trigger key:
# capslock | right_command | right_option | right_control | left_control | right_shift
"$HYPEREMIA" hyper --key=capslock
"$HYPEREMIA" hyper --key=right_command

# Include Shift in the Hyper chord (on = Ctrl+Alt+Shift+Cmd, off = Ctrl+Alt+Cmd)
"$HYPEREMIA" hyper --shift=on

# Single-tap action when CapsLock is tapped alone (none | escape | capslock)
"$HYPEREMIA" hyper --quick-press=escape

# Combine flags in one call
"$HYPEREMIA" hyper on --key=capslock --shift=on --quick-press=escape
```

### 4. Manage Application Scan Folders

```bash
"$HYPEREMIA" dirs list
"$HYPEREMIA" dirs add /opt/homebrew/Caskroom
"$HYPEREMIA" dirs remove /opt/homebrew/Caskroom
"$HYPEREMIA" dirs reset
```

### 5. Focus / Launch an App & Reload Daemon

```bash
# Immediately focus (switching Spaces if running) or launch an app
"$HYPEREMIA" focus com.apple.finder
"$HYPEREMIA" focus Terminal

# Force-reload config.json after manual edits
"$HYPEREMIA" reload

# Check Accessibility permissions
"$HYPEREMIA" check
```

## Config & Log Locations

- **Config file:** `~/.config/hyperemia/config.json` (override with `HYPEREMIA_CONFIG`)
- **Runtime log:** `~/Library/Logs/hyperemia.log`
- **Bundled guide:** `/Applications/Hyperemia.app/Contents/Resources/AGENTS.md`

## Rules for Agents

1. **Always inspect first:** run `"$HYPEREMIA" list --json` before modifying shortcuts to avoid overwriting existing bindings unintentionally.
2. **Prefer bundle IDs** (`com.apple.finder`, `ru.keepcoder.Telegram`) over localized names when available.
3. **Verify live reload:** check for `(reloaded running Hyperemia)` in stdout or run `"$HYPEREMIA" status --json` to confirm `running: true` and `accessibility_trusted: true`.
4. **Never kill the daemon to apply config:** `SIGUSR1` handles live reload cleanly and preserves the CapsLock HID mapping.
