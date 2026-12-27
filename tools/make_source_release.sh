#!/usr/bin/env bash
# Assemble a source release for macOS and Linux.
#
#   bash tools/make_source_release.sh
#
# Produces dist/envlp-<version>-source.tar.gz: everything needed to build
# ENVLP on a Unix-like host -- the sources, the build scripts, the vendored
# MathJax/Plotly bundles, the example circuits and, if it has been built, the
# WebAssembly version of the app so it can be hosted as well.
#
# The Windows release is a different animal: it is a ready-to-run folder with
# the runtime DLLs, produced by tools/make_portable.ps1.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DIST="$ROOT/dist"
VERSION=$(sed -n 's/^project(ENVLP VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
[ -n "$VERSION" ] || { echo "cannot read the version from CMakeLists.txt" >&2; exit 1; }

say() { printf '\n=== %s ===\n' "$*" >&2; }

STAGE="$DIST/envlp-$VERSION-source"
rm -rf "$STAGE"
mkdir -p "$STAGE"

say "collecting the sources"
for item in CMakeLists.txt README.md .gitignore src resources examples tools; do
    [ -e "$ROOT/$item" ] && cp -R "$ROOT/$item" "$STAGE/"
done
# The test suite is not part of the public tree, but a source release can
# carry it so the user can run ctest.
[ -d "$ROOT/tests" ] && cp -R "$ROOT/tests" "$STAGE/"

if [ -f "$ROOT/web/envlp.js" ]; then
    say "including the browser build"
    cp -R "$ROOT/web" "$STAGE/web"
else
    say "no browser build found (run tools/build_web.sh) -- shipping the sources only"
    [ -d "$ROOT/web" ] && mkdir -p "$STAGE/web" && cp "$ROOT/web"/*.html "$ROOT/web"/*.css "$ROOT/web"/*.js "$ROOT/web"/README.md "$STAGE/web/" 2>/dev/null || true
fi

cat > "$STAGE/BUILD.txt" <<EOF
ENVLP $VERSION -- source release (macOS / Linux)
================================================

Build:

    cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build
    ./build/bin/ENVLP

Dependencies:

    Linux   sudo apt install build-essential cmake ninja-build pkg-config \\
                 libwxgtk3.2-dev libwebkit2gtk-4.0-dev libginac-dev \\
                 liblua5.4-dev libgmp-dev
             (Fedora: gcc-c++ cmake ninja-build pkgconf-pkg-config wxGTK3-devel \\
              webkit2gtk4-devel GiNaC-devel lua-devel gmp-devel)

    macOS   brew install cmake ninja pkg-config wxwidgets lua gmp
             Homebrew has no GiNaC, so build the symbolic dependencies once:
                 bash tools/build_deps.sh --prefix "\$HOME/local/deps"
             and configure with
                 -DENVLP_DEPS_PREFIX="\$HOME/local/deps"

The browser version (web/) is the same engine compiled to WebAssembly; it can
be served from any static web host. See web/README.md.

The sources are portable: the only platform-specific pieces are the Windows
resource script and the macOS bundle metadata, and neither is needed on Linux.
EOF

say "packing"
cd "$DIST"
tar -czf "envlp-$VERSION-source.tar.gz" "envlp-$VERSION-source"
rm -rf "$STAGE"
ls -la "$DIST"/envlp-$VERSION-source.tar.gz
du -sh "$DIST"/envlp-$VERSION-source.tar.gz
