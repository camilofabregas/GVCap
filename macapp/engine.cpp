#include <unistd.h>
#include "engine.h"
#include "../mac/gvusb2.h"
#include "../mac/huffyuv.h"
#include "../src/recorder.h"
#include "analysis.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#endif

#define ENGINE_VERSION "0.3"

// VHS_STD_* -> TW9910 SDT.STD value, 7.5 IRE setup, line count
static const struct { int chip; bool setup; int lines; const char* name; } kStd[VHS_STD_COUNT] = {
    { 0, true,  525, "NTSC-M" },
    { 0, false, 525, "NTSC-J (no setup)" },
    { 3, false, 525, "NTSC 4.43" },
    { 4, true,  525, "PAL-M" },
    { 6, false, 525, "PAL 60" },
    { 1, false, 625, "PAL B, D, G, H, I" },
    { 5, false, 625, "PAL-N" },
    { 2, false, 625, "SECAM" },
};
static int stdClamp(int s) { return s < 0 || s >= VHS_STD_COUNT ? VHS_STD_NTSC_J : s; }
static int chipToStd(int chip) {
    switch (chip) { case 0: return VHS_STD_NTSC_M; case 1: return VHS_STD_PAL_BDGHI; case 2: return VHS_STD_SECAM; case 3: return VHS_STD_NTSC_443;
                    case 4: return VHS_STD_PAL_M; case 5: return VHS_STD_PAL_N; case 6: return VHS_STD_PAL_60; default: return -1; }
}

static int64_t now100() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 100; }

// ---- audio monitor --------------------------------------------------------------------------------
// Plays what is being captured. It only reads a copy of the samples; the recording never depends on it.
struct AudioOut {
    std::mutex mx; std::deque<uint8_t> ring; bool on = false; float volume = 1.0f;
#ifdef __APPLE__
    AudioQueueRef q = nullptr; AudioQueueBufferRef bufs[3] = { nullptr, nullptr, nullptr };
    static void cb(void* user, AudioQueueRef q, AudioQueueBufferRef b) {
        AudioOut* s = (AudioOut*)user;
        const UInt32 want = b->mAudioDataBytesCapacity; UInt32 got = 0;
        {
            std::lock_guard<std::mutex> lk(s->mx);
            got = (UInt32)std::min<size_t>(want, s->ring.size()); got -= got % 4;
            std::copy(s->ring.begin(), s->ring.begin() + got, (uint8_t*)b->mAudioData);
            s->ring.erase(s->ring.begin(), s->ring.begin() + got);
        }
        if (got < want) memset((uint8_t*)b->mAudioData + got, 0, want - got);
        b->mAudioDataByteSize = want;
        AudioQueueEnqueueBuffer(q, b, 0, nullptr);
    }
    void start() {
        if (q) return;
        AudioStreamBasicDescription f; memset(&f, 0, sizeof f);
        f.mSampleRate = 48000; f.mFormatID = kAudioFormatLinearPCM; f.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
        f.mChannelsPerFrame = 2; f.mBitsPerChannel = 16; f.mBytesPerFrame = 4; f.mFramesPerPacket = 1; f.mBytesPerPacket = 4;
        if (AudioQueueNewOutput(&f, cb, this, nullptr, nullptr, 0, &q) != noErr) { q = nullptr; return; }
        for (int i = 0; i < 3; i++) {
            if (AudioQueueAllocateBuffer(q, 3840, &bufs[i]) != noErr) continue;       // 20 ms each
            memset(bufs[i]->mAudioData, 0, 3840); bufs[i]->mAudioDataByteSize = 3840;
            AudioQueueEnqueueBuffer(q, bufs[i], 0, nullptr);
        }
        AudioQueueSetParameter(q, kAudioQueueParam_Volume, volume);
        AudioQueueStart(q, nullptr);
    }
    void stop() { if (q) { AudioQueueStop(q, true); AudioQueueDispose(q, true); q = nullptr; } std::lock_guard<std::mutex> lk(mx); ring.clear(); }
    void setVolume(float v) { volume = v; if (q) AudioQueueSetParameter(q, kAudioQueueParam_Volume, v); }
#else
    void start() {} void stop() {} void setVolume(float v) { volume = v; }
#endif
    void feed(const uint8_t* p, uint32_t n) {
        if (!on) return;
        std::lock_guard<std::mutex> lk(mx);
        ring.insert(ring.end(), p, p + n);
        const size_t cap = 48000 * 4 * 150 / 1000;                                    // never more than 150 ms behind
        if (ring.size() > cap) ring.erase(ring.begin(), ring.begin() + ((ring.size() - cap / 2) & ~(size_t)3));
    }
};

// ---- sink: device -> recorder + monitoring ---------------------------------------------------------
struct Sink : GvSink {
    Recorder* rec = nullptr; AudioOut* out = nullptr;
    int w = 720, h = 480;
    std::mutex mx; std::vector<uint8_t> last; uint64_t serial = 0; uint32_t hist[256] = { 0 };
    std::atomic<uint64_t> vFrames{0}, dup{0}, damaged{0}, clip{0};
    std::atomic<int> peakL{0}, peakR{0}, peakTotal{0};
    double lvLow = 0, lvFlo = 0, lvHigh = 0, lvCeil = 0;
    double sumLow = 0, sumFlo = 0, sumHigh = 0, sumCeil = 0, maxFlo = 0, maxCeil = 0; uint64_t lvN = 0, clipFrames = 0;
    struct Ev { uint64_t frame; int n; bool isDup; }; std::vector<Ev> events; uint64_t recIdx = 0;
    LevelCollector lc; std::mutex lcMx; const int* pic = nullptr;     // post-capture analysis

