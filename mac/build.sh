#!/bin/sh
# Builds gvcap-cli on macOS. Requires the Xcode command line tools and Homebrew.
set -e
cd "$(dirname "$0")"
command -v c++ >/dev/null 2>&1 || { echo "Apple command line tools missing. Run:  xcode-select --install"; exit 1; }
command -v brew >/dev/null 2>&1 || { echo "Homebrew missing. Install it from https://brew.sh and run this script again."; exit 1; }
for p in libusb ffmpeg pkg-config; do brew list "$p" >/dev/null 2>&1 || brew install "$p"; done
make clean >/dev/null 2>&1 || true
make
echo
./gvcap-cli selftest /tmp/gvcap_selftest.avi && rm -f /tmp/gvcap_selftest.avi /tmp/gvcap_selftest.avi.ref.uyvy
echo
echo "Done. Try:  ./gvcap-cli probe"
