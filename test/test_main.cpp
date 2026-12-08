// Off-device test: synthetic 720x576 YUY2 @25 + 48 kHz audio through the real pipeline.
#include "../src/recorder.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
struct RawEnc : IFrameEncoder {
    bool encode(const uint8_t* in, uint32_t n, uint32_t, const uint8_t** out, uint32_t* on, bool* key) override { *out = in; *on = n; *key = true; return true; }
};
int main(int argc, char** argv) {
    const int W = 720, H = 576; int frames = argc > 2 ? atoi(argv[2]) : 250;
    uint64_t seg = argc > 3 ? strtoull(argv[3], 0, 10) : (1000ull << 20);
    RecConfig c; c.path = argv[1]; c.frameBytes = W * H * 2; c.frameDur = 400000;
    c.avi.width = W; c.avi.height = H; c.avi.rate = 25; c.avi.scale = 1; c.avi.hasAudio = true; c.avi.segmentLimit = seg;
    c.alignByTimestamps = true;
    uint32_t bih[10] = { 40, (uint32_t)W, (uint32_t)H, 1 | (16 << 16), 0x32595559, (uint32_t)(W * H * 2), 0, 0, 0, 0 };
    c.avi.videoFormat.assign((uint8_t*)bih, (uint8_t*)bih + 40); c.avi.fccHandler = 0x32595559;
    Recorder r; RawEnc e; std::string err;
    r.log = [](const char* s) { printf("LOG %s\n", s); };
    std::vector<uint8_t> f(c.frameBytes); std::vector<int16_t> a(1920 * 2);
    RefTime t0 = 123456789; uint64_t asamp = 0; double ph = 0;
    auto audio = [&](RefTime upTo) {            // deliver 40 ms blocks up to time
        while ((RefTime)(asamp * 10000000ull / 48000) + 400000 <= upTo) {
            for (int i = 0; i < 1920; i++) { a[2 * i] = a[2 * i + 1] = (int16_t)(8000 * sin(ph)); ph += 2 * M_PI * 440 / 48000; }
            RefTime ts = t0 + (RefTime)(asamp * 10000000ull / 48000);
            r.onAudio((uint8_t*)a.data(), 1920 * 4, ts, ts + 400000 + 30000);
            asamp += 1920;
        }
    };
    audio(1000 * 10000 - 137000);               // 1 s of "preview" audio before recording, off the frame grid
    if (!r.start(c, &e, err)) { printf("start failed: %s\n", err.c_str()); return 1; }
    int sent = 0;
    for (int i = 0; i < frames; i++) {
        RefTime rel = 1000 * 10000 + (RefTime)i * 400000;
        if (i == 100) continue;                  // the device loses one frame -> expect 1 null inserted
        RefTime ts = t0 + rel;
        if (i == 150) ts += 390000;              // one frame merely delivered late -> expect NO insertion
        ts += (RefTime)i * 40;                   // 100 ppm clock drift -> expect NO insertion
        for (int y = 0; y < H; y++) for (int x = 0; x < W * 2; x += 2) { f[y * W * 2 + x] = (uint8_t)(x / 2 + i * 4 + y); f[y * W * 2 + x + 1] = 128; }
        r.onVideo(f.data(), c.frameBytes, ts, ts + 400000 + 20000); sent++;
        audio(rel + 400000);
        while (r.stats.queueDepth > 8) std::this_thread::yield();
    }
    r.stop();
    printf("qpeak=%d encus=%d max=%d\n", r.stats.queuePeak.load(), r.stats.encMicros.load(), r.stats.encMicrosMax.load()); printf("sent=%d frames=%llu inserted=%llu dropped=%llu late=%llu audio=%llu startOffTs=%lld startOffArr=%lld failed=%d\n", sent,
           (unsigned long long)r.stats.frames, (unsigned long long)r.stats.inserted, (unsigned long long)r.stats.dropped,
           (unsigned long long)r.stats.lateFrames, (unsigned long long)r.stats.audioSamples,
           (long long)r.stats.startOffsetTs, (long long)r.stats.startOffsetArr, (int)r.failed());
    return 0;
}