    void resetRec() { dup = 0; damaged = 0; clip = 0; peakTotal = 0; sumLow = sumFlo = sumHigh = sumCeil = maxFlo = maxCeil = 0; lvN = clipFrames = 0; events.clear(); recIdx = 0; }
    void addEvent(uint64_t idx, bool isDup) {
        if (!events.empty() && events.back().isDup == isDup && events.back().frame + events.back().n == idx) events.back().n++;
        else if (events.size() < 1000) events.push_back({ idx, 1, isDup });
    }
    void onVideo(const uint8_t* f, uint32_t n, int64_t t0, int64_t t1, bool bad) override {
        vFrames++;
        bool recording = rec && rec->recording();
        if (rec) rec->onVideo(f, n, t0, t1);
        uint32_t hh[256] = { 0 }; uint64_t tot = 0;
        for (int y = 8; y < h - 12; y += 2) {
            const uint8_t* s = f + (size_t)y * w * 2 + 33;
            for (int x = 16; x < w - 16; x++, s += 2) hh[*s]++;
            tot += w - 32;
        }
        uint64_t low = 0, high = 0; for (int i = 0; i < 16; i++) low += hh[i]; for (int i = 236; i < 256; i++) high += hh[i];
        double a = 100.0 * low / tot, b = 100.0 * (hh[0] + hh[1]) / tot, c = 100.0 * high / tot, d = 100.0 * (hh[254] + hh[255]) / tot;
        bool isDup;
        {
            std::lock_guard<std::mutex> lk(mx);
            isDup = last.size() == n && memcmp(last.data(), f, n) == 0;
            if (!isDup) last.assign(f, f + n);
            serial++;
            for (int i = 0; i < 256; i++) hist[i] = (hist[i] * 3 + hh[i]) / 4;
            lvLow = a; lvFlo = b; lvHigh = c; lvCeil = d;
        }
        if (recording) {
            uint64_t idx = recIdx++;
            lvN++; sumLow += a; sumFlo += b; sumHigh += c; sumCeil += d;
            maxFlo = std::max(maxFlo, b); maxCeil = std::max(maxCeil, d);
            if (b > 0.5 || d > 0.5) clipFrames++;
            if (isDup) { dup++; addEvent(idx, true); }
            if (bad) { damaged++; addEvent(idx, false); }
            std::lock_guard<std::mutex> lk(lcMx);
            lc.addFrame(f, hh, pic ? pic[0] : 0, pic ? pic[1] : 100);
        }
    }
    void onAudio(const uint8_t* pcm, uint32_t n, int64_t t0, int64_t t1) override {
        if (rec) rec->onAudio(pcm, n, t0, t1);
        if (out) out->feed(pcm, n);
        const int16_t* s = (const int16_t*)pcm; int pl = 0, pr = 0, c = 0;
        for (uint32_t i = 0; i + 1 < n / 2; i += 2) {
            int l = abs(s[i]), r = abs(s[i + 1]);
            if (l > pl) pl = l;
            if (r > pr) pr = r;
            if (l >= 32767 || r >= 32767) c++;
        }
        if (pl > peakL) peakL = pl;
        if (pr > peakR) peakR = pr;
        if (std::max(pl, pr) > peakTotal) peakTotal = std::max(pl, pr);
        if (c && rec && rec->recording()) clip += c;
        if (rec && rec->recording()) { std::lock_guard<std::mutex> lk(lcMx); lc.addAudio(s, n / 4); }
    }
};

struct VhsEngine {
    GvUsb2 dev; Recorder rec; HuffyuvEncoder enc; Sink sink; AudioOut out;
    VhsConfig cfg{}; bool open = false;
    std::mutex mx;                         // serialises open/close/record/picture calls
    std::string error, lastFile, lastSummary, decoderInfo;
    std::thread demoThread, infoThread; std::atomic<bool> demoRun{false};
    std::atomic<int> sigKnown{0}, sigPresent{0}, hLock{0}, vLock{0}, is50{0}, mono{0};
    int pic[5] = { 0, 100, 128, 0, 1 };
    uint64_t fpsLastFrames = 0; int64_t fpsLastT = 0; double fps = 0;
    std::atomic<int> detected{-1};
    uint64_t usb0[10] = { 0 };
    uint64_t parSt = 0, parInf = 0; int parityStuck = 0, fieldToggles = -1;
    uint64_t stallBytes = 0; int stallSecs = 0;          // video stream watchdog
    std::vector<uint64_t> restarts;                   // frame numbers where the stream was restarted during a recording
    AnaResult ana; bool anaValid = false;             // analysis of the last recording
    std::atomic<bool> monRun{false}; std::thread monThread;      // idle-time decoder checks (never while recording)            // USB counters at record start (the report counts from there)
    void usbNow(uint64_t* u) {
        u[0] = dev.isoErrorsV; u[1] = dev.isoErrorsA; u[2] = dev.parser.counterGaps; u[3] = dev.parser.shortFields;
        u[4] = dev.parser.lostFieldMarks; u[5] = dev.clockResyncsV; u[6] = dev.clockResyncsA; u[7] = dev.xferErrors; u[8] = dev.parser.inferredFields; u[9] = dev.parser.glitchFields;
    }
    bool pal() const { return kStd[stdClamp(cfg.standard)].lines == 625; }
    double fpsNominal() const { return pal() ? 25.0 : 30000.0 / 1001.0; }
    int width() const { return 720; }
    int height() const { return pal() ? 576 : 480; }
};

static std::string tc(uint64_t frame, double fps) {
    double sec = frame / fps; int t = (int)sec; char b[40];
    snprintf(b, sizeof b, "%02d:%02d:%02d.%02d", t / 3600, t / 60 % 60, t % 60, (int)((sec - t) * 100)); return b;
}

// ---- demo source ------------------------------------------------------------------------------------
static void demoLoop(VhsEngine* e) {
    const int W = e->width(), H = e->height(); const double fps = e->fpsNominal();
    std::vector<uint8_t> f((size_t)W * H * 2); std::vector<int16_t> a;
    static const uint8_t bars[7][3] = { {180,128,128}, {162,44,142}, {131,156,44}, {112,72,58}, {84,184,198}, {65,100,212}, {35,212,114} };   // Y,U,V at 75 %
    int64_t t0 = now100(); uint64_t n = 0, asamp = 0; double ph = 0; uint32_t seed = 7;
    // Optional real footage instead of the test pattern (development, screenshots): raw UYVY frames of the
    // current size and, optionally, 48 kHz stereo 16-bit PCM; both loop.
    const char* vp = getenv("GVCAP_DEMO_FRAMES"); const char* ap = getenv("GVCAP_DEMO_AUDIO");
    FILE* vf = vp ? fopen(vp, "rb") : nullptr; FILE* af = ap ? fopen(ap, "rb") : nullptr;
    auto readLoop = [](FILE* fh, void* dst, size_t bytes) {
        size_t got = fread(dst, 1, bytes, fh);
        if (got < bytes) { rewind(fh); got += fread((uint8_t*)dst + got, 1, bytes - got, fh); }
        return got == bytes;
    };
    while (e->demoRun) {
        int64_t ts = t0 + (int64_t)(n * 1e7 / fps), te = t0 + (int64_t)((n + 1) * 1e7 / fps);
        int sweep = (int)(n * 4 % W);
        if (!(vf && readLoop(vf, f.data(), f.size())))
        for (int y = 0; y < H; y++) {
            uint8_t* row = &f[(size_t)y * W * 2];
            for (int x = 0; x < W; x += 2) {
                int b = x * 7 / W; int Y = bars[b][0], U = bars[b][1], V = bars[b][2];
                if (y > H * 3 / 4) { Y = 16 + (x * 219 / W); U = V = 128; }
                if (abs(x - sweep) < 6 && y < H * 3 / 4) { Y = 235; U = V = 128; }
                seed = seed * 1664525u + 1013904223u; int nz = (int)((seed >> 28) & 3) - 1;
                row[x * 2] = (uint8_t)U; row[x * 2 + 1] = (uint8_t)std::min(254, std::max(1, Y + nz)); row[x * 2 + 2] = (uint8_t)V; row[x * 2 + 3] = (uint8_t)std::min(254, std::max(1, Y - nz));
            }
        }
        e->sink.onVideo(f.data(), (uint32_t)f.size(), ts, te, false);
        uint64_t wantSamples = (uint64_t)((n + 1) * 48000.0 / fps); size_t k = (size_t)(wantSamples - asamp);
        a.resize(k * 2);
        double beat = 0.5 + 0.5 * sin(n * 0.08);
        if (!(af && readLoop(af, a.data(), k * 4)))
        for (size_t i = 0; i < k; i++) { a[2 * i] = (int16_t)(8000 * sin(ph)); a[2 * i + 1] = (int16_t)(8000 * beat * sin(ph)); ph += 2 * M_PI * 440 / 48000; if (ph > 2 * M_PI) ph -= 2 * M_PI; }
        e->sink.onAudio((const uint8_t*)a.data(), (uint32_t)(k * 4), t0 + (int64_t)(asamp * 1e7 / 48000), t0 + (int64_t)(wantSamples * 1e7 / 48000));
        asamp = wantSamples; n++;
        int64_t wait = te - now100();
        if (wait > 0) std::this_thread::sleep_for(std::chrono::microseconds(wait / 10));
    }
    if (vf) fclose(vf);
    if (af) fclose(af);
}

