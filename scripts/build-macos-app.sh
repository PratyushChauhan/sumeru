#!/usr/bin/env bash
# Inputs: [out-dir] (default dist-macos); SUMERU_CMAKE_ARGS (extra CMake flags, e.g. offline
# FETCHCONTENT_SOURCE_DIR_*). Needs CMake 3.25+, Ninja, clang (C++23) and Swift 5.10+.
# Outputs: <out>/Sumeru.app (universal SwiftUI shell + C++ engine, ad-hoc signed)
#          and <out>/sumeru_<version>_universal.dmg, plus <out>/sumeru (universal engine) for CLI assets.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT="${1:-dist-macos}"
VERSION=$(jq -r .version package.json)
APP="$OUT/Sumeru.app"
rm -rf "$APP" && mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Helpers" "$APP/Contents/Resources/marketplace" "$APP/Contents/Library/LaunchAgents"

# C++ engine, one build per arch (each links its own static OpenSSL), then one universal binary.
for a in arm64 x86_64; do
  # shellcheck disable=SC2086 # SUMERU_CMAKE_ARGS holds several flags
  cmake -S . -B "build-release-$a" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$a" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DSUMERU_LINT=OFF -DSUMERU_BUNDLED_OPENSSL=ON ${SUMERU_CMAKE_ARGS:-}
  cmake --build "build-release-$a" --target sumeru
done
lipo -create -output "$OUT/sumeru" build-release-{arm64,x86_64}/engine/sumeru
strip "$OUT/sumeru"
cp "$OUT/sumeru" "$APP/Contents/Helpers/sumeru"

# SwiftUI shell, both arches.
for a in arm64 x86_64; do
  swift build -c release --package-path macos --product Sumeru --triple "$a-apple-macosx14.0" \
    -Xswiftc -Osize -Xswiftc -cross-module-optimization -Xlinker -dead_strip
done
lipo -create -output "$APP/Contents/MacOS/Sumeru" macos/.build/{arm64,x86_64}-apple-macosx/release/Sumeru
strip "$APP/Contents/MacOS/Sumeru"

sed "s/__VERSION__/$VERSION/g" macos/Resources/Info.plist > "$APP/Contents/Info.plist"
cp macos/Resources/com.sumeru.app.login.plist "$APP/Contents/Library/LaunchAgents/"
cp macos/Resources/icon.icns "$APP/Contents/Resources/icon.icns"
cp src/lib/marketplace.json "$APP/Contents/Resources/"
cp src/assets/marketplace/* "$APP/Contents/Resources/marketplace/"

# Ad-hoc sign helper first, then the bundle (seals resources; Developer ID would replace "-").
codesign --force --sign - --options runtime "$APP/Contents/Helpers/sumeru"
codesign --force --sign - --options runtime "$APP"
codesign --verify --deep --strict "$APP"

DMG="$OUT/sumeru_${VERSION}_universal.dmg"
STAGE=$(mktemp -d)
cp -R "$APP" "$STAGE/" && ln -s /Applications "$STAGE/Applications"
rm -f "$DMG"
hdiutil create -volname Sumeru -srcfolder "$STAGE" -ov -format ULMO "$DMG" >/dev/null
rm -rf "$STAGE"
echo "$DMG"
