#!/bin/sh
# Builds GVCap.app (SwiftUI front end + C++ engine). Requires the Xcode command line tools
# and Homebrew with libusb, ffmpeg and pkg-config (same as gvcap-cli).
set -e
cd "$(dirname "$0")"
# --plist-only APP: writes the Info.plist and icon into APP (used by release.sh) and stops
if [ "${1:-}" = "--plist-only" ]; then APP="$2"; else
# development loop: a release build can be requested through _dev (see dev.sh)
if [ -f _dev/release-request ]; then rm -f _dev/release-request; exec sh ./release.sh; fi
command -v swiftc >/dev/null 2>&1 || { echo "swiftc missing. Run:  xcode-select --install"; exit 1; }
command -v brew >/dev/null 2>&1 || { echo "Homebrew missing (https://brew.sh)"; exit 1; }
for p in libusb ffmpeg pkg-config; do brew list "$p" >/dev/null 2>&1 || brew install "$p"; done
PKGS="libusb-1.0 libavcodec libavutil"
CFLAGS="-std=c++17 -O2 -Wall -Wno-deprecated-declarations $(pkg-config --cflags $PKGS)"
LIBS="$(pkg-config --libs $PKGS)"
mkdir -p build
for f in engine.cpp analysis.cpp ../mac/gvusb2.cpp ../mac/huffyuv.cpp ../src/recorder.cpp ../src/avi.cpp ../src/asyncfile.cpp; do
  o="build/$(basename "$f" .cpp).o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ engine.h -nt "$o" ] || [ ../mac/gvusb2.h -nt "$o" ] || [ ../src/recorder.h -nt "$o" ] || [ analysis.h -nt "$o" ]; then
    echo "c++ $f"; c++ $CFLAGS -c "$f" -o "$o"
  fi
done
APP="GVCap.app"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
echo "swiftc App.swift"
swiftc -O -parse-as-library -import-objc-header engine.h App.swift build/*.o $LIBS -lc++ \
  -framework AudioToolbox -framework AppKit -framework SwiftUI -o "$APP/Contents/MacOS/GVCap"
fi
cat > "$APP/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>GVCap</string>
  <key>CFBundleDisplayName</key><string>GVCap</string>
  <key>CFBundleIdentifier</key><string>io.github.gvcap</string>
  <key>CFBundleExecutable</key><string>GVCap</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>0.3</string>
  <key>CFBundleVersion</key><string>3</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHumanReadableCopyright</key><string>Lossless VHS capture for the I-O DATA GV-USB2 on macOS.</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSPrincipalClass</key><string>NSApplication</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.video</string>
</dict></plist>
P
cp icon/AppIcon.icns "$APP/Contents/Resources/AppIcon.icns"
touch "$APP"                                   # makes Finder and the Dock pick up a new icon
[ "${1:-}" = "--plist-only" ] && exit 0
codesign --force -s - "$APP" >/dev/null 2>&1 || true
echo "OK: $(pwd)/$APP"
