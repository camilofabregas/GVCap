// gvcap-cli: lossless VHS capture from an I-O DATA GV-USB2 on macOS, without a kernel driver.
// Same recording engine as the GVCap app (AVI OpenDML writer, frame-exact timeline, audio kept in
// sync by few-ppm resampling, per-capture report); the device is driven directly through libusb.
#include "gvusb2.h"
#include "huffyuv.h"
#include "../src/recorder.h"
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#define VERSION "0.1.6-mac"

static std::atomic<bool> g_quit{false};
static void onSignal(int) { g_quit = true; }
static int64_t now100() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 100; }

struct Options {
    std::string mode = "record", outDir, input = "svideo", std_ = "ntsc";
    int seconds = 0, brightness = INT32_MIN, contrast = -1, saturation = -1, hue = INT32_MIN, sharpness = -1;
    bool preview = false, audio = true, resample = true, swapFields = false;
};

static void usage() {
    printf(
        "gvcap-cli " VERSION " - lossless VHS capture with the GV-USB2 (HuffYUV in AVI)\n\n"
        "  gvcap-cli probe                  identifies the capture device and shows the signal status\n"
        "  gvcap-cli test [--seconds N]     receives video and audio for N seconds without recording and shows stats\n"
        "  gvcap-cli record [options]       records until Ctrl+C (or --seconds N)\n"
        "  gvcap-cli selftest FILE.avi      tests the recording engine without the capture device\n"
        "  gvcap-cli dump                   diagnostics: shows what arrives over USB for 3 seconds\n\n"
        "Options:\n"
        "  --input svideo|composite   input (default svideo)\n"
        "  --std ntsc|pal             525 lines/29.97 (default) or 625 lines/25\n"
        "  --out FOLDER               output folder (default ~/Movies/GVCap)\n"
        "  --seconds N                stop automatically after N seconds\n"
        "  --preview                  preview window (uses ffplay)\n"
        "  --brightness -128..127  --contrast 0..255  --saturation 0..255  --hue -128..127  --sharpness 0..15\n"
        "                             decoder registers; without the option the chip default stays\n"
        "  --swap-fields              swaps which field goes on the even lines (if the picture looks combed)\n"
        "  --no-audio                 video only\n"
        "  --no-resample              untouched audio, no drift correction\n");
}

// -------------------------------------------------------------------------------------------------
// Sink: device -> recorder, plus the VHS-specific monitoring (levels, frozen frames, damaged frames)
// -------------------------------------------------------------------------------------------------
struct Monitor : GvSink {
    Recorder* rec = nullptr;
    int w = 720, h = 480;
    std::mutex mx; std::vector<uint8_t> last; bool fresh = false;            // 'last' is also read by the preview thread
    std::atomic<uint64_t> vFrames{0}, aBytes{0}, dup{0}, damaged{0}, clip{0};
    std::atomic<int> peak{0}, peakTotal{0};
    std::atomic<int64_t> firstV{0}, lastV{0}, minGap{INT64_MAX}, maxGap{0};
    // level accumulators (video thread only, read after stop)
    double lvLow = 0, lvFlo = 0, lvHigh = 0, lvCeil = 0;                      // last frame, percent
    double sumLow = 0, sumFlo = 0, sumHigh = 0, sumCeil = 0, maxFlo = 0, maxCeil = 0; uint64_t lvN = 0, clipFrames = 0;
    struct Ev { uint64_t frame; int n; bool isDup; }; std::vector<Ev> events; uint64_t recIdx = 0;

