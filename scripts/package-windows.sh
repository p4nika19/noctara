#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BINARY="${1:-$REPO_ROOT/build/noctara.exe}"
BASE_VERSION="$(sed -n 's/^set_version("\([^"]*\)".*/\1/p' "$REPO_ROOT/xmake.lua" | head -n1)"
BASE_VERSION="${BASE_VERSION:-0.1.0}"
COMMIT_COUNT="$(git -C "$REPO_ROOT" rev-list --count HEAD 2>/dev/null || echo 0)"
COMMIT_SHA="$(git -C "$REPO_ROOT" rev-parse --short HEAD 2>/dev/null || echo dev)"
if [[ "$COMMIT_COUNT" -le 1 && -n "${GITHUB_RUN_NUMBER:-}" ]]; then
    COMMIT_COUNT="$GITHUB_RUN_NUMBER"
fi
BUILD_NUM=$(( COMMIT_COUNT % 65535 ))
if [[ -n "${2:-}" ]]; then
    VERSION="$2"
else
    VERSION="${BASE_VERSION}-r${COMMIT_COUNT}-${COMMIT_SHA}"
fi
FILE_VERSION="${BASE_VERSION}.${BUILD_NUM}"
OUT_DIR="${3:-$REPO_ROOT/build/dist}"
MINGW_PREFIX="${4:-${MINGW_PREFIX:-/clang64}}"

if [[ ! -f "$BINARY" ]]; then
    echo "error: binary not found: $BINARY" >&2
    exit 1
fi
BINARY="$(cd "$(dirname "$BINARY")" && pwd)/$(basename "$BINARY")"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

WINDEPLOYQT=""
for candidate in \
    "$MINGW_PREFIX/bin/windeployqt-qt6.exe" \
    "$MINGW_PREFIX/bin/windeployqt6.exe" \
    "$MINGW_PREFIX/share/qt6/bin/windeployqt.exe" \
    "$MINGW_PREFIX/bin/windeployqt.exe"; do
    if [[ -x "$candidate" ]]; then
        WINDEPLOYQT="$candidate"
        break
    fi
done
if [[ -z "$WINDEPLOYQT" ]]; then
    echo "error: windeployqt6 not found under MINGW_PREFIX='$MINGW_PREFIX'" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
STAGE="$OUT_DIR/Noctara"
rm -rf "$STAGE"
mkdir -p "$STAGE"

cp "$BINARY" "$STAGE/noctara.exe"

# Deploy Qt 6 DLLs, QML modules, image/multimedia/platform plugins.
"$WINDEPLOYQT" \
    --release \
    --no-compiler-runtime \
    --no-system-d3d-compiler \
    --no-opengl-sw \
    --qmldir "$REPO_ROOT/src/qml" \
    "$STAGE/noctara.exe"

# Ensure all Qt TLS backend plugins (including OpenSSL for QSslSocket / Google Cast) are present.
if [[ -d "$MINGW_PREFIX/share/qt6/plugins/tls" ]]; then
    mkdir -p "$STAGE/tls"
    cp -n "$MINGW_PREFIX/share/qt6/plugins/tls/"*.dll "$STAGE/tls/" 2>/dev/null || true
fi

# MSYS2's Qt6Core.dll compiles in share/qt6/{plugins,qml,translations}; point Qt to the deployed layout.
cat > "$STAGE/qt.conf" <<'EOF'
[Paths]
Prefix = .
Plugins = .
QmlImports = qml
Translations = translations
EOF

# Copy all transitive runtime DLLs from MSYS2 CLANG64 (FFmpeg, curl, OpenSSL, libarchive, taglib, etc.).
# Iterates over the executable and all deployed Qt plugins/DLLs until closure converges.
copy_mingw_deps() {
    local changed=1
    while [[ "$changed" -ne 0 ]]; do
        changed=0
        while IFS= read -r -d '' bin; do
            while IFS= read -r dll; do
                [[ -z "$dll" ]] && continue
                local base
                base="$(basename "$dll")"
                if [[ ! -f "$STAGE/$base" ]]; then
                    cp "$dll" "$STAGE/$base"
                    changed=1
                fi
            done < <(ldd "$bin" 2>/dev/null | awk -v prefix="$MINGW_PREFIX" 'index($3, prefix) == 1 { print $3 }')
        done < <(find "$STAGE" \( -name '*.exe' -o -name '*.dll' \) -print0)
    done
}
copy_mingw_deps

# Include OpenSSL/Qt license notice and clean up stray debug symbols if any.
find "$STAGE" -name '*.debug' -delete || true

# 1. Portable ZIP archive
ZIP_NAME="Noctara-${VERSION}-windows-x64-portable.zip"
ZIP_PATH="$OUT_DIR/$ZIP_NAME"
rm -f "$ZIP_PATH"
(
    cd "$OUT_DIR"
    if command -v zip >/dev/null 2>&1; then
        zip -qr -9 "$ZIP_NAME" Noctara
    elif command -v 7z >/dev/null 2>&1; then
        7z a -tzip -mx=9 "$ZIP_NAME" Noctara >/dev/null
    else
        powershell.exe -NoProfile -Command "Compress-Archive -Path 'Noctara' -DestinationPath '$(cygpath -w "$ZIP_PATH")' -Force"
    fi
)

# 2. Inno Setup installer (.exe), when ISCC.exe is installed (preinstalled on GitHub Actions windows-latest).
ISCC=""
for candidate in \
    "/c/Program Files (x86)/Inno Setup 6/ISCC.exe" \
    "/c/Program Files/Inno Setup 6/ISCC.exe"; do
    if [[ -x "$candidate" ]]; then
        ISCC="$candidate"
        break
    fi
done
if [[ -z "$ISCC" ]] && command -v iscc >/dev/null 2>&1; then
    ISCC="$(command -v iscc)"
fi

SETUP_PATH="$OUT_DIR/Noctara-${VERSION}-windows-x64-setup.exe"
if [[ -n "$ISCC" ]]; then
    WIN_STAGE="$(cygpath -w "$STAGE")"
    WIN_OUT="$(cygpath -w "$OUT_DIR")"
    WIN_ISS="$(cygpath -w "$REPO_ROOT/scripts/noctara.iss")"
    MSYS2_ARG_CONV_EXCL="/D" "$ISCC" \
        "/DAppVersion=$VERSION" \
        "/DAppFileVersion=$FILE_VERSION" \
        "/DStageDir=$WIN_STAGE" \
        "/DOutDir=$WIN_OUT" \
        "$WIN_ISS"
    echo "Installer: $SETUP_PATH"
else
    echo "note: Inno Setup (ISCC.exe) not found; skipped installer generation" >&2
fi

echo "Staged:    $STAGE"
echo "Portable:  $ZIP_PATH"
