<p align="center">
  <img src="docs/logo.png" width="128" height="128" alt="GVCap icon">
</p>

<h1 align="center">GVCap</h1>

<p align="center">
  <b>Lossless VHS capture for the I-O DATA GV-USB2 on macOS</b><br>
  <sub>The capture discipline of AmaRecTV, native on the Mac. No drivers to install.</sub>
</p>

<p align="center">
  <a href="https://github.com/camilofabregas/GVCap/releases/latest"><img src="https://img.shields.io/github/v/release/camilofabregas/GVCap?style=for-the-badge&label=download&color=2f6fe4" alt="Download"></a>
  <img src="https://img.shields.io/badge/macOS-13%2B-1f2a5c?style=for-the-badge&logo=apple&logoColor=white" alt="macOS 13+">
  <img src="https://img.shields.io/badge/Apple%20silicon-native-1f2a5c?style=for-the-badge" alt="Apple silicon">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0-e04848?style=for-the-badge" alt="GPL-3.0"></a>
</p>

<p align="center">
  <a href="#-download"><b>Download</b></a> ·
  <a href="#-highlights"><b>Highlights</b></a> ·
  <a href="#-analysis-when-the-capture-ends"><b>Analysis</b></a> ·
  <a href="#-output"><b>Output</b></a> ·
  <a href="#-building-from-source"><b>Build</b></a>
</p>

<p align="center">
  <img src="docs/screenshot-main.png" width="900" alt="GVCap capturing a VHS tape">
</p>

---

The **GV-USB2** is the USB capture device most often recommended for digitizing VHS, Hi8 and Video8 on the
digitalFAQ and VideoHelp forums, but it only ever had drivers for Windows. **GVCap** brings it to the Mac: it talks
to the device directly over USB, records **lossless HuffYUV AVI**, accounts for **every single frame**, and keeps
the audio **in sync for the whole tape**.

> [!TIP]
> Looking for an **AmaRecTV** or **VirtualDub** capture alternative for macOS that works with the GV-USB2? That is
> exactly what GVCap is for. The files it records open directly in VirtualDub2, AviSynth, VapourSynth and ffmpeg.

## ✨ Highlights

<table>
  <tr>
    <td width="33%" valign="top">
      <h3>🎞️ Lossless</h3>
      HuffYUV 4:2:2 video and 48 kHz / 16-bit PCM audio in AVI 2.0 (OpenDML). Nothing is thrown away before your
      restoration work starts.
    </td>
    <td width="33%" valign="top">
      <h3>🎯 Frame-accurate</h3>
      Every frame is written once, in order. A null frame is inserted only when the device really skipped one, so the
      duration is exact. <b>Inserted</b>, <b>dropped</b>, <b>damaged</b> and <b>duplicated</b> frames are counted live.
    </td>
    <td width="33%" valign="top">
      <h3>🔊 Always in sync</h3>
      Video is the master clock. The audio is resampled by a few ppm to follow the VCR, instead of duplicating or
      dropping frames to keep up.
    </td>
  </tr>
  <tr>
    <td valign="top">
      <h3>🌍 Every standard</h3>
      NTSC-M, NTSC-J, NTSC 4.43, PAL-M, PAL-60, PAL B/D/G/H/I, <b>PAL-N</b> and SECAM, with auto-detection.
    </td>
    <td valign="top">
      <h3>🎚️ Familiar proc amp</h3>
      Brightness, contrast, saturation, hue and sharpness on the same 0–255 scale and defaults as the official Windows
      driver, with a live histogram that warns about crushed blacks and clipped whites.
    </td>
    <td valign="top">
      <h3>🔌 Plug and capture</h3>
      No kernel extension or system driver. Unplug the GV-USB2 and plug it back in: GVCap notices and reconnects.
    </td>
  </tr>
</table>

Also: a timer to stop automatically, frame snapshots (PNG), audio monitoring, a deinterlaced preview, and a capture
report (`.txt`) next to every recording.

## 📥 Download

