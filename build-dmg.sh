#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
VERSION="${1:-0.1.0}"
OUT_DIR="$DIR/dist"
DMG_NAME="Hyperemia-${VERSION}-arm64.dmg"
DMG_PATH="$OUT_DIR/$DMG_NAME"

# Build fresh signed /Applications/Hyperemia.app first
"$DIR/build-app.sh"

mkdir -p "$OUT_DIR"
STAGING="$(mktemp -d /tmp/hyperemia-dmg.XXXXXX)"
trap 'rm -rf "$STAGING"' EXIT

ditto /Applications/Hyperemia.app "$STAGING/Hyperemia.app"
cp "$DIR/AGENTS.md" "$STAGING/AGENTS.md"
ln -s /Applications "$STAGING/Applications"

rm -f "$DMG_PATH"
hdiutil create \
  -volname "Hyperemia" \
  -srcfolder "$STAGING" \
  -ov \
  -format UDZO \
  "$DMG_PATH"

echo "Created DMG: $DMG_PATH"
ls -lh "$DMG_PATH"
