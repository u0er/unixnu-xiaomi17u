#!/usr/bin/env bash
# macOS-only. Produces an unsigned/ad-hoc-signed IPA for the Nezha device.
#
#   ./scripts/build_unsigned_ipa.sh [output-dir]
#
# Requirements: Xcode 15+, xcodegen (brew install xcodegen), zip, codesign.
# The host that owns this repo is Windows and has no swiftc/xcodebuild; this
# script is the macOS build gate, it is not runnable there.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:-$ROOT/artifacts/build}"
DERIVED="$OUT/DerivedData"
SCHEME="IslandTimer"
BUNDLE_ID="com.nezha.islandtimer"
EXT_BUNDLE_ID="com.nezha.islandtimer.widget"

need() { command -v "$1" >/dev/null 2>&1 || { echo "missing: $1" >&2; exit 2; }; }
need xcodebuild
need xcodegen
need codesign
need zip

mkdir -p "$OUT"
cd "$ROOT"

echo "[1/6] xcodegen"
xcodegen generate --spec project.yml

echo "[2/6] xcodebuild (unsigned)"
xcodebuild \
  -project "$ROOT/IslandTimer.xcodeproj" \
  -scheme "$SCHEME" \
  -configuration Release \
  -sdk iphoneos \
  -destination 'generic/platform=iOS' \
  -derivedDataPath "$DERIVED" \
  CODE_SIGNING_ALLOWED=NO \
  CODE_SIGNING_REQUIRED=NO \
  CODE_SIGN_IDENTITY="" \
  build

APP="$DERIVED/Build/Products/Release-iphoneos/IslandTimer.app"
APPEX="$APP/PlugIns/IslandTimerWidget.appex"
[ -d "$APP" ] || { echo "missing app: $APP" >&2; exit 3; }
[ -d "$APPEX" ] || { echo "missing appex: $APPEX" >&2; exit 3; }

echo "[3/6] plist contract"
/usr/libexec/PlistBuddy -c "Print :NSSupportsLiveActivities" "$APP/Info.plist" | grep -qx true
/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APP/Info.plist" | grep -qx "$BUNDLE_ID"
/usr/libexec/PlistBuddy -c "Print :NSExtension:NSExtensionPointIdentifier" "$APPEX/Info.plist" \
  | grep -qx "com.apple.widgetkit-extension"
/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APPEX/Info.plist" | grep -qx "$EXT_BUNDLE_ID"

echo "[4/6] ad-hoc sign (nested first)"
codesign --force --sign - --timestamp=none "$APPEX"
codesign --force --sign - --timestamp=none "$APP"
codesign --verify --deep --strict --verbose=2 "$APP"

echo "[5/6] package"
rm -rf "$OUT/Payload" "$OUT/IslandTimer-unsigned.ipa"
mkdir -p "$OUT/Payload"
cp -R "$APP" "$OUT/Payload/IslandTimer.app"
(cd "$OUT" && zip -qry IslandTimer-unsigned.ipa Payload)

echo "[6/6] static inspect"
python3 "$ROOT/scripts/inspect_ipa.py" "$OUT/IslandTimer-unsigned.ipa" --json "$OUT/inspect_ipa.json"

shasum -a 256 "$OUT/IslandTimer-unsigned.ipa" | tee "$OUT/IslandTimer-unsigned.ipa.sha256"
echo "IPA: $OUT/IslandTimer-unsigned.ipa"