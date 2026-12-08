# gvcap-cli (command line)

Lossless VHS capture with the I-O DATA GV-USB2 on macOS without a system driver: the program talks to the
device directly over USB (libusb) and records AVI with HuffYUV 4:2:2 video and 48 kHz PCM audio.
The GVCap app in `../macapp` uses the same driver and engine; this tool is kept for diagnostics.

## Install (once)
1. Apple command line tools: `xcode-select --install`
2. Homebrew: https://brew.sh
3. In this folder: `./build.sh` (installs libusb, ffmpeg and pkg-config, builds and runs a self-test)

## Usage
1. `./gvcap-cli probe` — finds the device, initializes it and shows the signal status.
2. `./gvcap-cli test --seconds 30 --preview` — receives video and audio without recording, with preview and stats.
3. `./gvcap-cli record --preview` — records to `~/Movies/GVCap` until Ctrl+C and leaves a `.txt` report next to the AVI.
4. `./gvcap-cli dump` — USB diagnostics: what arrives during 3 seconds, plus the bridge and decoder registers.
5. `./check.sh ~/Movies/GVCap/VHS_XXXX_raw.avi` — checks a recorded AVI: full decode, interlacing, levels and
   audio, and extracts three frames into a `..._check` folder next to the AVI.

Run `./gvcap-cli` without arguments to list all options (input, standard, proc amp registers, folder, duration…).