// ---- report -------------------------------------------------------------------------------------------
static void writeReport(VhsEngine* e) {
    if (e->lastFile.size() < 5) return;
    std::string path = e->lastFile.substr(0, e->lastFile.size() - 4) + ".txt";
    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    const RecStats& s = e->rec.stats; Sink& mon = e->sink; GvUsb2& dev = e->dev; const double fps = e->fpsNominal();
    fprintf(f, "GVCap " ENGINE_VERSION " - capture report\nFile: %s\n", e->lastFile.c_str());
    fprintf(f, "Video: %dx%d UYVY 4:2:2, %.3f fps, HuffYUV (%.1f %% of uncompressed size), input %s, standard %s%s\n", e->width(), e->height(), fps,
            s.rawBytes ? 100.0 * s.encBytes / s.rawBytes : 0.0, e->cfg.svideo ? "S-Video" : "composite", kStd[stdClamp(e->cfg.standard)].name, e->cfg.demo ? " [DEMO MODE, no capture device]" : "");
    fprintf(f, "Interlaced: top field first (TFF) · display aspect ratio 4:3 (flagged in the AVI)\n"
               "  AviSynth/QTGMC: AssumeTFF(). ffmpeg: -vf setfield=tff (or idet to confirm).\n");
    fprintf(f, "Audio: 48000 Hz, 16-bit, 2 channels\nDuration: %s (%llu frames)\n", tc(s.frames, fps).c_str(), (unsigned long long)s.frames.load());
    if (!e->cfg.demo) fprintf(f, "Capture device: %s (USB 04bb:0532)\n", e->dev.productName.c_str());
    fprintf(f, "%s", e->decoderInfo.c_str());
    fprintf(f, "Proc amp (Windows scale): brightness %d, contrast %d, saturation %d, hue %d, sharpness %d  · chip registers: %d, %d, %d, %d, %d\n\n",
            e->pic[0] + 128, (int)lround(e->pic[1] / 1.022), e->pic[2], e->pic[3] + 128, e->pic[4] * 16, e->pic[0], e->pic[1], e->pic[2], e->pic[3], e->pic[4]);
    fprintf(f, "== Video integrity ==\n");
    fprintf(f, "Inserted null frames (gap in the USB timeline): %llu\n", (unsigned long long)s.inserted.load());
    fprintf(f, "Dropped frames (Mac could not keep up, buffer full): %llu\n", (unsigned long long)s.dropped.load());
    fprintf(f, "Damaged frames (lost USB packets or incomplete field): %llu\n", (unsigned long long)mon.damaged.load());
    fprintf(f, "Duplicated or frozen frames (identical to the previous one): %llu\n", (unsigned long long)mon.dup.load());
    uint64_t u[10]; e->usbNow(u); for (int i = 0; i < 10; i++) u[i] -= std::min(u[i], e->usb0[i]);
    (void)dev;
    fprintf(f, "USB during the recording: video packet errors %llu, audio packet errors %llu, sequence gaps %llu, short fields %llu, missing field IDs %llu, clock re-anchors video %llu / audio %llu, transfer errors %llu, fields with inferred parity %llu, spurious field syncs ignored %llu\n",
            (unsigned long long)u[0], (unsigned long long)u[1], (unsigned long long)u[2], (unsigned long long)u[3],
            (unsigned long long)u[4], (unsigned long long)u[5], (unsigned long long)u[6], (unsigned long long)u[7], (unsigned long long)u[8], (unsigned long long)u[9]);
    for (const RecEvent& ev : e->rec.events()) {
        if (ev.type == RecEvent::Inserted) fprintf(f, "  %s  %d null frame(s) inserted\n", tc(ev.frame, fps).c_str(), ev.count);
        else if (ev.type == RecEvent::Dropped) fprintf(f, "  %s  frame dropped by the Mac\n", tc(ev.frame, fps).c_str());
        else if (ev.type == RecEvent::TsResync) fprintf(f, "  %s  timeline jump\n", tc(ev.frame, fps).c_str());
        else if (ev.type == RecEvent::AudioResync) fprintf(f, "  %s  audio re-aligned to the video (%+d ms)\n", tc(ev.frame, fps).c_str(), ev.count);
    }
    for (auto& ev : mon.events)
        fprintf(f, "  %s  %d frame(s) %s\n", tc(ev.frame, fps).c_str(), ev.n, ev.isDup ? (ev.n >= 5 ? "identical in a row (frozen picture or no signal)" : "identical in a row (duplicate)") : "damaged");
    for (uint64_t fr : e->restarts) fprintf(f, "  %s  video stream stopped; restarted\n", tc(fr, fps).c_str());
    fprintf(f, "\n== A/V sync ==\n");
    if (e->cfg.resample) fprintf(f, "Audio resampled to follow the video: average correction %+.1f ppm (%+.0f ms per hour); residual error at the end %+.2f ms\n",
                                 s.syncPpm10Avg / 10.0, s.syncPpm10Avg / 10.0 * 3.6, s.syncErrUs / 1000.0);
    else fprintf(f, "Audio not resampled: accumulated A/V drift at the end %+.1f ms\n", s.syncErrUs / 1000.0);
    fprintf(f, "Start aligned to the USB bus clock (shared by video and audio): first audio block %+.2f ms from the first frame\n", s.startOffsetTs / 10000.0);
    fprintf(f, "\n== Levels ==\n");
    if (mon.lvN) {
        fprintf(f, "Luma below 16: %.2f %% average · clipped at the floor: %.3f %% average, %.2f %% max\n", mon.sumLow / mon.lvN, mon.sumFlo / mon.lvN, mon.maxFlo);
        fprintf(f, "Luma above 235: %.2f %% average · clipped at the ceiling: %.3f %% average, %.2f %% max\n", mon.sumHigh / mon.lvN, mon.sumCeil / mon.lvN, mon.maxCeil);
        fprintf(f, "Frames with noticeable clipping (over 0.5 %% at the floor or ceiling): %.1f %%\n", 100.0 * mon.clipFrames / mon.lvN);
    }
    fprintf(f, "Audio: peak %.1f dBFS · clipped samples: %llu\n", mon.peakTotal > 0 ? 20.0 * log10(mon.peakTotal / 32768.0) : -96.0, (unsigned long long)mon.clip.load());
    if (e->anaValid) {
        const AnaResult& a = e->ana;
        auto hms = [](double s) { char b[16]; int t = (int)(s + 0.5); snprintf(b, sizeof b, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60); return std::string(b); };
        fprintf(f, "\n== Analysis ==\n");
        if (a.parts.size() > 1) fprintf(f, "The tape has %zu parts with clearly different levels; capture each with its own settings for the best result.\n", a.parts.size());
        for (const AnaPart& p : a.parts) {
            fprintf(f, "Levels %s-%s: black %d, white %d%s%s -> ", hms(p.t0).c_str(), hms(p.t1).c_str(), p.blackOut, p.whiteOut,
                    p.blackClip == 2 ? ", blacks crushed" : "", p.whiteClip == 2 ? ", whites clipped" : p.whiteClip == 1 ? ", small highlights clip" : "");
            if (p.change) fprintf(f, "recommended brightness %d, contrast %d (Windows scale)", p.recB, p.recC);
            else fprintf(f, "settings are right (brightness %d, contrast %d)", p.recB, p.recC);
            if (p.altB >= 0) fprintf(f, "; to keep the highlights too: brightness %d, contrast %d", p.altB, p.altC);
            fprintf(f, "\n");
        }
        if (a.edgeBlank) fprintf(f, "Tape picture from %s to %s (before and after: no picture from the tape, e.g. the VCR's screen)\n", hms(a.picStart).c_str(), hms(a.picEnd).c_str());
        static const char* kinds[] = { "unstable signal", "no picture (snow / no signal)", "VCR screen or solid colour", "black" };
        for (const AnaStretch& s : a.stretches) {
            fprintf(f, "Stretch %s-%s: %s", hms(s.t0).c_str(), hms(s.t1).c_str(), kinds[s.kind & 3]);
            if (s.damaged || s.inserted || s.realigns) fprintf(f, " (%d damaged, %d inserted, %d audio re-alignments)", s.damaged, s.inserted, s.realigns);
            fprintf(f, "\n");
        }
        if (a.mono) fprintf(f, "Audio: both channels are identical (mono recording).\n");
        if (a.bw) fprintf(f, "Picture: no colour anywhere on the tape (black and white recording).\n");
        auto cropLine = [&](const AnaCrop& k, const char* what) {
            if (!k.valid) return;
            const int W = e->width(), H = e->height(), cw = W - k.l - k.r, ch = H - k.t - k.b;
            fprintf(f, "Borders%s: pixels to crop: left %d, right %d, top %d, bottom %d (%dx%d remain)%s\n", what, k.l, k.r, k.t, k.b, cw, ch,
                    k.fromScreen ? " - measured on the VCR screen; head-switching noise at the bottom shows only when a tape plays" : "");
        };
        cropLine(a.crop, "");
        if (a.parts.size() > 1) for (const AnaPart& p : a.parts) cropLine(p.crop, (" " + hms(p.t0) + "-" + hms(p.t1)).c_str());
    }
    fprintf(f, "\n== Performance ==\nCodec: %.2f ms per frame average, %.2f ms max · max capture→codec queue: %d\n", s.encMicros / 1000.0, s.encMicrosMax / 1000.0, s.queuePeak.load());
    fclose(f);
}