    void onVideo(const uint8_t* f, uint32_t n, int64_t t0, int64_t t1, bool bad) override {
        int64_t prev = lastV.exchange(t0);
        if (!firstV) firstV = t0;
        else { int64_t g = t0 - prev; if (g < minGap) minGap = g; if (g > maxGap) maxGap = g; }
        vFrames++;
        bool recording = rec && rec->recording();
        if (rec) rec->onVideo(f, n, t0, t1);
        // levels of the active picture (UYVY: luma is every second byte); every other line is enough
        uint32_t hist[256] = { 0 }; uint64_t tot = 0;
        for (int y = 8; y < h - 12; y += 2) {
            const uint8_t* s = f + (size_t)y * w * 2 + 33;
            for (int x = 16; x < w - 16; x++, s += 2) hist[*s]++;
            tot += w - 32;
        }
        uint64_t low = 0, high = 0; for (int i = 0; i < 16; i++) low += hist[i]; for (int i = 236; i < 256; i++) high += hist[i];
        lvLow = 100.0 * low / tot; lvFlo = 100.0 * (hist[0] + hist[1]) / tot; lvHigh = 100.0 * high / tot; lvCeil = 100.0 * (hist[254] + hist[255]) / tot;
        bool isDup;
        {
            std::lock_guard<std::mutex> lk(mx);
            isDup = last.size() == n && memcmp(last.data(), f, n) == 0;
            if (!isDup) last.assign(f, f + n);
            fresh = true;
        }
        if (recording) {
            uint64_t idx = recIdx++;
            lvN++; sumLow += lvLow; sumFlo += lvFlo; sumHigh += lvHigh; sumCeil += lvCeil;
            maxFlo = std::max(maxFlo, lvFlo); maxCeil = std::max(maxCeil, lvCeil);
            if (lvFlo > 0.5 || lvCeil > 0.5) clipFrames++;
            if (isDup) { dup++; addEvent(idx, true); }
            if (bad) { damaged++; addEvent(idx, false); }
        }
    }
    void addEvent(uint64_t idx, bool isDup) {
        if (!events.empty() && events.back().isDup == isDup && events.back().frame + events.back().n == idx) events.back().n++;
        else if (events.size() < 1000) events.push_back({ idx, 1, isDup });
    }
    void onAudio(const uint8_t* pcm, uint32_t n, int64_t t0, int64_t t1) override {
        aBytes += n;
        if (rec) rec->onAudio(pcm, n, t0, t1);
        const int16_t* s = (const int16_t*)pcm; int pk = 0, c = 0;
        for (uint32_t i = 0; i < n / 2; i++) { int v = abs(s[i]); if (v > pk) pk = v; if (v >= 32767) c++; }
        if (pk > peak) peak = pk;
        if (pk > peakTotal) peakTotal = pk;
        if (c && rec && rec->recording()) clip += c;
    }
};

// -------------------------------------------------------------------------------------------------
// Preview: latest frame piped to ffplay from its own thread; it can never hold the capture back.
// -------------------------------------------------------------------------------------------------
static void previewThread(Monitor* m, int w, int h, bool pal) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "ffplay -loglevel quiet -f rawvideo -pixel_format uyvy422 -video_size %dx%d -framerate %s "
             "-autoexit -fflags nobuffer -flags low_delay -framedrop -vf \"bwdif=1,setdar=4/3\" -window_title \"GVCap - preview\" -i - 2>/dev/null",
             w, h, pal ? "25" : "30000/1001");
    FILE* p = popen(cmd, "w");
    if (!p) { fprintf(stderr, "warning: could not start ffplay for the preview\n"); return; }
    std::vector<uint8_t> frame;
    while (!g_quit) {
        bool have = false;
        { std::lock_guard<std::mutex> lk(m->mx); if (m->fresh) { frame = m->last; m->fresh = false; have = true; } }
        if (have) { if (fwrite(frame.data(), 1, frame.size(), p) != frame.size()) break; fflush(p); }
        else usleep(4000);
    }
    pclose(p);
}

