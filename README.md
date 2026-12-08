# GVCap

**Lossless VHS capture for the I-O DATA GV-USB2 on macOS.**

![GVCap main window](docs/main-window.png)

GVCap brings the GV-USB2 — the USB capture device most often recommended on the digitalFAQ and VideoHelp forums —
to the Mac, with the capture discipline of AmaRecTV: lossless AVI, every frame accounted for, and audio that stays
in sync for the whole tape. No kernel extension or system driver is installed; GVCap talks to the device directly
over USB.

If you are digitizing VHS, Hi8 or Video8 tapes on a Mac and looked for an AmaRecTV or VirtualDub capture
alternative that works with the GV-USB2, this is it.

## Download

1. Download `GVCap-0.3-macOS-AppleSilicon.dmg` from [Releases](https://github.com/camilofabregas/GVCap/releases/latest)
   and open it.
2. Drag **GVCap** onto the **Applications** folder next to it. (A `.zip` with the same app is also available.)
3. The first time only: GVCap is not signed with an Apple developer certificate, so macOS asks for confirmation.
   - **macOS 15 Sequoia or later:** open GVCap, click **Done** in the warning, then go to
     **System Settings → Privacy & Security**, scroll down and click **Open Anyway**.
   - **macOS 13–14:** right-click GVCap in Applications, choose **Open**, then **Open** again.

Nothing else to install: the app includes everything it needs.

## Requirements

- An I-O DATA GV-USB2 (USB ID `04bb:0532`)
- macOS 13 Ventura or later
- A Mac with Apple silicon (Intel-based Macs have not been tested yet)
- About 30 GB of free disk space per hour of video

## Features

- **Lossless capture** to AVI 2.0 (OpenDML) with HuffYUV 4:2:2 video and 48 kHz / 16-bit PCM audio — the format
  VirtualDub, AviSynth and VapourSynth read natively.
- **Frame-accurate timeline.** Every frame the device delivers is written exactly once, in order. A null frame is
  inserted only when the device really skipped one, so the duration and A/V sync stay correct. Inserted, dropped,
  damaged and duplicated frames are counted live and logged with timecodes.
- **A/V sync without duplicated frames.** Video is the master clock; audio is resampled by a few ppm to follow the
  VCR instead of inserting or dropping frames.
- **All video standards** supported by the TW9910 decoder: NTSC-M, NTSC-J (no 7.5 IRE setup), NTSC 4.43, PAL-M,
  PAL-60, PAL B/D/G/H/I, PAL-N and SECAM, with auto-detection.
- **Proc amp on the Windows driver's scale.** Brightness, contrast, saturation, hue and sharpness use the same 0–255
  values and defaults as the official Windows driver, so settings carry over between platforms.
- **Levels monitoring.** Live luma histogram with crushed-black and clipped-white warnings.
- **Capture report.** Every recording leaves a `.txt` next to the AVI: field order (TFF), frame integrity, A/V sync,
  levels and codec performance.
- **Analysis when the capture ends.** A summary of the frames, the audio and the picture levels, with recommended
  brightness and contrast you can apply in one click. When a tape holds recordings with clearly different levels, it
  suggests settings for each part with its time range. It also lists trouble spots (lost sync, snow, the VCR's blue
  screen) with thumbnails, and measures the borders to crop: black bars and head-switching noise.
- Timer, frame snapshots (PNG), audio monitoring, deinterlaced preview, and automatic reconnection when the device
  is unplugged and plugged back in.

![Analysis at the end of a capture](docs/analysis.png)

## Building from source

1. Install the Xcode command line tools: `xcode-select --install`
2. Either:
   - **Self-contained app** (what Releases ship): `cd macapp && ./release.sh`. It downloads and builds FFmpeg (only
     the HuffYUV encoder) and libusb as static libraries, and writes `dist/GVCap-<version>-macOS-AppleSilicon.dmg` and `.zip`.
   - **Development build:** install [Homebrew](https://brew.sh), then `cd macapp && ./build.sh` (installs libusb,
     ffmpeg and pkg-config if needed) → `macapp/GVCap.app`.

## Repository layout

```
macapp/    the GVCap app (SwiftUI) and its capture engine
mac/       GV-USB2 driver (libusb), HuffYUV encoder and gvcap-cli, a command-line tool for diagnostics
src/       shared recording engine: timeline, A/V sync, OpenDML AVI writer, asynchronous disk writer
test/      engine tests that need no capture device
```

## How the driver works

- The GV-USB2 combines a Syntek STK1150 USB bridge with a Techwell TW9910 video decoder. GVCap programs both over
  USB control transfers and receives video and audio through isochronous endpoints, entirely in user space.
- The TW9910 needs `SDT.ATREG` (register 0x1C, bit 3) to deliver the full 240/288 lines per field.
- Field order comes from the device's own field ID. When the source is not interlaced (a VCR's blue screen, for
  example) the ID stays constant and fields are paired by inference; if the ID gets stuck while the decoder sees
  interlaced video, the app warns and offers a device reset.

## Known limitations

- Tested with one GV-USB2 unit on one Apple silicon Mac. Reports from other setups are welcome.
- The GV-USB2 has no line time-base corrector; for unstable tapes, a VCR with a built-in TBC is still recommended.

## Playing the captures

QuickTime Player cannot decode HuffYUV. Use [IINA](https://iina.io), [VLC](https://www.videolan.org) or mpv to
watch the files, and VirtualDub2, AviSynth, VapourSynth or ffmpeg to process them (QTGMC for deinterlacing).

## Credits

The USB protocol is documented by Isaac Lozano's [Linux driver for the GV-USB2](https://github.com/Isaac-Lozano/GV-USB2-Driver).
GVCap's driver is an independent user-space implementation for macOS.

## License

GVCap is free software under the [GNU General Public License v3.0](LICENSE). The released app includes FFmpeg's
HuffYUV encoder and libusb, both under the LGPL 2.1; their licenses are inside the app (`Contents/Resources/Licenses`).

## Trademarks

GVCap is not affiliated with or endorsed by I-O DATA DEVICE, INC. or Apple Inc.
GV-USB2 is a trademark of I-O DATA DEVICE, INC. Mac and macOS are trademarks of Apple Inc.
