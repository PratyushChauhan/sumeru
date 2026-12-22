#!/usr/bin/env bash
# Inputs: none. Outputs: `swift test` for macos/ (adds the Command Line Tools' Testing.framework
# search paths when Xcode is not installed; with Xcode, plain `swift test` already works).
# The RealEngine suite runs against `build/engine/sumeru` (or $SUMERU_ENGINE) when it is built,
# with a throwaway config dir and in-memory secrets.
set -euo pipefail
cd "$(dirname "$0")/../macos"
E=${SUMERU_ENGINE:-$PWD/../build/engine/sumeru}
if [ -x "$E" ]; then
  export SUMERU_ENGINE=$E SUMERU_SECRETS=memory SUMERU_CONFIG_DIR
  SUMERU_CONFIG_DIR=$(mktemp -d)
  trap 'rm -rf "$SUMERU_CONFIG_DIR"' EXIT
fi
F=/Library/Developer/CommandLineTools/Library/Developer/Frameworks
if ! xcodebuild -version >/dev/null 2>&1 && [ -d "$F" ]; then
  L=/Library/Developer/CommandLineTools/Library/Developer/usr/lib
  swift test -Xswiftc "-F$F" -Xlinker "-F$F" -Xlinker -rpath -Xlinker "$F" -Xlinker -rpath -Xlinker "$L"
  exit
fi
swift test