// -------------------------------------------------------------------------------------------------
// 24-bit BMP of a UYVY frame. mode 0 = frame as woven, 1 = even rows only (line-doubled), 2 = odd rows only.
static void saveBmp(const char* path, const std::vector<uint8_t>& f, int w, int h, int mode) {
    if (f.size() < (size_t)w * h * 2) return;
    FILE* fp = fopen(path, "wb"); if (!fp) return;
    uint32_t row = (uint32_t)w * 3, size = 54 + row * h; uint8_t hd[54] = { 'B', 'M' };
    memcpy(hd + 2, &size, 4); uint32_t off = 54, ih = 40; memcpy(hd + 10, &off, 4); memcpy(hd + 14, &ih, 4);
    int32_t ww = w, hh = -h; memcpy(hd + 18, &ww, 4); memcpy(hd + 22, &hh, 4); uint16_t pl = 1, bpp = 24; memcpy(hd + 26, &pl, 2); memcpy(hd + 28, &bpp, 2);
    fwrite(hd, 1, 54, fp);
    std::vector<uint8_t> line(row);
    auto c8 = [](int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (int y = 0; y < h; y++) {
        int sy = mode == 0 ? y : mode == 1 ? (y & ~1) : (y | 1);
        const uint8_t* s = f.data() + (size_t)sy * w * 2;
        for (int x = 0; x < w; x += 2, s += 4) {
            int u = s[0] - 128, v = s[2] - 128;
            for (int k = 0; k < 2; k++) {
                int c = 298 * (s[1 + 2 * k] - 16);
                line[(x + k) * 3] = c8((c + 516 * u + 128) >> 8); line[(x + k) * 3 + 1] = c8((c - 100 * u - 208 * v + 128) >> 8); line[(x + k) * 3 + 2] = c8((c + 409 * v + 128) >> 8);
            }
        }
        fwrite(line.data(), 1, row, fp);
    }
    fclose(fp);
}
// Field-order check on a frame: with the right order, neighbouring rows are more alike than with the fields swapped.
static void fieldOrderMetric(const std::vector<uint8_t>& f, int w, int h, double& asIs, double& swapped) {
    asIs = swapped = 0; if (f.size() < (size_t)w * h * 2) return;
    auto rowDiff = [&](int a, int b) { double d = 0; const uint8_t* p = f.data() + (size_t)a * w * 2 + 1; const uint8_t* q = f.data() + (size_t)b * w * 2 + 1; for (int x = 0; x < w; x++) d += abs(p[2 * x] - q[2 * x]); return d / w; };
    int n = 0;
    for (int y = 20; y + 3 < h - 20; y += 2, n++) { asIs += rowDiff(y + 1, y + 2); swapped += rowDiff(y, y + 3); }   // rows in display order: as-is 0,1,2,3 ; swapped 1,0,3,2
    if (n) { asIs /= n; swapped /= n; }
}

static std::string tc(uint64_t frame, double fps) {
    double sec = frame / fps; int t = (int)sec; char b[40];
    snprintf(b, sizeof b, "%02d:%02d:%02d.%02d", t / 3600, t / 60 % 60, t % 60, (int)((sec - t) * 100)); return b;
}

static void writeReport(const std::string& avi, Recorder& rec, Monitor& mon, GvUsb2& dev, const Options& o, double fps, const std::string& decoderInfo) {
    std::string path = avi.substr(0, avi.size() - 4) + ".txt";
    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    const RecStats& s = rec.stats;
    fprintf(f, "gvcap-cli " VERSION " - capture report\nFile: %s\n", avi.c_str());
    fprintf(f, "Video: %dx%d UYVY 4:2:2, %.3f fps, HuffYUV (%.1f %% of uncompressed size), input %s\n", dev.width(), dev.height(), fps,
            s.rawBytes ? 100.0 * s.encBytes / s.rawBytes : 0.0, o.input.c_str());
    if (dev.hasAudio) fprintf(f, "Audio: 48000 Hz, 16-bit, 2 channels (from the capture device)\n");
    fprintf(f, "Duration: %s (%llu frames)\n%s\n", tc(s.frames, fps).c_str(), (unsigned long long)s.frames.load(), decoderInfo.c_str());
    fprintf(f, "== Video integrity ==\n");
    fprintf(f, "Inserted null frames (gap in the USB timeline): %llu\n", (unsigned long long)s.inserted.load());
    fprintf(f, "Dropped frames (Mac could not keep up, buffer full): %llu\n", (unsigned long long)s.dropped.load());
    fprintf(f, "Damaged frames (lost USB packets or incomplete field): %llu\n", (unsigned long long)mon.damaged.load());
    fprintf(f, "Duplicated or frozen frames (identical to the previous one): %llu\n", (unsigned long long)mon.dup.load());
    fprintf(f, "USB: video packet errors %llu, audio packet errors %llu, sequence gaps %llu, short fields %llu, missing field IDs %llu, clock re-anchors video %llu / audio %llu, transfer errors %llu\n",
            (unsigned long long)dev.isoErrorsV.load(), (unsigned long long)dev.isoErrorsA.load(), (unsigned long long)dev.parser.counterGaps.load(),
            (unsigned long long)dev.parser.shortFields.load(), (unsigned long long)dev.parser.lostFieldMarks.load(),
            (unsigned long long)dev.clockResyncsV.load(), (unsigned long long)dev.clockResyncsA.load(), (unsigned long long)dev.xferErrors.load());
    for (const RecEvent& e : rec.events()) {
        if (e.type == RecEvent::Inserted) fprintf(f, "  %s  %d null frame(s) inserted\n", tc(e.frame, fps).c_str(), e.count);
        else if (e.type == RecEvent::Dropped) fprintf(f, "  %s  frame dropped by the Mac\n", tc(e.frame, fps).c_str());
        else if (e.type == RecEvent::TsResync) fprintf(f, "  %s  timeline jump\n", tc(e.frame, fps).c_str());
    }
    for (auto& e : mon.events)
        fprintf(f, "  %s  %d frame(s) %s\n", tc(e.frame, fps).c_str(), e.n, e.isDup ? (e.n >= 5 ? "identical in a row (frozen picture or no signal)" : "identical in a row (duplicate)") : "damaged");
    fprintf(f, "\n== A/V sync ==\n");
    if (dev.hasAudio) {
        if (o.resample) fprintf(f, "Audio resampled to follow the video: average correction %+.1f ppm (%+.0f ms per hour); residual error at the end %+.2f ms\n",
                                s.syncPpm10Avg / 10.0, s.syncPpm10Avg / 10.0 * 3.6, s.syncErrUs / 1000.0);
        else fprintf(f, "Audio not resampled: accumulated A/V drift at the end %+.1f ms\n", s.syncErrUs / 1000.0);
        fprintf(f, "Start aligned to the USB bus clock (shared by video and audio): first audio block %+.2f ms from the first frame\n", s.startOffsetTs / 10000.0);
    }
    fprintf(f, "\n== Levels ==\n");
    if (mon.lvN) {
        fprintf(f, "Luma below 16: %.2f %% average · clipped at the floor: %.3f %% average, %.2f %% max\n", mon.sumLow / mon.lvN, mon.sumFlo / mon.lvN, mon.maxFlo);
        fprintf(f, "Luma above 235: %.2f %% average · clipped at the ceiling: %.3f %% average, %.2f %% max\n", mon.sumHigh / mon.lvN, mon.sumCeil / mon.lvN, mon.maxCeil);
        fprintf(f, "Frames with noticeable clipping (over 0.5 %% at the floor or ceiling): %.1f %%\n", 100.0 * mon.clipFrames / mon.lvN);
    }
    if (dev.hasAudio) fprintf(f, "Audio: peak %.1f dBFS · clipped samples: %llu\n", mon.peakTotal > 0 ? 20.0 * log10(mon.peakTotal / 32768.0) : -96.0, (unsigned long long)mon.clip.load());
    fprintf(f, "\n== Performance ==\nCodec: %.2f ms per frame average, %.2f ms max · max capture→codec queue: %d\n", s.encMicros / 1000.0, s.encMicrosMax / 1000.0, s.queuePeak.load());
    fclose(f);
    printf("Informe: %s\n", path.c_str());
}

// -------------------------------------------------------------------------------------------------
// Self-test: a synthetic packet stream goes through the real parser, recorder, HuffYUV and AVI writer.
// -------------------------------------------------------------------------------------------------
static int selftest(const std::string& out) {
    const int W = 720, H = 480, FR = 90;
    Recorder rec; Monitor mon; mon.rec = &rec; HuffyuvEncoder enc; std::string err;
    if (!enc.open(W, H, 30000, 1001, err)) { printf("FALLO: %s\n", err.c_str()); return 1; }
    RecConfig rc; rc.path = out; rc.frameBytes = W * H * 2; rc.frameDur = 333667; rc.alignByTimestamps = true;
    rc.avi.width = W; rc.avi.height = H; rc.avi.rate = 30000; rc.avi.scale = 1001; rc.avi.videoFormat = enc.aviFormat();
    rc.avi.fccHandler = 0x55594648; rc.avi.hasAudio = true;
    GvStreamParser parser;
    parser.reset(W, H, [&](const uint8_t* f, uint32_t n, int64_t t0, int64_t t1, bool bad) { mon.onVideo(f, n, t0, t1, bad); });
    if (!rec.start(rc, &enc, err)) { printf("FALLO: %s\n", err.c_str()); return 1; }
    FILE* ref = fopen((out + ".ref.uyvy").c_str(), "wb");
    std::vector<uint8_t> frame((size_t)W * H * 2), pkt(3072); std::vector<int16_t> au(1920 * 2);
    int counter = 0; int64_t us = 0; uint32_t seed = 1; double ph = 0; int64_t audioT = 0;
    auto status = [&](bool top) { uint8_t s[4] = { (uint8_t)(top ? 0xC0 : 0x80), 0, 0, 0 }; counter = (counter + 1) % 64; parser.packet(s, 4, us * 1250); us++; };
    auto field = [&](int first) {
        std::vector<uint8_t> data; for (int y = first; y < H; y += 2) data.insert(data.end(), frame.begin() + (size_t)y * W * 2, frame.begin() + (size_t)(y + 1) * W * 2);
        for (size_t off = 0; off < data.size();) {
            size_t n = std::min<size_t>(3068, data.size() - off);
            pkt[0] = 0; pkt[1] = (uint8_t)counter; pkt[2] = pkt[3] = 0; memcpy(&pkt[4], &data[off], n);
            parser.packet(pkt.data(), (int)n + 4, us * 1250); counter = (counter + 1) % 64; off += n; us++;
        }
        us = (us / 133 + 1) * 133 + (first ? 1 : 0);          // next field ~16.7 ms later
    };
    for (int i = 0; i <= FR; i++) {                            // one extra: a frame is delivered when the next one starts
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            seed = seed * 1664525u + 1013904223u;
            frame[((size_t)y * W + x) * 2 + 1] = (uint8_t)(16 + ((x + y + i * 3) % 200) + ((seed >> 24) & 7));
            frame[((size_t)y * W + x) * 2] = (uint8_t)(128 + ((x / 2 + i) % 40) - 20);
        }
        if (i < FR) fwrite(frame.data(), 1, frame.size(), ref);
        status(true); field(0); status(false); field(1);
        while (audioT + 400000 <= us * 1250) {
            for (int k = 0; k < 1920; k++) { au[2 * k] = au[2 * k + 1] = (int16_t)(9000 * sin(ph)); ph += 2 * M_PI * 440 / 48000; }
            mon.onAudio((uint8_t*)au.data(), 1920 * 4, audioT, audioT + 400000); audioT += 400000;
        }
        while (rec.stats.queueDepth > 8) usleep(1000);
    }
    fclose(ref);
    rec.stop();
    printf("selftest: frames=%llu (expected %d) damaged=%llu gaps=%llu inserted=%llu dropped=%llu audio=%llu bytes=%llu ratio=%.1f%%\n",
           (unsigned long long)rec.stats.frames.load(), FR, (unsigned long long)parser.damagedFrames.load(), (unsigned long long)parser.counterGaps.load(),
           (unsigned long long)rec.stats.inserted.load(), (unsigned long long)rec.stats.dropped.load(), (unsigned long long)rec.stats.audioSamples.load(),
           (unsigned long long)rec.stats.fileBytes.load(), rec.stats.rawBytes ? 100.0 * rec.stats.encBytes / rec.stats.rawBytes : 0.0);
    bool ok = rec.stats.frames == (uint64_t)FR && parser.damagedFrames == 0 && rec.stats.inserted == 0 && rec.stats.dropped == 0 && !rec.failed();
    printf(ok ? "selftest OK\n" : "selftest FALLO\n");
    return ok ? 0 : 1;
}

