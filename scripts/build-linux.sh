#!/usr/bin/env bash
# Builds the Linux desktop app (C++ `sumeru` engine + `sumeru-gui` host + Svelte UI + docs) and
# packages it into dist-linux/: .deb and .rpm (CPack, see linux/CMakeLists.txt) and an AppImage
# (linuxdeploy + its GTK plugin + appimagetool + the type2 runtime, each pinned by SHA-256).
# Runs on x86_64 or aarch64. The packages need at least the build machine's glibc, so CI and releases
# run this in linux/Dockerfile (Ubuntu 22.04).
#
# On Ubuntu 24.04, development and packaging need these apt packages:
#   clang-20 clang-tidy-20 cppcheck ninja-build pkg-config libssl-dev libsecret-1-dev libwebkit2gtk-4.1-dev
#   libayatana-appindicator3-dev dpkg-dev rpm file patchelf desktop-file-utils squashfs-tools python3
#   (libclang-rt-20-dev for -DSUMERU_SANITIZE=ON test builds; python3 runs the GUI tests' fake engine; xvfb too for screenshots of the GUI)
# plus CMake >= 3.31 (glaze 9 needs it; Ubuntu 24.04 ships 3.28: `pip install -r cmake/requirements.txt`) and
# Node.js 20+ (`npm ci`). Ubuntu 24.04's clang 18 lacks std::expected with libstdc++ 13: use
# clang 20 (CXX=clang++-20 and clang-tidy-20 as clang-tidy).
#
# Env: CXX (default clang++), CMAKE_ARGS (extra configure args, e.g. -DSUMERU_LINT=OFF or
# FETCHCONTENT_SOURCE_DIR_*), SKIP_WEB=1 (reuse dist/ and docs/.vitepress/dist), SKIP_APPIMAGE=1.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build-linux-release"
OUT="$ROOT/dist-linux"
TOOLS="$BUILD/tools"
cd "$ROOT"

if [[ "${SKIP_WEB:-}" != 1 ]]; then
  npm ci
  npm run build
  npm run docs:build  # to docs/.vitepress/dist, ignored by git and ESLint
fi

# shellcheck disable=SC2086 # CMAKE_ARGS is a list of arguments
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
  -DCMAKE_SKIP_INSTALL_ALL_DEPENDENCY=ON ${CMAKE_ARGS:-}
cmake --build "$BUILD" --target sumeru sumeru-gui
rm -rf "$OUT"
mkdir -p "$OUT"
cpack --config "$BUILD/CPackConfig.cmake" -B "$OUT"
rm -rf "$OUT/_CPack_Packages"
[[ "${SKIP_APPIMAGE:-}" == 1 ]] && exit 0

# --- AppImage ---------------------------------------------------------------------------------
ARCH="$(uname -m)"
case "$ARCH" in
  x86_64)
    DEB_ARCH=amd64
    LINUXDEPLOY_SHA=c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d
    APPIMAGETOOL_SHA=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
    RUNTIME_SHA=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d ;;
  aarch64)
    DEB_ARCH=aarch64
    LINUXDEPLOY_SHA=620095110d693282b8ebeb244a95b5e911cf8f65f76c88b4b47d16ae6346fcff
    APPIMAGETOOL_SHA=f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158
    RUNTIME_SHA=00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444 ;;
  *) echo "build-linux.sh: no AppImage tools pinned for $ARCH" >&2; exit 1 ;;
esac
GTK_PLUGIN_SHA=b0f4cbc684a0103a9651f0955b635eaea0096b3a66c0f5a2c2aa337960375171

