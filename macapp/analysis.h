// Post-capture analysis: picture levels per stretch of tape, recommended proc amp settings, trouble spots.
// Collected while recording (cheap per-frame statistics), evaluated when the recording stops.
#pragma once
#include <cstdint>
#include <vector>

struct AnaWindow {               // 2 s of recording
    double t = 0;                // start, seconds from the beginning of the file
    int frames = 0, content = 0, solid = 0, black = 0, noColor = 0;
    // levels of the content frames: output domain (what was recorded) and "source" domain (independent of the
    // proc amp settings used, so a slider change during the recording does not distort the analysis)
    float p0 = 0, p9 = 0, sB = 0, sW = 0, floorPct = 0, ceilPct = 0;
    // the same, counting frames without colour as content (used when the whole tape is black and white)
    float p0Any = 0, p9Any = 0, sBAny = 0, sWAny = 0, floorAny = 0, ceilAny = 0; int contentAny = 0;
};

struct AnaThumb { double t; std::vector<uint8_t> uyvy; };   // 120 x 90

// Per-minute picture geometry statistics for border detection (sampled content frames).
struct AnaGeoBucket {
    static const int EC = 80, ER = 24, NB = 60;   // columns / rows watched at each edge, histogram bins
    double t = 0; int n = 0;
    std::vector<double> cS, cQ;      // per column: sum / sum of squares of the column's mean luma (dead borders)
    std::vector<double> rS, rQ;      // per row: the same
    // per frame, at each edge: column brightness relative to the column 4 px further in (0..1.5, step 0.025)
    // and line noise relative to the lines just inside (|Y(y) - Y(y±2)| ratio, 0..3, step 0.05); medians later
    std::vector<uint16_t> colRatio;  // [2 sides][EC][NB]: left, right
    std::vector<uint16_t> rowNoise;  // [2 sides][ER][NB]: top, bottom
};
struct AnaCrop { int l = 0, r = 0, t = 0, b = 0; bool valid = false; bool fromScreen = false; };   // fromScreen: measured on the VCR's own screen

class LevelCollector {
public:
    static const int TW = 120, TH = 90, SW = 360, SH = 270;
    void reset(double fps, int w, int h);
    // One recorded frame. hist: luma histogram of the active picture (from the sink); b, c: chip brightness/contrast.
    void addFrame(const uint8_t* uyvy, const uint32_t* hist, int b, int c);
    void addAudio(const int16_t* lr, uint32_t frames);
    void finish();
    double fps = 29.97; int w = 720, h = 480;
    std::vector<AnaWindow> wins;
    std::vector<AnaThumb> thumbs;
    std::vector<AnaGeoBucket> geo;
    std::vector<double> screenCol, screenRow; int screenN = 0;   // VCR blue screen / solid frames: column and row means
    std::vector<uint8_t> still; double stillT = -1; float stillScore = -1e9;   // SW x SH UYVY, a detailed content frame
    uint64_t frames = 0, noColorFrames = 0, audioFrames = 0, audioSame = 0;
private:
    uint32_t acc[256] = { 0 }, accAny[256] = { 0 };
    uint64_t accN = 0, accAnyN = 0;
    double bSum = 0, cSum = 0; int bcN = 0;
    AnaWindow cur;
    void closeWindow();
    void addGeometry(const uint8_t* f);
public:
    AnaGeoBucket& bucket(size_t index);   // per minute
    void addGeoStats(AnaGeoBucket& g, const double* colMean, const double* rowMean, const double* rowDiff);
};

struct AnaEvent { double t; int kind; int n; };   // kind: 0 damaged frames, 1 inserted, 2 audio re-aligned, 3 timeline jump, 4 stream restart

struct AnaStretch { double t0, t1; int kind; int damaged, inserted, realigns; };   // kind: 0 unstable signal, 1 no picture, 2 VCR screen / solid colour, 3 black
struct AnaPart {
    double t0, t1;
    int blackOut, whiteOut;          // darkest / brightest typical levels as recorded (0-255)
    int blackClip, whiteClip;        // 0 none, 1 minor (light sources), 2 significant
    int recB, recC;                  // recommended brightness / contrast, Windows driver scale (0-255)
    int altB, altC;                  // optional variant that also keeps small highlights; -1 when not relevant
    bool change;                     // recommendation differs from the settings used
    AnaCrop crop;                    // borders and noise lines to crop in this part
};
struct AnaResult {
    std::vector<AnaPart> parts;
    std::vector<AnaStretch> stretches;
    // no tape picture at the very start / end (VCR screen before Play, after the tape ends): not listed as
    // stretches; the picture runs from picStart to picEnd instead (edgeBlank tells whether there was any)
    bool edgeBlank = false; double picStart = 0, picEnd = 0;
    bool bw = false;                 // the tape has no colour at all (black and white recording)
    bool mono = false;               // both audio channels identical
    AnaCrop crop;                    // for the whole tape (covers every part)
};

// The crop for a stretch of the recording (seconds).
AnaCrop cropFor(const LevelCollector& lc, double t0, double t1);

// curB/curC: chip brightness and contrast at the end of the recording.
AnaResult analyzeCapture(const LevelCollector& lc, std::vector<AnaEvent> events, int curB, int curC);