// Decoder status (TW9910 STATUS1, reg 0x01): VDLOSS b7, HLOCK b6, VLOCK b3, MONO b1 (no colour burst), DET50 b0 (input is 50 Hz).
// Read only at connection and after a standard change: never while recording.
static void readStatus(VhsEngine* e) {
    uint8_t st = 0;
    if (!e->dev.i2cRd(0x01, st)) return;
    e->sigPresent = !(st & 0x80); e->hLock = !!(st & 0x40); e->vLock = !!(st & 0x08); e->mono = !!(st & 0x02); e->is50 = !!(st & 0x01); e->sigKnown = 1;
}

// ---- C API ---------------------------------------------------------------------------------------------
extern "C" {

VhsEngine* vhs_create(void) { VhsEngine* e = new VhsEngine; e->sink.rec = &e->rec; e->sink.out = &e->out; e->sink.pic = e->pic; return e; }
void vhs_destroy(VhsEngine* e) { if (!e) return; vhs_close(e); delete e; }
const char* vhs_last_error(VhsEngine* e) { return e->error.c_str(); }
const char* vhs_device_name(VhsEngine* e) { return e->open && !e->cfg.demo ? e->dev.productName.c_str() : ""; }
const char* vhs_last_file(VhsEngine* e) { return e->lastFile.c_str(); }
const char* vhs_last_summary(VhsEngine* e) { return e->lastSummary.c_str(); }

int vhs_open(VhsEngine* e, const VhsConfig* c) {
    vhs_close(e);
    std::lock_guard<std::mutex> lk(e->mx);
    e->cfg = *c; e->error.clear(); e->decoderInfo.clear();
    e->sink.w = e->width(); e->sink.h = e->height();
    e->sigKnown = 0; e->fps = 0; e->fpsLastT = 0; e->detected = -1; e->mono = 0; e->parSt = e->parInf = 0; e->parityStuck = 0; e->fieldToggles = -1;
    { std::lock_guard<std::mutex> l2(e->sink.mx); e->sink.last.clear(); e->sink.serial = 0; memset(e->sink.hist, 0, sizeof e->sink.hist); }
    if (c->demo) {
        e->demoRun = true; e->demoThread = std::thread(demoLoop, e);
        e->sigKnown = 1; e->sigPresent = 1; e->hLock = 1; e->vLock = 1; e->is50 = e->pal(); e->detected = stdClamp(c->standard);
        e->decoderInfo = "Fuente: modo demo\n";
        e->open = true; return 1;
    }
    std::string err;
    if (!e->dev.open(err, c->usbReset != 0)) { e->error = err; e->dev.close(); return 0; }
    const auto& sd = kStd[stdClamp(c->standard)];
    GvConfig g; g.pal = sd.lines == 625; g.svideo = c->svideo != 0; g.chipStd = sd.chip; g.setup75 = sd.setup;
    if (!e->dev.init(g, err)) { e->error = err; e->dev.close(); return 0; }
    uint8_t r = 0;
    if (e->dev.i2cRd(0x10, r)) e->pic[0] = (int8_t)r;
    if (e->dev.i2cRd(0x11, r)) e->pic[1] = r;
    if (e->dev.i2cRd(0x13, r)) e->pic[2] = r;
    if (e->dev.i2cRd(0x15, r)) e->pic[3] = (int8_t)r;
    if (e->dev.i2cRd(0x12, r)) e->pic[4] = r & 0x0f;
    if (!e->dev.start(&e->sink, true, err)) { e->error = err; e->dev.close(); return 0; }
    e->open = true;
    // decoder status is read once, 1.5 s after start, and never polled afterwards
    if (e->infoThread.joinable()) e->infoThread.join();
    e->infoThread = std::thread([e] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        std::lock_guard<std::mutex> lk(e->mx);
        if (!e->open || e->cfg.demo) return;
        readStatus(e);
        e->decoderInfo = e->dev.decoderInfo();
        int ones = 0, n = 0; uint8_t v;                  // does the chip see alternating fields? (STATUS1 FIELD bit)
        for (int k = 0; k < 24; k++) { if (e->dev.i2cRd(0x01, v)) { n++; ones += (v & 0x10) ? 1 : 0; } std::this_thread::sleep_for(std::chrono::milliseconds(7)); }
        e->fieldToggles = n ? (ones > 0 && ones < n) : -1;
    });
    // While the field ID is stuck, check every 2 s whether the decoder itself sees alternating fields.
    // If it does not, the source is not interlaced (the VCR's blue screen): nothing is wrong with the device.
    e->monRun = true;
    e->monThread = std::thread([e] {
        while (e->monRun) {
            for (int i = 0; i < 20 && e->monRun; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!e->monRun) break;
            std::unique_lock<std::mutex> lk(e->mx, std::try_to_lock);
            if (!lk.owns_lock() || !e->open || e->rec.recording() || e->dev.lost || !e->parityStuck) continue;
            int ones = 0, n = 0; uint8_t v;
            for (int k = 0; k < 24; k++) { if (e->dev.i2cRd(0x01, v)) { n++; ones += (v & 0x10) ? 1 : 0; } std::this_thread::sleep_for(std::chrono::milliseconds(7)); }
            if (n) e->fieldToggles = (ones > 0 && ones < n);
        }
    });
    return 1;
}

