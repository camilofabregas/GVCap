// Off-device test of the audio sync controller: VCR frame rate off by N ppm, 200 ms audio blocks, arrival jitter.
#include "../src/recorder.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
struct RawEnc : IFrameEncoder {
    bool encode(const uint8_t* in, uint32_t n, uint32_t, const uint8_t** out, uint32_t* on, bool* key) override { *out = in; *on = n; *key = true; return true; }
};
int main(int argc, char** argv) {
    double ppm = atof(argv[2]); int minutes = atoi(argv[3]); bool resample = atoi(argv[4]) != 0;
    const int W = 16, H = 16;
    RecConfig c; c.path = argv[1]; c.frameBytes = W * H * 2; c.frameDur = 333667; c.resampleAudio = resample;
    c.avi.width = W; c.avi.height = H; c.avi.rate = 30000; c.avi.scale = 1001; c.avi.hasAudio = true;
    uint32_t bih[10] = { 40, W, H, 1 | (16 << 16), 0x32595559, W * H * 2, 0, 0, 0, 0 };
    c.avi.videoFormat.assign((uint8_t*)bih, (uint8_t*)bih + 40); c.avi.fccHandler = 0x32595559;
    Recorder r; RawEnc e; std::string err;
    std::mt19937 rng(1); std::uniform_real_distribution<double> jit(-30000, 30000);   // +-3 ms
    std::vector<uint8_t> f(c.frameBytes, 128); std::vector<int16_t> a(9600 * 2);
    if (!r.start(c, &e, err)) return 1;
    // real time axis in 100 ns. Audio: exact 48 kHz. Video: frame period = nominal * (1 + ppm) (VCR slightly slow).
    double realDur = 10000000.0 * 1001 / 30000 * (1 + ppm * 1e-6);
    long long frames = (long long)(minutes * 60.0 * 1e7 / realDur); uint64_t asamp = 0; double ph = 0;
    double nextA = 2000000;                       // audio blocks every 200 ms
    for (long long i = 0; i < frames; i++) {
        double tv = (i + 1) * realDur;            // frame i is complete at this real time
        while (nextA <= tv) {
            for (int k = 0; k < 9600; k++) { a[2 * k] = a[2 * k + 1] = (int16_t)std::lround(12000 * sin(ph)); ph += 2 * M_PI * 1000 / 48000; if (ph > 2 * M_PI) ph -= 2 * M_PI; }
            r.onAudio((uint8_t*)a.data(), 9600 * 4, kNoTime, (RefTime)(nextA + jit(rng)));
            asamp += 9600; nextA += 2000000;
        }
        r.onVideo(f.data(), c.frameBytes, (RefTime)(tv), (RefTime)(tv + jit(rng)));
        while (r.stats.queueDepth > 64) std::this_thread::yield();
        if (i % (frames / 6) == 0 && i) printf("  t=%5.1f min  corr=%+.1f ppm  err=%+.2f ms\n", tv / 6e8, r.stats.syncPpm10 / 10.0, r.stats.syncErrUs / 1000.0);
    }
    r.stop();
    double vsec = r.stats.frames * 1001.0 / 30000, asec = r.stats.audioSamples / 48000.0;
    printf("ppm=%g resample=%d: frames=%llu inserted=%llu audioIn=%llu audioOut=%llu  end A-V = %+.1f ms  avgCorr=%+.1f ppm\n", ppm, (int)resample,
           (unsigned long long)r.stats.frames, (unsigned long long)r.stats.inserted, (unsigned long long)asamp, (unsigned long long)r.stats.audioSamples, (asec - vsec) * 1000, r.stats.syncPpm10Avg / 10.0);
    return 0;
}
