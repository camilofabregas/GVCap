// C interface between the capture engine (C++) and the macOS interface (Swift).
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct VhsEngine VhsEngine;

// Video standards, as offered by the Windows driver. Several Windows names share one chip setting:
// PAL B/D/G/H/I (and the SECAM variants) differ only in the broadcast RF channel, not in a VCR's video output.
enum {
    VHS_STD_NTSC_M = 0,      // 525 lines, black with 7.5 IRE pedestal
    VHS_STD_NTSC_J = 1,      // 525 lines, black without pedestal (Japan)
    VHS_STD_NTSC_443 = 2,    // 525 lines, 4.43 MHz colour
    VHS_STD_PAL_M = 3,       // 525 lines (Brazil), 7.5 IRE pedestal
    VHS_STD_PAL_60 = 4,      // 525 lines, PAL colour at 4.43 MHz
    VHS_STD_PAL_BDGHI = 5,   // 625 lines (Europe and others)
    VHS_STD_PAL_N = 6,       // 625 lines, 3.58 MHz colour (Argentina, Uruguay, Paraguay: PAL-N and PAL-N combination)
    VHS_STD_SECAM = 7,       // 625 lines
    VHS_STD_COUNT = 8
};

typedef struct {
    int svideo;          // 1 = S-Video, 0 = composite
    int standard;        // VHS_STD_*
    int demo;            // 1 = synthetic picture and tone, no device needed
    int resample;        // 1 = keep A/V sync by resampling audio a few ppm
    int usbReset;        // 1 = reset the device over USB when opening it
} VhsConfig;

typedef struct {
    int open, recording, demo, hasAudio, width, height;
    int signalKnown, signalPresent, hLock, vLock, is50Hz;
    double fps;
    // recording
    uint64_t frames, inserted, dropped, damaged, repeated, fileBytes, audioClip;
    double seconds, syncPpm, syncErrMs, encMs, compression;
    int queue, recFailed;
    // levels of the last frame (percent of active-picture pixels)
    double lvLow, lvFloor, lvHigh, lvCeil;
    // audio peaks since the previous call, dBFS (-96 = silence)
    double peakL, peakR;
    // USB health
    uint64_t usbErrors, seqGaps;
    // picture registers of the decoder
    int brightness, contrast, saturation, hue, sharpness;
    int standard;        // VHS_STD_* in use
    int detected;        // result of the last automatic detection (VHS_STD_*), -1 = none
    int noColor;         // decoder sees no colour burst (often: wrong colour system selected)
    int parityStuck;     // the field ID is stuck (field order is being inferred)
    int fieldToggles;    // the chip FIELD bit toggles (re-checked while the ID is stuck; -1 = unknown)
    int deviceLost;      // the device was unplugged: close it (vhs_close) and reconnect later
    int stalled;         // open but no video over USB for 2 s: restart the stream (vhs_restart_stream)
} VhsStats;

enum { VHS_BRIGHTNESS = 0, VHS_CONTRAST = 1, VHS_SATURATION = 2, VHS_HUE = 3, VHS_SHARPNESS = 4 };

VhsEngine*  vhs_create(void);
void        vhs_destroy(VhsEngine*);
int         vhs_open(VhsEngine*, const VhsConfig*);          // 1 = ok; on failure see vhs_last_error
void        vhs_close(VhsEngine*);
const char* vhs_last_error(VhsEngine*);
int         vhs_start_recording(VhsEngine*, const char* folder, const char* baseName);   // 1 = ok; empty baseName = VHS_date_time_raw
void        vhs_stop_recording(VhsEngine*);                        // closes the AVI and writes the report
const char* vhs_device_name(VhsEngine*);                           // e.g. "GV-USB2" ("" when not connected)
const char* vhs_last_file(VhsEngine*);                             // AVI of the current / last recording
const char* vhs_last_summary(VhsEngine*);                          // one-line result of the last recording
void        vhs_get_stats(VhsEngine*, VhsStats*);
void        vhs_get_histogram(VhsEngine*, uint32_t* hist256);
// Copies the newest frame as BGRA (width*height*4 bytes). deinterlace: 0 = as captured, 1 = one field, interpolated.
// Returns the frame serial number (unchanged serial = nothing new was copied), 0 if there is no picture yet.
uint64_t    vhs_copy_preview(VhsEngine*, uint8_t* bgra, int capacity, int deinterlace, uint64_t lastSerial);
void        vhs_set_picture(VhsEngine*, int which, int value);
// Measures the center of the picture over the next `frames` frames: out = mean Y, U, V, Y std dev, detail.
int         vhs_measure_center(VhsEngine*, int frames, double* out5);
// One diagnostics line (decoder status, USB and field-assembly counters). Reads the chip over I2C
// except while recording.
void        vhs_debug_line(VhsEngine*, char* buf, int cap);
void        vhs_set_monitor(VhsEngine*, int on, float volume);     // listen to the audio while capturing
// ---- analysis of the last recording (available after vhs_stop_recording) ----
typedef struct { double t0, t1; int blackOut, whiteOut; int blackClip, whiteClip;  /* 0 none, 1 minor, 2 significant */
                 int recBrightness, recContrast, altBrightness, altContrast; int change;
                 int cropValid, cropL, cropR, cropT, cropB; } VhsAnaPart;   /* Windows scale; alt -1 = none */
typedef struct { double t0, t1; int kind; int damaged, inserted, realigns; } VhsAnaStretch;  /* kind: 0 unstable signal, 1 no picture, 2 VCR screen / solid, 3 black */
typedef struct {
    int valid; double fps, duration; int standard;
    long long frames, inserted, dropped, damaged, duplicated; int realigns, restarts, failed;
    int resampled; double syncPpm, syncResidualMs; double peakDb; long long clippedSamples; int mono, bw;
    int curBrightness, curContrast;
    int width, height; int cropValid, cropL, cropR, cropT, cropB, cropFromScreen;   /* pixels to crop from each edge (even) */
    int nParts; VhsAnaPart parts[4];
    int nStretches, moreStretches; VhsAnaStretch stretches[32];
    int edgeBlank; double pictureStart, pictureEnd;   /* VCR screen before / after the tape: picture runs between these */
    char file[1024];
} VhsAnalysis;
int         vhs_get_analysis(VhsEngine*, VhsAnalysis* out);                       // 1 = available
int         vhs_analysis_thumbnail(VhsEngine*, double seconds, uint8_t* bgra, int capacity);   // 120x90 BGRA; returns pixels
int         vhs_analysis_still(VhsEngine*, uint8_t* bgra, int capacity);   // 360x270 BGRA of the full frame (for borders); returns pixels

int         vhs_standard_lines(int standard);                      // 525 or 625
// Applies a standard while capturing. Returns 1 if applied; 0 if it needs the other line count (close and open again).
int         vhs_set_standard(VhsEngine*, int standard);
// Runs the decoder's automatic detection (about 1-2 s). Returns VHS_STD_* or -1 (no signal / not recognised).
// NTSC(M) is returned as VHS_STD_NTSC_M; the chip cannot tell NTSC-M from NTSC-J (they differ only in black level).
int         vhs_detect_standard(VhsEngine*);
int         vhs_device_present(void);          // 1 = a GV-USB2 is plugged in (USB enumeration only)
int         vhs_restart_stream(VhsEngine*);    // restart USB streaming in place (keeps a recording going)
const char* vhs_standard_name(int standard);

#ifdef __cplusplus
}
#endif