// -------------------------------------------------------------------------------------------------
int main(int argc, char** argv) {
    Options o;
    if (argc < 2) { usage(); return 0; }
    o.mode = argv[1];
    std::string selfOut;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--input") o.input = next(); else if (a == "--std") o.std_ = next(); else if (a == "--out") o.outDir = next();
        else if (a == "--seconds") o.seconds = atoi(next().c_str()); else if (a == "--preview") o.preview = true;
        else if (a == "--brightness") o.brightness = atoi(next().c_str()); else if (a == "--contrast") o.contrast = atoi(next().c_str());
        else if (a == "--saturation") o.saturation = atoi(next().c_str()); else if (a == "--hue") o.hue = atoi(next().c_str());
        else if (a == "--sharpness") o.sharpness = atoi(next().c_str()); else if (a == "--no-audio") o.audio = false;
        else if (a == "--no-resample") o.resample = false; else if (a == "--swap-fields") o.swapFields = true; else if (a[0] != '-') selfOut = a;
        else { fprintf(stderr, "unknown option: %s\n\n", a.c_str()); usage(); return 2; }
    }
    if (o.mode == "selftest") { if (selfOut.empty()) { usage(); return 2; } return selftest(selfOut); }
    if (o.mode != "probe" && o.mode != "test" && o.mode != "record" && o.mode != "dump") { usage(); return 2; }

    signal(SIGINT, onSignal); signal(SIGTERM, onSignal); signal(SIGPIPE, SIG_IGN);
    const bool pal = o.std_ == "pal";
    const double fps = pal ? 25.0 : 30000.0 / 1001.0;

    GvUsb2 dev; std::string err;
    if (!dev.open(err)) { fprintf(stderr, "ERROR: %s\n", err.c_str()); return 1; }
    printf("%s", dev.describe().c_str());
    GvConfig cfg; cfg.pal = pal; cfg.svideo = o.input != "composite";
    cfg.brightness = o.brightness; cfg.contrast = o.contrast; cfg.saturation = o.saturation; cfg.hue = o.hue; cfg.sharpness = o.sharpness;
    if (!dev.init(cfg, err)) { fprintf(stderr, "ERROR: %s\n", err.c_str()); return 1; }
    printf("Audio from the capture device's own interface: %s\n", dev.hasAudio ? "yes" : "NOT available");

    Recorder rec; Monitor mon; mon.w = dev.width(); mon.h = dev.height();
    if (o.mode == "record") mon.rec = &rec;              // from the start: the recorder keeps the last seconds of audio for alignment
    rec.log = [](const char* s) { fprintf(stderr, "[rec] %s\n", s); };
    dev.diag = o.mode == "dump";
    dev.parser.swapFields = o.swapFields;
    if (!dev.start(&mon, o.audio, err)) { fprintf(stderr, "ERROR: %s\n", err.c_str()); return 1; }
    usleep(1500000);                                         // let the decoder lock before reading its status
    std::string info = dev.decoderInfo();                    // read once, before recording: never polled during capture
    printf("%s", info.c_str());
    if (o.mode == "dump") {
        usleep(1500000);
        printf("In 3 s: %llu complete frames\n%s", (unsigned long long)mon.vFrames.load(), dev.dump().c_str());
        std::vector<uint8_t> fr; { std::lock_guard<std::mutex> lk(mon.mx); fr = mon.last; }
        if (!fr.empty()) {
            double a = 0, b = 0; fieldOrderMetric(fr, dev.width(), dev.height(), a, b);
            printf("--- field order (lower = more likely): as is %.2f, swapped %.2f\n", a, b);
            saveBmp("dump_frame.bmp", fr, dev.width(), dev.height(), 0);
            saveBmp("dump_field_even.bmp", fr, dev.width(), dev.height(), 1);
            saveBmp("dump_field_odd.bmp", fr, dev.width(), dev.height(), 2);
            printf("--- images saved in this folder: dump_frame.bmp, dump_field_even.bmp, dump_field_odd.bmp\n");
        } else printf("--- no frame was assembled, nothing to save\n");
        dev.close(); return 0;
    }
    if (o.mode == "probe") {
        printf("In 1.5 s: %llu frames, %llu video bytes, %llu audio bytes, iso errors %llu\n", (unsigned long long)mon.vFrames.load(),
               (unsigned long long)dev.videoBytes.load(), (unsigned long long)mon.aBytes.load(), (unsigned long long)dev.isoErrorsV.load());
        dev.close(); return 0;
    }
