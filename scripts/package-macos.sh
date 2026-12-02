#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BINARY="${1:-$REPO_ROOT/build/noctara}"
VERSION="${2:-$(sed -n 's/^set_version("\([^"]*\)".*/\1/p' "$REPO_ROOT/xmake.lua" | head -n1)}"
OUT_DIR="${3:-$REPO_ROOT/build/dist}"
QT_DIR="${4:-${QT_ROOT_DIR:-}}"

if [[ ! -x "$BINARY" ]]; then
    echo "error: binary not found or not executable: $BINARY" >&2
    exit 1
fi

if [[ -z "$QT_DIR" ]]; then
    if command -v qmake6 >/dev/null 2>&1; then
        QT_DIR="$(qmake6 -query QT_INSTALL_PREFIX)"
    elif command -v qmake >/dev/null 2>&1; then
        QT_DIR="$(qmake -query QT_INSTALL_PREFIX)"
    fi
fi

MACDEPLOYQT="$QT_DIR/bin/macdeployqt"
if [[ ! -x "$MACDEPLOYQT" ]]; then
    echo "error: macdeployqt not found under QT_DIR='$QT_DIR'" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
APP_BUNDLE="$OUT_DIR/Noctara.app"
rm -rf "$APP_BUNDLE"
mkdir -p "$APP_BUNDLE/Contents/MacOS" "$APP_BUNDLE/Contents/Resources"

cp "$BINARY" "$APP_BUNDLE/Contents/MacOS/noctara"
chmod +x "$APP_BUNDLE/Contents/MacOS/noctara"
sed "s/@VERSION@/$VERSION/g" "$REPO_ROOT/resources/app/Info.plist.in" > "$APP_BUNDLE/Contents/Info.plist"
printf 'APPL????' > "$APP_BUNDLE/Contents/PkgInfo"

# Generate noctara.icns from resources/app/noctara.svg
ICONSET_WORK="$(mktemp -d)"
trap 'rm -rf "$ICONSET_WORK"' EXIT
ICONSET="$ICONSET_WORK/noctara.iconset"
mkdir -p "$ICONSET"
SVG="$REPO_ROOT/resources/app/noctara.svg"

render_png() {
    local size="$1"
    local out="$2"
    if command -v rsvg-convert >/dev/null 2>&1; then
        rsvg-convert -w "$size" -h "$size" "$SVG" -o "$out"
    else
        # Fallback to QuickLook + sips when librsvg is not installed
        qlmanage -t -s "$size" -o "$ICONSET_WORK" "$SVG" >/dev/null 2>&1
        sips -z "$size" "$size" "$ICONSET_WORK/$(basename "$SVG").png" --out "$out" >/dev/null
    fi
}

for size in 16 32 128 256 512; do
    render_png "$size" "$ICONSET/icon_${size}x${size}.png"
    render_png $((size * 2)) "$ICONSET/icon_${size}x${size}@2x.png"
done
iconutil -c icns "$ICONSET" -o "$APP_BUNDLE/Contents/Resources/noctara.icns"

# Deploy Qt frameworks, QML modules, plugins and third-party dylibs into the bundle.
"$MACDEPLOYQT" "$APP_BUNDLE" \
    -qmldir="$REPO_ROOT/src/qml" \
    -always-overwrite \
    -verbose=1

# Verify no absolute Homebrew dylib paths remain outside the bundle.
BAD_REFS="$(otool -L "$APP_BUNDLE/Contents/MacOS/noctara" | grep -E '/opt/homebrew|/usr/local' || true)"
if [[ -n "$BAD_REFS" ]]; then
    echo "warning: remaining non-bundled library references:" >&2
    echo "$BAD_REFS" >&2
fi

# Ad-hoc sign the full bundle so macOS Apple Silicon allows execution after quarantine removal.
codesign --force --deep --sign - "$APP_BUNDLE"
codesign --verify --deep --strict "$APP_BUNDLE"

# Pack a compressed DMG with an Applications drop target.
DMG_STAGE="$ICONSET_WORK/dmg"
mkdir -p "$DMG_STAGE"
cp -R "$APP_BUNDLE" "$DMG_STAGE/Noctara.app"
ln -s /Applications "$DMG_STAGE/Applications"

DMG_PATH="$OUT_DIR/Noctara-${VERSION}-macos-arm64.dmg"
rm -f "$DMG_PATH"
hdiutil create \
    -volname "Noctara" \
    -srcfolder "$DMG_STAGE" \
    -ov \
    -format UDZO \
    "$DMG_PATH"

echo "Packaged: $APP_BUNDLE"
echo "DMG:      $DMG_PATH"