void vhs_close(VhsEngine* e) {
    vhs_stop_recording(e);
    if (e->infoThread.joinable()) e->infoThread.join();
    e->monRun = false; if (e->monThread.joinable()) e->monThread.join();
    { std::lock_guard<std::mutex> l2(e->sink.mx); e->sink.last.clear(); e->sink.serial = 0; }   // the preview goes blank
    std::lock_guard<std::mutex> lk(e->mx);
    if (!e->open) return;
    if (e->cfg.demo) { e->demoRun = false; if (e->demoThread.joinable()) e->demoThread.join(); }
    else e->dev.close();
    e->open = false;
}

int vhs_start_recording(VhsEngine* e, const char* folder, const char* baseName) {
    std::lock_guard<std::mutex> lk(e->mx);
    if (!e->open) { e->error = "The capture device is not connected."; return 0; }
    if (e->rec.recording()) return 1;
    std::string err; const bool pal = e->pal();
    if (!e->enc.open(e->width(), e->height(), pal ? 25 : 30000, pal ? 1 : 1001, err)) { e->error = err; return 0; }
    mkdir(folder, 0755);
    std::string path;
    if (baseName && *baseName) {                       // chosen name: never overwrite an existing file
        path = std::string(folder) + "/" + baseName + ".avi";
        for (int k = 2; access(path.c_str(), F_OK) == 0 && k < 1000; k++)
            path = std::string(folder) + "/" + baseName + " (" + std::to_string(k) + ").avi";
    } else {
        time_t t = time(nullptr); char name[64]; strftime(name, sizeof name, "/VHS_%Y-%m-%d_%H-%M-%S_raw.avi", localtime(&t));
        path = std::string(folder) + name;
    }
    RecConfig rc; rc.path = path; rc.frameBytes = (uint32_t)(e->width() * e->height() * 2); rc.frameDur = pal ? 400000 : 333667;
    rc.alignByTimestamps = true; rc.resampleAudio = e->cfg.resample != 0; rc.insertNullFrames = true; rc.poolFrames = 48; rc.diskQueueBytes = 384ull << 20;
    rc.avi.width = e->width(); rc.avi.height = e->height(); rc.avi.rate = pal ? 25 : 30000; rc.avi.scale = pal ? 1 : 1001;
    rc.avi.videoFormat = e->enc.aviFormat(); rc.avi.fccHandler = 0x55594648; rc.avi.hasAudio = true;
    e->sink.resetRec();
    e->usbNow(e->usb0);
    e->restarts.clear();
    { std::lock_guard<std::mutex> l2(e->sink.lcMx); e->sink.lc.reset(e->fpsNominal(), e->width(), e->height()); }
    e->anaValid = false;
    rc.avi.aspectX = 4; rc.avi.aspectY = 3; rc.avi.tvStandard = pal ? 1 : 2; rc.avi.fieldsPerFrame = 2;
    if (!e->rec.start(rc, &e->enc, err)) { e->error = "Could not create the file in " + std::string(folder); return 0; }
    e->lastFile = rc.path; e->lastSummary.clear();
    return 1;
}

