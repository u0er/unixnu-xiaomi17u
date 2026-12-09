#!/bin/bash
# Build the Nezha SpringBoard shim (NezhaStatusBar dylib) with Xcode's iPhoneOS SDK.
# Every *.c/*.m in this directory is linked into one dylib; the fw pack installs it as
# /System/Library/Extensions/NativeAdrenoMetal.bundle/NezhaStatusBar and SpringBoard
# dlopens it (see fw files.txt restore-driver-06).
set -euo pipefail
cd "$(dirname "$0")"
out=${OUT:-out}
mkdir -p "$out"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
MIN=16.0
ARCH=arm64

# Same dylib the device already loads: arm64 Mach-O dylib, iOS 16 min.
common=(-target "$ARCH-apple-ios$MIN" -isysroot "$SDK" -O2 -fobjc-arc -fmodules
        -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations -Wno-nullability-completeness)

# objc_msgSend and friends come from libobjc; UIKit/Foundation/QuartzCore for the layout hooks.
frameworks=(-framework UIKit -framework Foundation -framework QuartzCore
            -framework CoreGraphics -framework CoreFoundation -framework Metal)
ios_libs=(-framework IOSurface -framework ImageIO -framework CoreText)

# Never link the private SpringBoard framework: everything private is reached through
# objc_getClass/sel_registerName at runtime.

echo "SDK        = $SDK"
echo "dylib out  = $out/NezhaStatusBar"

srcs=(statusbar.c island.c island_element.c media_routes.c metal_ios16.c
      wallpaper_poster_boot.c wallpaper_render_hook.c
      metal_stitching.m metal_texture_layout.m wallpaper_location.m)

xcrun --sdk iphoneos clang "${common[@]}" -dynamiclib -install_name @rpath/NezhaStatusBar \
    -o "$out/NezhaStatusBar" "${srcs[@]}" "${frameworks[@]}" "${ios_libs[@]}"

xcrun --sdk iphoneos codesign --force --sign - "$out/NezhaStatusBar" 2>/dev/null || true
ls -la "$out/NezhaStatusBar"
xcrun --sdk iphoneos llvm-objdump --macho --private-headers "$out/NezhaStatusBar" | head -30 || true
sha256sum "$out/NezhaStatusBar"
