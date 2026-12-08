#!/bin/sh
# Builds a self-contained GVCap.app for distribution and zips it into ../dist/.
# FFmpeg (only the HuffYUV encoder, LGPL) and libusb (LGPL) are built from source as static libraries and linked
# into the app, so it runs on any Apple silicon Mac with macOS 13 or later; no Homebrew needed by the user.
# Needs the Xcode command line tools and an internet connection the first time (to download the sources).
set -e
cd "$(dirname "$0")"
ROOT="$(pwd)"
VERSION="0.3"
FFMPEG_VER="7.1.1"
LIBUSB_VER="1.0.27"
MINOS="13.0"
ARCH="arm64"
DEPS="$(pwd)/build/release-deps"
CC="clang -arch $ARCH -mmacosx-version-min=$MINOS"
mkdir -p "$DEPS/src" "$DEPS/prefix"
command -v swiftc >/dev/null 2>&1 || { echo "swiftc missing. Run:  xcode-select --install"; exit 1; }

# ---- libusb (static) ----
if [ ! -f "$DEPS/prefix/lib/libusb-1.0.a" ]; then
  echo "== libusb $LIBUSB_VER"
  cd "$DEPS/src"
  curl -fsSL -o libusb.tar.bz2 "https://github.com/libusb/libusb/releases/download/v$LIBUSB_VER/libusb-$LIBUSB_VER.tar.bz2"
  tar xjf libusb.tar.bz2 && cd "libusb-$LIBUSB_VER"
  CC="$CC" ./configure --prefix="$DEPS/prefix" --enable-static --disable-shared --disable-dependency-tracking >/dev/null
  make -j"$(sysctl -n hw.ncpu)" >/dev/null && make install >/dev/null
  cd "$ROOT"
fi

# ---- FFmpeg: libavcodec + libavutil with only the HuffYUV encoder (static, LGPL) ----
if [ ! -f "$DEPS/prefix/lib/libavcodec.a" ]; then
  echo "== FFmpeg $FFMPEG_VER (HuffYUV encoder only)"
  cd "$DEPS/src"
  curl -fsSL -o ffmpeg.tar.xz "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz"
  tar xJf ffmpeg.tar.xz && cd "ffmpeg-$FFMPEG_VER"
  ./configure --prefix="$DEPS/prefix" --cc=clang --arch=$ARCH --extra-cflags="-arch $ARCH -mmacosx-version-min=$MINOS" \
    --extra-ldflags="-arch $ARCH -mmacosx-version-min=$MINOS" --enable-static --disable-shared \
    --disable-everything --enable-encoder=huffyuv --disable-programs --disable-doc --disable-network \
    --disable-autodetect --disable-avformat --disable-avdevice --disable-avfilter --disable-swscale \
    --disable-swresample --disable-debug >/dev/null
  make -j"$(sysctl -n hw.ncpu)" >/dev/null && make install >/dev/null
  cd "$ROOT"
fi
cd "$ROOT"

# ---- the app ----
echo "== GVCap $VERSION"
OBJ="build/release-obj"; rm -rf "$OBJ"; mkdir -p "$OBJ"
CFLAGS="-std=c++17 -O2 -Wall -Wno-deprecated-declarations -arch $ARCH -mmacosx-version-min=$MINOS -I$DEPS/prefix/include -I$DEPS/prefix/include/libusb-1.0"
for f in engine.cpp analysis.cpp ../mac/gvusb2.cpp ../mac/huffyuv.cpp ../src/recorder.cpp ../src/avi.cpp ../src/asyncfile.cpp; do
  c++ $CFLAGS -c "$f" -o "$OBJ/$(basename "$f" .cpp).o"
done
APP="build/release/GVCap.app"; rm -rf build/release; mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -O -parse-as-library -target $ARCH-apple-macos$MINOS -import-objc-header engine.h App.swift "$OBJ"/*.o \
  "$DEPS/prefix/lib/libavcodec.a" "$DEPS/prefix/lib/libavutil.a" "$DEPS/prefix/lib/libusb-1.0.a" -lc++ \
  -framework IOKit -framework CoreFoundation -framework Security -framework AudioToolbox -framework AppKit -framework SwiftUI \
  -o "$APP/Contents/MacOS/GVCap"
# same Info.plist and icon as the development build
sh ./build.sh --plist-only "$APP"
mkdir -p "$APP/Contents/Resources/Licenses"
cp ../LICENSE "$APP/Contents/Resources/Licenses/GVCap-GPL-3.0.txt"
cp "$DEPS/src/ffmpeg-$FFMPEG_VER/COPYING.LGPLv2.1" "$APP/Contents/Resources/Licenses/FFmpeg-LGPL-2.1.txt"
cp "$DEPS/src/libusb-$LIBUSB_VER/COPYING" "$APP/Contents/Resources/Licenses/libusb-LGPL-2.1.txt"

# only system libraries may be linked
if otool -L "$APP/Contents/MacOS/GVCap" | tail -n +2 | grep -v -e "^\s*/usr/lib/" -e "^\s*/System/"; then
  echo "ERROR: the app links a library that is not part of macOS (see above)"; exit 1
fi
codesign --force --deep -s - "$APP"
mkdir -p ../dist
ZIP="../dist/GVCap-$VERSION-macOS-AppleSilicon.zip"; rm -f "$ZIP"
ditto -c -k --keepParent "$APP" "$ZIP"
echo "OK: $(cd ../dist && pwd)/$(basename "$ZIP")  ($(du -h "$ZIP" | cut -f1))"
# disk image with the usual installer window: background, the app on the left, Applications on the right.
# dmgbuild (Python) writes the window layout directly, without scripting the Finder.
DMG="../dist/GVCap-$VERSION-macOS-AppleSilicon.dmg"; rm -f "$DMG"
DMGENV="build/dmgenv"
[ -x "$DMGENV/bin/dmgbuild" ] || { python3 -m venv "$DMGENV" && "$DMGENV/bin/pip" install -q dmgbuild; }
tiffutil -cathidpicheck dmg/background.png dmg/background@2x.png -out build/release/background.tiff 2>/dev/null
"$DMGENV/bin/dmgbuild" -s dmg/settings.py -D app="$APP" -D background=build/release/background.tiff \
  -D icon=icon/AppIcon.icns "GVCap $VERSION" "$DMG" >/dev/null
echo "OK: $(cd ../dist && pwd)/$(basename "$DMG")  ($(du -h "$DMG" | cut -f1))"
otool -L "$APP/Contents/MacOS/GVCap"