void vhs_stop_recording(VhsEngine* e) {
    std::lock_guard<std::mutex> lk(e->mx);
    if (!e->rec.recording()) return;
    e->rec.stop();
    const RecStats& s = e->rec.stats; char b[400];
    snprintf(b, sizeof b, "%s · %llu frames · inserted %llu · dropped %llu · damaged %llu · duplicated %llu · %.2f GB%s", tc(s.frames, e->fpsNominal()).c_str(),
             (unsigned long long)s.frames.load(), (unsigned long long)s.inserted.load(), (unsigned long long)s.dropped.load(),
             (unsigned long long)e->sink.damaged.load(), (unsigned long long)e->sink.dup.load(), s.fileBytes / 1073741824.0,
             e->rec.failed() ? " · STOPPED BY AN ERROR" : "");
    e->lastSummary = b;
    {
        std::lock_guard<std::mutex> l2(e->sink.lcMx);
        e->sink.lc.finish();
        const double fps = e->fpsNominal(); std::vector<AnaEvent> ev;
        for (const RecEvent& x : e->rec.events()) {
            if (x.type == RecEvent::Inserted) ev.push_back({ x.frame / fps, 1, x.count });
            else if (x.type == RecEvent::AudioResync) ev.push_back({ x.frame / fps, 2, 1 });
            else if (x.type == RecEvent::TsResync) ev.push_back({ x.frame / fps, 3, 1 });
        }
        for (auto& x : e->sink.events) if (!x.isDup) ev.push_back({ x.frame / fps, 0, x.n });
        for (uint64_t fr : e->restarts) ev.push_back({ fr / fps, 4, 1 });
        e->ana = analyzeCapture(e->sink.lc, ev, e->pic[0], e->pic[1]);
        e->anaValid = true;
    }
    writeReport(e);
}

void vhs_get_stats(VhsEngine* e, VhsStats* o) {
    memset(o, 0, sizeof *o);
    const RecStats& s = e->rec.stats;
    o->open = e->open; o->recording = e->rec.recording(); o->demo = e->cfg.demo; o->hasAudio = e->cfg.demo ? 1 : e->dev.hasAudio; o->width = e->width(); o->height = e->height();
    o->signalKnown = e->sigKnown; o->signalPresent = e->sigPresent; o->hLock = e->hLock; o->vLock = e->vLock; o->is50Hz = e->is50;
    int64_t now = now100(); uint64_t vf = e->sink.vFrames;
    if (!e->fpsLastT) { e->fpsLastT = now; e->fpsLastFrames = vf; }
    else if (now - e->fpsLastT >= 10000000) {
        e->fps = (vf - e->fpsLastFrames) * 1e7 / (double)(now - e->fpsLastT); e->fpsLastT = now; e->fpsLastFrames = vf;
        if (!e->cfg.demo) {
            uint64_t st = e->dev.parser.statusFields, inf = e->dev.parser.inferredFields;
            uint64_t dSt = st - std::min(st, e->parSt), dInf = inf - std::min(inf, e->parInf);
            e->parityStuck = dSt >= 20 && dInf * 10 >= dSt * 4; e->parSt = st; e->parInf = inf;
            uint64_t vb = e->dev.videoBytes;                 // no USB video for 2 s while open = the stream died
            if (vb == e->stallBytes) e->stallSecs++; else e->stallSecs = 0;
            e->stallBytes = vb;
        } else e->parityStuck = 0;
    }
    o->fps = e->open ? e->fps : 0;
    o->frames = s.frames; o->inserted = s.inserted; o->dropped = s.dropped; o->damaged = e->sink.damaged; o->repeated = e->sink.dup; o->fileBytes = s.fileBytes; o->audioClip = e->sink.clip;
    o->seconds = s.frames / e->fpsNominal(); o->syncPpm = s.syncPpm10 / 10.0; o->syncErrMs = s.syncErrUs / 1000.0; o->encMs = s.encMicros / 1000.0;
    o->compression = s.rawBytes ? 100.0 * s.encBytes / s.rawBytes : 0; o->queue = s.queueDepth; o->recFailed = e->rec.failed();
    { std::lock_guard<std::mutex> lk(e->sink.mx); o->lvLow = e->sink.lvLow; o->lvFloor = e->sink.lvFlo; o->lvHigh = e->sink.lvHigh; o->lvCeil = e->sink.lvCeil; }
    int pl = e->sink.peakL.exchange(0), pr = e->sink.peakR.exchange(0);
    o->peakL = pl > 0 ? 20.0 * log10(pl / 32768.0) : -96.0; o->peakR = pr > 0 ? 20.0 * log10(pr / 32768.0) : -96.0;
    if (!e->cfg.demo) { o->usbErrors = e->dev.isoErrorsV + e->dev.isoErrorsA + e->dev.xferErrors; o->seqGaps = e->dev.parser.counterGaps; }
    o->standard = stdClamp(e->cfg.standard); o->detected = e->detected; o->noColor = e->mono;
    o->parityStuck = e->open ? e->parityStuck : 0; o->fieldToggles = e->fieldToggles;
    o->deviceLost = e->open && !e->cfg.demo && e->dev.lost;
    o->stalled = e->open && !e->cfg.demo && e->stallSecs >= 2;
    o->brightness = e->pic[0]; o->contrast = e->pic[1]; o->saturation = e->pic[2]; o->hue = e->pic[3]; o->sharpness = e->pic[4];
}

void vhs_get_histogram(VhsEngine* e, uint32_t* h) { std::lock_guard<std::mutex> lk(e->sink.mx); memcpy(h, e->sink.hist, sizeof e->sink.hist); }

static inline uint8_t c8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

uint64_t vhs_copy_preview(VhsEngine* e, uint8_t* bgra, int capacity, int deint, uint64_t lastSerial) {
    const int w = e->width(), h = e->height();
    std::vector<uint8_t> f; uint64_t serial;
    {
        std::lock_guard<std::mutex> lk(e->sink.mx);
        serial = e->sink.serial;
        if (!serial || serial == lastSerial || e->sink.last.size() < (size_t)w * h * 2 || capacity < w * h * 4) return e->sink.last.empty() ? 0 : serial;
        f = e->sink.last;
    }
    auto line = [&](const uint8_t* s, const uint8_t* s2, uint8_t* d) {            // s2 != null: average of two lines
        for (int x = 0; x < w; x += 2, s += 4, d += 8) {
            int u, y0, v, y1;
            if (s2) { u = (s[0] + s2[0]) >> 1; y0 = (s[1] + s2[1]) >> 1; v = (s[2] + s2[2]) >> 1; y1 = (s[3] + s2[3]) >> 1; s2 += 4; }
            else { u = s[0]; y0 = s[1]; v = s[2]; y1 = s[3]; }
            u -= 128; v -= 128;
            int rr = 409 * v + 128, gg = -100 * u - 208 * v + 128, bb = 516 * u + 128, c0 = 298 * (y0 - 16), c1 = 298 * (y1 - 16);
            d[0] = c8((c0 + bb) >> 8); d[1] = c8((c0 + gg) >> 8); d[2] = c8((c0 + rr) >> 8); d[3] = 255;
            d[4] = c8((c1 + bb) >> 8); d[5] = c8((c1 + gg) >> 8); d[6] = c8((c1 + rr) >> 8); d[7] = 255;
        }
    };
    for (int y = 0; y < h; y++) {
        const uint8_t* s = f.data() + (size_t)y * w * 2; uint8_t* d = bgra + (size_t)y * w * 4;
        if (deint && (y & 1)) {                                                   // odd rows rebuilt from the top field
            const uint8_t* a = f.data() + (size_t)(y - 1) * w * 2; const uint8_t* b = y + 1 < h ? f.data() + (size_t)(y + 1) * w * 2 : a;
            line(a, b, d);
        } else line(s, nullptr, d);
    }
    return serial;
}