# Inputs: file name in $TOOLS, URL, SHA-256. Outputs: the verified, executable file (cached).
fetch() {
  local file="$TOOLS/$1"
  mkdir -p "$TOOLS"
  if ! echo "$3  $file" | sha256sum -c --status 2>/dev/null; then
    curl -fsSL --retry 3 "$2" -o "$file"
    echo "$3  $file" | sha256sum -c --quiet
  fi
  chmod +x "$file"
}
fetch linuxdeploy "https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-$ARCH.AppImage" "$LINUXDEPLOY_SHA"
fetch linuxdeploy-plugin-gtk.sh "https://raw.githubusercontent.com/linuxdeploy/linuxdeploy-plugin-gtk/7a3fbc31a9e5075073ff8790f26effbac5f84453/linuxdeploy-plugin-gtk.sh" "$GTK_PLUGIN_SHA"
fetch appimagetool "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-$ARCH.AppImage" "$APPIMAGETOOL_SHA"
fetch runtime "https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-$ARCH" "$RUNTIME_SHA"

APPDIR="$BUILD/AppDir"
rm -rf "$APPDIR"
DESTDIR="$APPDIR" cmake --install "$BUILD" --prefix /usr --component app

# WebKitGTK runs helper processes from a path compiled into libwebkit2gtk. Bundle them at the
# same path, then (below) rewrite "/usr" to "././" (same length) in the library so the path is
# relative, and have AppRun start the GUI from $APPDIR/usr. CLI commands keep the caller's cwd.
WEBKIT_DIR="$(pkg-config --variable=libdir webkit2gtk-4.1)/webkit2gtk-4.1"
mkdir -p "$APPDIR$WEBKIT_DIR" "$APPDIR/apprun-hooks"
cp -a "$WEBKIT_DIR/." "$APPDIR$WEBKIT_DIR/"
rm -f "$APPDIR$WEBKIT_DIR/MiniBrowser"
cat > "$APPDIR/apprun-hooks/sumeru-webkit.sh" <<'EOF'
case " $* " in
  *" servers "* | *" keys "* | *" mcp-stdio "* | *" engine "*) ;;
  *) cd "$APPDIR/usr" ;;
esac
EOF

# linuxdeploy bundles the libraries of every ELF file already in the AppDir (both binaries, the
# WebKit helpers) plus GTK's modules and settings (plugin).
DEPLOY_GTK_VERSION=3 APPIMAGE_EXTRACT_AND_RUN=1 PATH="$TOOLS:$PATH" "$TOOLS/linuxdeploy" \
  --appdir "$APPDIR" --plugin gtk \
  --desktop-file "$APPDIR/usr/share/applications/sumeru.desktop" \
  --icon-file "$APPDIR/usr/share/icons/hicolor/256x256/apps/sumeru.png"
find "$APPDIR" -name 'libwebkit2gtk-4.1.so*' -type f -exec sed -i -e 's|/usr|././|g' {} +
# linuxdeploy gives every ELF file under usr/lib the RUNPATH $ORIGIN; the nested ones need usr/lib.
# shellcheck disable=SC2016 # $ORIGIN is for the loader, not the shell
{
  patchelf --set-rpath '$ORIGIN/..' "$APPDIR/usr/lib/sumeru/sumeru" "$APPDIR/usr/lib/sumeru/sumeru-gui"
  find "$APPDIR$WEBKIT_DIR" -maxdepth 1 -type f -name 'WebKit*Process' -exec patchelf --set-rpath '$ORIGIN/../..' {} +
  patchelf --set-rpath '$ORIGIN/../../..' "$APPDIR$WEBKIT_DIR/injected-bundle/libwebkit2gtkinjectedbundle.so"
}
# Host libwayland must load, not a bundled copy: older copies break WebKit's EGL on newer Wayland
# compositors (EGL_BAD_PARAMETER). This replaces the Tauri app's LD_PRELOAD re-exec.
find "$APPDIR" -name 'libwayland-*.so*' -delete

ARCH="$ARCH" APPIMAGE_EXTRACT_AND_RUN=1 "$TOOLS/appimagetool" --no-appstream --runtime-file "$TOOLS/runtime" \
  "$APPDIR" "$OUT/sumeru_$(sed -n 's/^set(CPACK_PACKAGE_VERSION "\(.*\)")$/\1/p' "$BUILD/CPackConfig.cmake")_$DEB_ARCH.AppImage"
ls -l "$OUT"