1. Download **`GVCap-0.3-macOS-AppleSilicon.dmg`** from the
   [latest release](https://github.com/camilofabregas/GVCap/releases/latest).
2. Open it and drag **GVCap** onto the **Applications** folder.
3. Connect the GV-USB2, open GVCap and press **Record**.

Nothing else to install: the app includes everything it needs.

> [!IMPORTANT]
> **First launch only.** GVCap is not signed with an Apple developer certificate yet, so macOS asks you to confirm.
> - **macOS 15 Sequoia or later:** open GVCap, click **Done** in the warning, then go to
>   **System Settings → Privacy & Security**, scroll down and click **Open Anyway**.
> - **macOS 13–14:** right-click GVCap in Applications, choose **Open**, then **Open** again.

| Requirement | |
|---|---|
| **Capture device** | I-O DATA GV-USB2 (USB ID `04bb:0532`) |
| **Mac** | Apple silicon (M1 or later) |
| **macOS** | 13 Ventura or later |
| **Disk space** | About **30 GB per hour** of video |

## 🔍 Analysis when the capture ends

When you stop recording, GVCap opens a summary of the capture, so you know right away whether the tape needs another
pass and how to set up the next one.

<p align="center">
  <img src="docs/screenshot-analysis.png" width="560" alt="Capture analysis">
</p>

| Section | What it tells you |
|---|---|
| **Frames** | The four counters, plus every stretch where the tape lost sync, showed snow or the VCR's blue screen, each with a thumbnail and its time range. |
| **Audio** | How closely the audio followed the video, how fast the VCR really ran, the peak level and any clipping. |
| **Levels** | Where the darkest and brightest scenes landed, and the **brightness and contrast to use**, with an **Apply** button. If the tape holds recordings with clearly different levels, you get settings **for each part**, with its time range. |
| **Borders** | How many pixels to crop on each side: the black bars and the head-switching noise at the bottom. |

## 📼 Output

| Property | |
|---|---|
| **Container** | AVI 2.0 (OpenDML), no 2 GB / 4 GB limit |
| **Video** | HuffYUV, YUV 4:2:2, 720 × 480 (525 lines) or 720 × 576 (625 lines) |
| **Audio** | PCM, 48 kHz, 16-bit stereo |
| **Field order** | Top field first, noted in the report (`AssumeTFF()` for QTGMC) |
| **Aspect ratio** | 4:3, flagged in the file |
| **Report** | `.txt` with frame integrity, A/V sync, levels, the analysis and the timecode of every event |

> [!NOTE]
> QuickTime Player cannot play HuffYUV. Watch your captures with [IINA](https://iina.io),
> [VLC](https://www.videolan.org) or mpv (the **Play Video** button in the analysis opens whichever you have), and
> process them with VirtualDub2, AviSynth, VapourSynth or ffmpeg. QTGMC is the usual choice for deinterlacing.

## 💡 Tips for the best capture

- Use the **S-Video** output of your VCR when it has one: it keeps luma and chroma apart and avoids dot crawl.
- The GV-USB2 has no line time-base corrector. For worn or unstable tapes, a VCR with a built-in **TBC** (or a DVD
  recorder in pass-through) reduces the inserted and damaged frames GVCap reports.
- Capture a minute, check the analysis, **Apply** its levels, and then record the whole tape.

## 🔧 Building from source

<details>
<summary><b>Self-contained app</b> (what releases ship)</summary>

```sh
xcode-select --install          # Xcode command line tools
cd macapp && ./release.sh
```

Downloads and builds FFmpeg (only the HuffYUV encoder) and libusb as static libraries, links them into the app and
writes `dist/GVCap-<version>-macOS-AppleSilicon.dmg` and `.zip`.
</details>

<details>
<summary><b>Development build</b></summary>

```sh
xcode-select --install
# install Homebrew from https://brew.sh, then:
cd macapp && ./build.sh         # installs libusb, ffmpeg and pkg-config if needed
open GVCap.app
```
</details>

<details>
<summary><b>Repository layout</b></summary>

```
macapp/    the GVCap app (SwiftUI), its capture engine and the analysis
mac/       GV-USB2 driver (libusb), HuffYUV encoder and gvcap-cli, a command-line tool for diagnostics
src/       shared recording engine: timeline, A/V sync, OpenDML AVI writer, asynchronous disk writer
test/      engine tests that need no capture device
```
</details>

<details>
<summary><b>How the driver works</b></summary>

- The GV-USB2 combines a Syntek **STK1150** USB bridge with a Techwell **TW9910** video decoder. GVCap programs both
  over USB control transfers and receives video and audio through isochronous endpoints, entirely in user space.
- The TW9910 needs `SDT.ATREG` (register 0x1C, bit 3) to deliver the full 240/288 lines per field.
- Field order comes from the device's own field ID. When the source is not interlaced (a VCR's blue screen, for
  example) the ID stays constant and fields are paired by inference; if the ID gets stuck while the decoder sees
  interlaced video, the app warns and offers a device reset.
</details>

## 🧭 Status

GVCap has been tested with one GV-USB2 on Apple silicon, with NTSC and PAL-N tapes. Reports from other setups,
standards and VCRs are very welcome: please open an [issue](https://github.com/camilofabregas/GVCap/issues) and
attach the capture report (`.txt`).

## 🙏 Credits

The USB protocol is documented by Isaac Lozano's
[Linux driver for the GV-USB2](https://github.com/Isaac-Lozano/GV-USB2-Driver). GVCap's driver is an independent
user-space implementation for macOS.

## 📄 License

GVCap is free software under the [GNU General Public License v3.0](LICENSE). The released app includes FFmpeg's
HuffYUV encoder and libusb, both under the LGPL 2.1; their licenses are inside the app
(`Contents/Resources/Licenses`).

<sub>GVCap is not affiliated with or endorsed by I-O DATA DEVICE, INC. or Apple Inc. GV-USB2 is a trademark of
I-O DATA DEVICE, INC. Mac and macOS are trademarks of Apple Inc.</sub>