void vhs_set_picture(VhsEngine* e, int which, int value) {
    std::lock_guard<std::mutex> lk(e->mx);
    if (which < 0 || which > 4) return;
    e->pic[which] = value;
    if (!e->open || e->cfg.demo) return;
    // No read-back verification: a slider sends many values and the last one is always written again;
    // verifying each one doubled the time of every change.
    switch (which) {
    case VHS_BRIGHTNESS: e->dev.i2cWr(0x10, (uint8_t)(int8_t)value, false); break;
    case VHS_CONTRAST:   e->dev.i2cWr(0x11, (uint8_t)value, false); break;
    case VHS_SATURATION: e->dev.i2cWr(0x13, (uint8_t)value, false); e->dev.i2cWr(0x14, (uint8_t)value, false); break;
    case VHS_HUE:        e->dev.i2cWr(0x15, (uint8_t)(int8_t)value, false); break;
    case VHS_SHARPNESS:  e->dev.i2cMask(0x12, 0x0f, (uint8_t)(value & 0x0f)); break;
    }
}

int vhs_measure_center(VhsEngine* e, int frames, double* o) {
    double sy = 0, su = 0, sv = 0, syy = 0, sd = 0; long long n = 0; int got = 0;
    uint64_t seen; { std::lock_guard<std::mutex> lk(e->sink.mx); seen = e->sink.serial; }
    auto t0 = std::chrono::steady_clock::now();
    std::vector<uint8_t> f;
    while (got < frames && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
        {
            std::lock_guard<std::mutex> lk(e->sink.mx);
            if (e->sink.serial == seen) f.clear(); else { seen = e->sink.serial; f = e->sink.last; }
        }
        if (f.empty()) { std::this_thread::sleep_for(std::chrono::milliseconds(3)); continue; }
        const int w = e->sink.w, h = e->sink.h;
        if (f.size() < (size_t)w * h * 2) continue;
        for (int y = h / 4; y < h * 3 / 4; y += 2) {
            const uint8_t* r = f.data() + (size_t)y * w * 2;
            for (int x = w / 4; x < w * 3 / 4; x += 2) {
                const uint8_t* p = r + x * 2;                       // UYVY: U Y0 V Y1
                int u = p[0], y0 = p[1], v = p[2], y1 = p[3];
                sy += y0 + y1; syy += (double)y0 * y0 + (double)y1 * y1; su += u; sv += v; sd += abs(y0 - y1); n++;
            }
        }
        got++;
    }
    if (!n) return 0;
    o[0] = sy / (2.0 * n); o[1] = su / n; o[2] = sv / n;
    o[3] = sqrt(std::max(0.0, syy / (2.0 * n) - o[0] * o[0])); o[4] = sd / n;
    return got;
}

void vhs_debug_line(VhsEngine* e, char* buf, int cap) {
    std::unique_lock<std::mutex> lk(e->mx, std::try_to_lock);
    if (!lk.owns_lock()) { snprintf(buf, cap, "diag: engine busy (opening or changing standard)"); return; }
    if (!e->open) { snprintf(buf, cap, "diag: closed"); return; }
    if (e->cfg.demo) { snprintf(buf, cap, "diag: demo"); return; }
    int st = -1, sdt = -1, c1 = -1; char fld[17] = "----------------";
    if (!e->rec.recording()) {
        uint8_t v;
        if (e->dev.i2cRd(0x01, v)) st = v;
        if (e->dev.i2cRd(0x1c, v)) sdt = v;
        if (e->dev.i2cRd(0x0c, v)) c1 = v;
        for (int k = 0; k < 16; k++) { if (e->dev.i2cRd(0x01, v)) fld[k] = (v & 0x10) ? '1' : '0'; std::this_thread::sleep_for(std::chrono::milliseconds(7)); }
    }
    GvStreamParser& p = e->dev.parser;
    snprintf(buf, cap, "diag: standard %s (%d lines) | chip status 0x%02x%s%s%s%s sdt 0x%02x cntrl1 0x%02x | usb video %llu KB, frames %llu, damaged %llu, fields by ID %llu / by gap %llu / inferred parity %llu, short %llu, missing IDs %llu, last field bytes %d/%d | chip FIELD bit %s",
             kStd[stdClamp(e->cfg.standard)].name, kStd[stdClamp(e->cfg.standard)].lines, st & 0xff,
             st < 0 ? " ?" : (st & 0x80) ? " NO-SIGNAL" : "", st >= 0 && (st & 0x40) ? " H" : "", st >= 0 && (st & 0x08) ? " V" : "", st >= 0 && (st & 0x01) ? " 50Hz" : (st >= 0 ? " 60Hz" : ""),
             sdt & 0xff, c1 & 0xff, (unsigned long long)(e->dev.videoBytes / 1024), (unsigned long long)p.frames.load(), (unsigned long long)p.damagedFrames.load(),
             (unsigned long long)p.statusFields.load(), (unsigned long long)p.gapFields.load(), (unsigned long long)p.inferredFields.load(), (unsigned long long)p.shortFields.load(),
             (unsigned long long)p.lostFieldMarks.load(), p.lastFieldBytes[0], p.lastFieldBytes[1], fld);
}