#ifdef __APPLE__
    { char c[64]; snprintf(c, sizeof c, "caffeinate -i -m -w %d &", (int)getpid()); if (system(c) != 0) {} }   // no sleep while capturing
#endif
    std::thread pv;
    if (o.preview) pv = std::thread(previewThread, &mon, dev.width(), dev.height(), pal);

    HuffyuvEncoder enc; std::string avi;
    if (o.mode == "record") {
        if (o.outDir.empty()) { const char* home = getenv("HOME"); o.outDir = std::string(home ? home : ".") + "/Movies/GVCap"; }
        mkdir(o.outDir.c_str(), 0755);
        if (!enc.open(dev.width(), dev.height(), pal ? 25 : 30000, pal ? 1 : 1001, err)) { fprintf(stderr, "ERROR: %s\n", err.c_str()); g_quit = true; }
        else {
            time_t t = time(nullptr); char name[64]; strftime(name, sizeof name, "/VHS_%Y-%m-%d_%H-%M-%S_raw.avi", localtime(&t));
            avi = o.outDir + name;
            RecConfig rc; rc.path = avi; rc.frameBytes = (uint32_t)(dev.width() * dev.height() * 2); rc.frameDur = pal ? 400000 : 333667;
            rc.alignByTimestamps = true; rc.resampleAudio = o.resample; rc.insertNullFrames = true; rc.poolFrames = 48; rc.diskQueueBytes = 384ull << 20;
            rc.avi.width = dev.width(); rc.avi.height = dev.height(); rc.avi.rate = pal ? 25 : 30000; rc.avi.scale = pal ? 1 : 1001;
            rc.avi.videoFormat = enc.aviFormat(); rc.avi.fccHandler = 0x55594648 /* 'HFYU' */; rc.avi.hasAudio = dev.hasAudio && o.audio;
            if (!rec.start(rc, &enc, err)) { fprintf(stderr, "ERROR: could not create %s\n", avi.c_str()); g_quit = true; avi.clear(); }
            else printf("RECORDING -> %s   (Ctrl+C to stop)\n", avi.c_str());
        }
    } else printf("TEST, not recording (Ctrl+C to stop)\n");

    int64_t t0 = now100(); uint64_t lastV = mon.vFrames, lastA = mon.aBytes; int64_t lastT = t0;
    while (!g_quit) {
        usleep(1000000);
        int64_t t = now100(); double dt = (t - lastT) / 1e7; lastT = t;
        uint64_t v = mon.vFrames, a = mon.aBytes; double vf = (v - lastV) / dt, ar = (a - lastA) / 4.0 / dt; lastV = v; lastA = a;
        int pk = mon.peak.exchange(0); double db = pk > 0 ? 20.0 * log10(pk / 32768.0) : -96.0;
        const RecStats& s = rec.stats;
        // one short line, redrawn in place (kept under ~105 columns so it does not wrap)
        if (o.mode == "record")
            printf("\r\033[K%s ins %llu drop %llu dmg %llu dup %llu | floor %.2f%% ceil %.2f%% | audio %.0f dB | sync %+.1f ppm | %.1f GB",
                   tc(s.frames, fps).c_str(), (unsigned long long)s.inserted.load(), (unsigned long long)s.dropped.load(),
                   (unsigned long long)mon.damaged.load(), (unsigned long long)mon.dup.load(), mon.lvFlo, mon.lvCeil, db,
                   s.syncPpm10 / 10.0, s.fileBytes / 1073741824.0);
        else
            printf("\r\033[K%4.0fs %.2f fps | dmg %llu gaps %llu short %llu usbErr %llu | floor %.2f%% ceil %.2f%% | audio %.0f dB",
                   (t - t0) / 1e7, vf, (unsigned long long)dev.parser.damagedFrames.load(), (unsigned long long)dev.parser.counterGaps.load(),
                   (unsigned long long)dev.parser.shortFields.load(), (unsigned long long)(dev.isoErrorsV.load() + dev.isoErrorsA.load()), mon.lvFlo, mon.lvCeil, db);
        (void)ar;
        fflush(stdout);
        if (o.seconds > 0 && (t - t0) / 1e7 >= o.seconds) break;
        if (rec.failed()) { fprintf(stderr, "\nRecording ERROR: %s\n", rec.failReason()); break; }
    }
    printf("\n");
    g_quit = true;
    if (rec.recording()) rec.stop();
    dev.stop();
    mon.rec = nullptr;
    if (o.mode == "test")
        printf("Total: %llu frames (frame interval min %.2f ms, max %.2f ms), %llu audio bytes, %llu damaged frames, %llu identical\n",
               (unsigned long long)mon.vFrames.load(), mon.minGap.load() / 10000.0, mon.maxGap.load() / 10000.0, (unsigned long long)mon.aBytes.load(),
               (unsigned long long)dev.parser.damagedFrames.load(), (unsigned long long)mon.dup.load());
    if (!avi.empty()) {
        const RecStats& s = rec.stats;
        printf("Capture: %s · %llu frames · inserted %llu · dropped %llu · damaged %llu · duplicated %llu · %.2f GB\n", tc(s.frames, fps).c_str(),
               (unsigned long long)s.frames.load(), (unsigned long long)s.inserted.load(), (unsigned long long)s.dropped.load(),
               (unsigned long long)mon.damaged.load(), (unsigned long long)mon.dup.load(), s.fileBytes / 1073741824.0);
        writeReport(avi, rec, mon, dev, o, fps, info);
    }
    fflush(stdout);
    // The preview window is closed last and never waited for: a stuck ffplay must not hold back the report.
    if (pv.joinable()) pv.detach();
    dev.close();
    return 0;
}
