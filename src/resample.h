// Variable-ratio windowed-sinc resampler for 16-bit PCM (48 taps, Kaiser window).
// Used only to follow the few-ppm difference between the VCR's frame rate and the capture device's
// audio clock. While the ratio is exactly 1 the output is bit-identical to the input.
#pragma once
#include <cmath>
#include <cstdint>
#include <vector>

class Resampler {
public:
    void reset(int channels) {
        ch_ = channels; buf_.assign((size_t)(HALF - 1) * ch_, 0.0f); pos_ = HALF - 1;
        static bool init = false;
        if (!init) { buildTable(); init = true; }
    }
    // step = input frames consumed per output frame (1.0 = no change, >1 = fewer output samples)
    void process(const int16_t* in, size_t frames, double step, std::vector<int16_t>& out) {
        size_t old = buf_.size();
        buf_.resize(old + frames * ch_);
        for (size_t i = 0; i < frames * ch_; i++) buf_[old + i] = (float)in[i];
        const long long n = (long long)(buf_.size() / ch_);
        for (;;) {
            long long i = (long long)std::floor(pos_);
            if (i + HALF >= n) break;
            double ph = (pos_ - (double)i) * PHASES;
            int p0 = (int)ph; float w = (float)(ph - p0);
            const float* a = table()[p0]; const float* b = table()[p0 + 1];
            const float* s = &buf_[(size_t)(i - HALF + 1) * ch_];
            for (int c = 0; c < ch_; c++) {
                float acc = 0;
                for (int k = 0; k < TAPS; k++) acc += s[(size_t)k * ch_ + c] * (a[k] + (b[k] - a[k]) * w);
                long v = std::lround(acc);
                out.push_back((int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v));
            }
            pos_ += step;
        }
        long long d = (long long)std::floor(pos_) - HALF + 1;
        if (d > 0) {
            if (d > n) d = n;
            buf_.erase(buf_.begin(), buf_.begin() + (size_t)d * ch_);
            pos_ -= (double)d;
        }
    }
    void flush(double step, std::vector<int16_t>& out) {      // emit the tail still inside the filter
        std::vector<int16_t> z((size_t)HALF * ch_, 0);
        process(z.data(), HALF, step, out);
    }
private:
    enum { TAPS = 48, HALF = 24, PHASES = 1024 };
    typedef float Row[TAPS];
    static Row* table() { static Row t[PHASES + 2]; return t; }
    static double bessel0(double x) { double s = 1, t = 1; for (int k = 1; k < 40; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; } return s; }
    static void buildTable() {
        const double beta = 10.0, pi = 3.14159265358979323846;
        for (int p = 0; p <= PHASES + 1; p++) {
            double frac = (double)p / PHASES, sum = 0, h[TAPS];
            for (int k = 0; k < TAPS; k++) {
                double x = (double)(k - (HALF - 1)) - frac;
                double sinc = std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x);
                double r = x / HALF; double win = std::fabs(r) >= 1 ? 0 : bessel0(beta * std::sqrt(1 - r * r)) / bessel0(beta);
                h[k] = sinc * win; sum += h[k];
            }
            for (int k = 0; k < TAPS; k++) table()[p][k] = (float)(h[k] / sum);
        }
    }
    int ch_ = 2;
    std::vector<float> buf_;
    double pos_ = 0;
};
