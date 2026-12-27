#!/usr/bin/env bash
# Package the ENVLP desktop app for distribution.
#
#   bash tools/make_dist.sh                       # build (Release) and package
#   bash tools/make_dist.sh --no-build            # package an existing build
#   bash tools/make_dist.sh -DENVLP_DEPS_PREFIX=~/local/deps
#
# The result lands in dist/:
#   Linux   envlp-<version>-linux-x86_64.tar.gz   (binary + assets + examples)
#   macOS   envlp-<version>-macos.zip             (the .app bundle) and
#           envlp-<version>-macos.dmg             (a disk image, if hdiutil is
#                                                 available)
#
# On Windows use tools/make_portable.ps1 instead: it computes the MinGW runtime
# DLL closure, which is what a Windows build has to ship.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
# Where the build lives. ENVLP_DIST_BUILD wins; otherwise prefer the repo
# convention (cmake -B build) when it exists, falling back to the packaging
# directory. An earlier revision defaulted to build-dist unconditionally, so
# `--no-build` over a normal `cmake -B build` staged from a directory that
# does not exist and the packaging step died.
BUILD="${ENVLP_DIST_BUILD:-}"
if [ -z "$BUILD" ]; then
    if [ -d "$ROOT/build" ]; then BUILD="$ROOT/build"
    else BUILD="$ROOT/build-dist"; fi
fi
DIST="$ROOT/dist"
DO_BUILD=1
CMAKE_ARGS=()

while [ $# -gt 0 ]; do
    case "$1" in
    --no-build) DO_BUILD=0; shift ;;
    -D*) CMAKE_ARGS+=("$1"); shift ;;
    -h|--help) sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) CMAKE_ARGS+=("$1"); shift ;;
    esac
done

say() { printf '\n=== %s ===\n' "$*" >&2; }

VERSION=$(sed -n 's/^project(ENVLP VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
[ -n "$VERSION" ] || { echo "cannot read the version from CMakeLists.txt" >&2; exit 1; }

case "$(uname -s)" in
    Darwin) PLATFORM=macos ;;
    Linux)  PLATFORM=linux ;;
    *) echo "unsupported platform: $(uname -s) (use tools/make_portable.ps1 on Windows)" >&2; exit 1 ;;
esac
ARCH=$(uname -m)

if [ "$DO_BUILD" = 1 ]; then
    say "configuring and building (Release)"
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release "${CMAKE_ARGS[@]}"
    cmake --build "$BUILD" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
fi

say "staging"
STAGE="$BUILD/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"

if [ "$PLATFORM" = macos ]; then
    # The bundle carries the icon, the assets and the Info.plist.
    cp -R "$BUILD/bin/ENVLP.app" "$STAGE/"
    # The examples travel next to the app so a fresh install has something to
    # open straight away.
    mkdir -p "$STAGE/ENVLP.app/Contents/Resources/examples"
    # Both circuit formats and the model library: the Windows package and the
    # web build ship all three; an earlier revision shipped only the legacy
    # .scx files, so this package carried none of the current format.
    cp "$ROOT"/examples/*.scx "$ROOT"/examples/*.envlp "$ROOT"/examples/*.lib \
       "$STAGE/ENVLP.app/Contents/Resources/examples/"
    cp "$ROOT/resources/envlp.desktop" "$STAGE/" 2>/dev/null || true
    PKG="envlp-$VERSION-macos"
    rm -f "$DIST/$PKG.zip" "$DIST/$PKG.dmg"
    ( cd "$STAGE" && zip -qr "$DIST/$PKG.zip" ENVLP.app )
    if command -v hdiutil > /dev/null 2>&1; then
        say "building the disk image"
        hdiutil create -quiet -volname "ENVLP $VERSION" -srcfolder "$STAGE" \
            -ov -format UDZO "$DIST/$PKG.dmg" || true
    fi
else
    cp "$BUILD/bin/ENVLP" "$STAGE/"
    cp -R "$BUILD/bin/mathjax" "$STAGE/" 2>/dev/null || true
    cp -R "$BUILD/bin/plotly" "$STAGE/" 2>/dev/null || true
    mkdir -p "$STAGE/examples"
    cp "$ROOT"/examples/*.scx "$ROOT"/examples/*.envlp "$ROOT"/examples/*.lib \
       "$STAGE/examples/"
    cp "$ROOT/resources/envlp.desktop" "$STAGE/" 2>/dev/null || true
    PKG="envlp-$VERSION-linux-$ARCH"
    rm -f "$DIST/$PKG.tar.gz"
    tar -czf "$DIST/$PKG.tar.gz" -C "$STAGE" .
fi

say "done"
ls -la "$DIST" | sed -n '1,20p'