int vhs_get_analysis(VhsEngine* e, VhsAnalysis* o) {
    std::lock_guard<std::mutex> lk(e->mx);
    memset(o, 0, sizeof *o);
    if (!e->anaValid) return 0;
    const RecStats& s = e->rec.stats; const AnaResult& a = e->ana;
    o->valid = 1; o->fps = e->fpsNominal(); o->duration = s.frames / o->fps; o->standard = stdClamp(e->cfg.standard);
    o->frames = (long long)s.frames.load(); o->inserted = (long long)s.inserted.load(); o->dropped = (long long)s.dropped.load();
    o->damaged = (long long)e->sink.damaged.load(); o->duplicated = (long long)e->sink.dup.load();
    for (const RecEvent& x : e->rec.events()) if (x.type == RecEvent::AudioResync) o->realigns++;
    o->restarts = (int)e->restarts.size(); o->failed = e->rec.failed() ? 1 : 0;
    o->resampled = e->cfg.resample; o->syncPpm = s.syncPpm10Avg / 10.0; o->syncResidualMs = s.syncErrUs / 1000.0;
    o->peakDb = e->sink.peakTotal > 0 ? 20.0 * log10(e->sink.peakTotal / 32768.0) : -96.0; o->clippedSamples = (long long)e->sink.clip.load();
    o->mono = a.mono; o->bw = a.bw;
    o->width = e->width(); o->height = e->height();
    o->cropValid = a.crop.valid; o->cropFromScreen = a.crop.fromScreen; o->cropL = a.crop.l; o->cropR = a.crop.r; o->cropT = a.crop.t; o->cropB = a.crop.b;
    o->nParts = (int)std::min<size_t>(a.parts.size(), 4);
    for (int i = 0; i < o->nParts; i++) {
        const AnaPart& p = a.parts[i]; VhsAnaPart& q = o->parts[i];
        q.t0 = p.t0; q.t1 = p.t1; q.blackOut = p.blackOut; q.whiteOut = p.whiteOut; q.blackClip = p.blackClip; q.whiteClip = p.whiteClip;
        q.recBrightness = p.recB; q.recContrast = p.recC; q.altBrightness = p.altB; q.altContrast = p.altC; q.change = p.change;
        q.cropValid = p.crop.valid; q.cropL = p.crop.l; q.cropR = p.crop.r; q.cropT = p.crop.t; q.cropB = p.crop.b;
    }
    o->nStretches = (int)std::min<size_t>(a.stretches.size(), 32); o->moreStretches = (int)(a.stretches.size() - o->nStretches);
    for (int i = 0; i < o->nStretches; i++) {
        const AnaStretch& x = a.stretches[i];
        o->stretches[i] = { x.t0, x.t1, x.kind, x.damaged, x.inserted, x.realigns };
    }
    o->edgeBlank = a.edgeBlank; o->pictureStart = a.picStart; o->pictureEnd = a.picEnd;
    o->curBrightness = e->pic[0] + 128; o->curContrast = (int)lround(e->pic[1] / 1.022);
    snprintf(o->file, sizeof o->file, "%s", e->lastFile.c_str());
    return 1;
}

static void uyvyToBgra(const uint8_t* s, uint8_t* bgra, int pixels) {
    for (int i = 0; i < pixels / 2; i++, s += 4, bgra += 8) {
        int u = s[0] - 128, y0 = s[1], v = s[2] - 128, y1 = s[3];
        int rr = 409 * v + 128, gg = -100 * u - 208 * v + 128, bb = 516 * u + 128, c0 = 298 * (y0 - 16), c1 = 298 * (y1 - 16);
        bgra[0] = c8((c0 + bb) >> 8); bgra[1] = c8((c0 + gg) >> 8); bgra[2] = c8((c0 + rr) >> 8); bgra[3] = 255;
        bgra[4] = c8((c1 + bb) >> 8); bgra[5] = c8((c1 + gg) >> 8); bgra[6] = c8((c1 + rr) >> 8); bgra[7] = 255;
    }
}

int vhs_analysis_still(VhsEngine* e, uint8_t* bgra, int capacity) {
    std::lock_guard<std::mutex> lk(e->sink.lcMx);
    const int W = LevelCollector::SW, H = LevelCollector::SH;
    const auto& s = e->sink.lc.still;
    if (s.size() < (size_t)W * H * 2 || capacity < W * H * 4) return 0;
    uyvyToBgra(s.data(), bgra, W * H);
    return W * H;
}

int vhs_analysis_thumbnail(VhsEngine* e, double t, uint8_t* bgra, int capacity) {
    std::lock_guard<std::mutex> lk(e->sink.lcMx);
    const auto& th = e->sink.lc.thumbs;
    const int W = LevelCollector::TW, H = LevelCollector::TH;
    if (th.empty() || capacity < W * H * 4) return 0;
    size_t best = 0; for (size_t i = 1; i < th.size(); i++) if (std::fabs(th[i].t - t) < std::fabs(th[best].t - t)) best = i;
    const uint8_t* s = th[best].uyvy.data();
    for (int i = 0; i < W * H / 2; i++, s += 4, bgra += 8) {
        int u = s[0] - 128, y0 = s[1], v = s[2] - 128, y1 = s[3];
        int rr = 409 * v + 128, gg = -100 * u - 208 * v + 128, bb = 516 * u + 128, c0 = 298 * (y0 - 16), c1 = 298 * (y1 - 16);
        bgra[0] = c8((c0 + bb) >> 8); bgra[1] = c8((c0 + gg) >> 8); bgra[2] = c8((c0 + rr) >> 8); bgra[3] = 255;
        bgra[4] = c8((c1 + bb) >> 8); bgra[5] = c8((c1 + gg) >> 8); bgra[6] = c8((c1 + rr) >> 8); bgra[7] = 255;
    }
    return W * H;
}

int vhs_standard_lines(int standard) { return kStd[stdClamp(standard)].lines; }
const char* vhs_standard_name(int standard) { return kStd[stdClamp(standard)].name; }

int vhs_set_standard(VhsEngine* e, int standard) {
    std::lock_guard<std::mutex> lk(e->mx);
    standard = stdClamp(standard);
    if (e->rec.recording()) return 0;
    if (kStd[standard].lines != kStd[stdClamp(e->cfg.standard)].lines) return 0;
    e->cfg.standard = standard;
    if (!e->open) return 0;
    if (e->cfg.demo) { e->detected = standard; return 1; }
    e->dev.setStandard(kStd[standard].chip, kStd[standard].setup);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));   // let the decoder settle on the new colour system
    readStatus(e);
    e->decoderInfo = e->dev.decoderInfo();
    return 1;
}

int vhs_device_present(void) { return GvUsb2::present() ? 1 : 0; }

// The isochronous stream stopped delivering video (seen after long idle periods) although the device is
// still there: stop and restart streaming in place. A recording keeps going; the gap becomes inserted
// frames and the audio is re-aligned, and the restart is listed in the report.
int vhs_restart_stream(VhsEngine* e) {
    std::lock_guard<std::mutex> lk(e->mx);
    if (!e->open || e->cfg.demo) return 0;
    if (e->rec.recording()) e->restarts.push_back(e->rec.stats.frames.load());
    e->dev.stop();
    std::string err;
    bool ok = e->dev.start(&e->sink, true, err);
    e->stallSecs = 0; e->stallBytes = e->dev.videoBytes;
    if (!ok) e->error = err;
    return ok ? 1 : 0;
}

int vhs_detect_standard(VhsEngine* e) {
    std::lock_guard<std::mutex> lk(e->mx);
    if (!e->open) return -1;
    if (e->cfg.demo) return stdClamp(e->cfg.standard);
    int r = chipToStd(e->dev.detectStandard(2500));
    if (r >= 0) e->detected = r;
    return r;
}

void vhs_set_monitor(VhsEngine* e, int on, float volume) {
    e->out.setVolume(volume);
    if (on && !e->out.on) { e->out.on = true; e->out.start(); }
    else if (!on && e->out.on) { e->out.on = false; e->out.stop(); }
}

}
