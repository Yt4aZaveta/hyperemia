#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
BLOOD="${BLOOD:-$HOME/.blood/bin/blood}"
APP="$DIR/Hyperemia.app"

cd "$DIR"
"$BLOOD" check
"$BLOOD" build hyperemia.main -o "$DIR/hyperemia"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/bin"
cp "$DIR/hyperemia" "$APP/Contents/MacOS/Hyperemia"
ln -sf "../../MacOS/Hyperemia" "$APP/Contents/Resources/bin/hyperemia"
cp "$DIR/ui/index.html" "$APP/Contents/Resources/ui.html"
cp "$DIR/AGENTS.md" "$APP/Contents/Resources/AGENTS.md"
cp "$DIR/assets/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
cp "$DIR/assets/menubarTemplate.png" "$APP/Contents/Resources/menubarTemplate.png"
cp "$DIR/assets/menubarTemplate@2x.png" "$APP/Contents/Resources/menubarTemplate@2x.png"

cat > "$APP/Contents/Info.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>
    <string>Hyperemia</string>
    <key>CFBundleDisplayName</key>
    <string>Hyperemia</string>
    <key>CFBundleIdentifier</key>
    <string>dev.blood.hyperemia</string>
    <key>CFBundleVersion</key>
    <string>2</string>
    <key>CFBundleShortVersionString</key>
    <string>0.1.1</string>
    <key>CFBundleExecutable</key>
    <string>Hyperemia</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>LSMinimumSystemVersion</key>
    <string>15.0</string>
    <key>LSUIElement</key>
    <true/>
</dict>
</plist>
EOF

SIGN_ID="${HYPEREMIA_SIGN_ID:-BloodLauncher Local Dev}"
if security find-identity -v -p codesigning | grep -q "\"$SIGN_ID\""; then
    codesign --force --deep --sign "$SIGN_ID" --identifier dev.blood.hyperemia "$APP"
    echo "Built and signed with '$SIGN_ID': $APP"
else
    codesign --force --deep --sign - --identifier dev.blood.hyperemia "$APP"
    echo "Built and ad-hoc signed (cert '$SIGN_ID' not found): $APP"
fi

INSTALL_APP="/Applications/Hyperemia.app"
pkill -TERM -x Hyperemia 2>/dev/null || true
sleep 0.3
rm -rf "$INSTALL_APP"
ditto "$APP" "$INSTALL_APP"
rm -rf "$APP"
echo "Installed to: $INSTALL_APP"
