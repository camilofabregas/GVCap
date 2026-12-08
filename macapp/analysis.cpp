#include "analysis.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

// ---- collection (capture thread) -----------------------------------------------------------------------
void LevelCollector::reset(double f, int ww, int hh) {
    fps = f; w = ww; h = hh;
    wins.clear(); thumbs.clear(); geo.clear(); screenCol.assign(ww, 0); screenRow.assign(hh, 0); screenN = 0; still.clear(); stillT = -1; stillScore = -1e9; frames = noColorFrames = audioFrames = audioSame = 0;
    memset(acc, 0, sizeof acc); memset(accAny, 0, sizeof accAny); accN = accAnyN = 0; bSum = cSum = 0; bcN = 0;
    cur = AnaWindow(); cur.t = 0;
    wins.reserve(4096);
}

static void pctOf(const uint32_t* hst, uint64_t n, float& p0, float& p9) {
    uint64_t c = 0, lo = n * 5 / 1000, hi = n - n * 5 / 1000; p0 = 0; p9 = 255; bool got0 = false;
    for (int i = 0; i < 256; i++) {
        c += hst[i];
        if (!got0 && c > lo) { p0 = (float)i; got0 = true; }
        if (c >= hi) { p9 = (float)i; break; }
    }
}

void LevelCollector::addFrame(const uint8_t* f, const uint32_t* hist, int b, int c) {
    // per-frame statistics from the sink's luma histogram (active picture, every other line)
    uint64_t n = 0; double sum = 0, sum2 = 0;
    for (int i = 0; i < 256; i++) { n += hist[i]; sum += (double)i * hist[i]; sum2 += (double)i * i * hist[i]; }
    if (!n) return;
    float p0, p9; pctOf(hist, n, p0, p9);
    const double mean = sum / n, sd = std::sqrt(std::max(0.0, sum2 / n - mean * mean));
    // colour: the decoder's colour killer sets U = V = 128 exactly when there is no colour burst (snow, no signal)
    double sat = 0; int sn = 0;
    for (int y = 16; y < h - 16; y += 16) {
        const uint8_t* r = f + (size_t)y * w * 2;
        for (int x = 32; x < w - 32; x += 16) { sat += abs(r[x * 2] - 128) + abs(r[x * 2 + 2] - 128); sn++; }
    }
    sat = sn ? sat / sn : 0;
    // solid: nearly the whole picture at one level (VCR blue screen with its on-screen text, grey screens)
    int mode = 0; for (int i = 1; i < 256; i++) if (hist[i] > hist[mode]) mode = i;
    uint64_t near = 0; for (int i = std::max(0, mode - 10); i <= std::min(255, mode + 10); i++) near += hist[i];
    const bool noColor = sat < 0.3, black = p9 < 40 && sd < 8, solid = !black && ((p9 - p0 < 20 && sd < 8) || (mode >= 45 && near * 100 >= n * 70));   // a dark scene also has most pixels at one level
    const bool content = !noColor && !solid && !black, contentAny = !solid && !black;
    frames++; if (noColor) noColorFrames++;
    cur.frames++; if (solid) cur.solid++; else if (black) cur.black++; if (noColor) cur.noColor++;
    if (content) { cur.content++; for (int i = 0; i < 256; i++) acc[i] += hist[i]; accN += n; }
    if (contentAny) { cur.contentAny++; for (int i = 0; i < 256; i++) accAny[i] += hist[i]; accAnyN += n; }
    bSum += b; cSum += c; bcN++;
    // the VCR's own screen (blue / grey) shows the black borders sharply: kept for tapes with no picture
    if (solid && frames % 4 == 0 && (int)screenCol.size() == w) {
        for (int y = 0; y < h; y += 2) { const uint8_t* r = f + (size_t)y * w * 2 + 1; for (int x = 0; x < w; x++) screenCol[x] += r[x * 2]; }
        for (int y = 0; y < h; y++) { const uint8_t* r = f + (size_t)y * w * 2 + 1; int s = 0; for (int x = 0; x < w; x += 2) s += r[x * 2]; screenRow[y] += (double)s / (w / 2); }
        screenN++;
    }
    // geometry (borders, noise lines): every 4th frame with picture; frames without colour only on B/W tapes
    if (contentAny && (!noColor || noColorFrames * 10 > frames * 6) && frames % 4 == 0) {
        addGeometry(f);
        const float score = (p9 - p0) - 0.5f * (float)std::fabs(mean - 110);   // a detailed, mid-bright frame shows borders best
        if (score > stillScore + 2 && frames % 60 == 0) {
            stillScore = score; stillT = (frames - 1) / fps; still.resize((size_t)SW * SH * 2);
            for (int sy = 0; sy < SH; sy++) {
                const uint8_t* r = f + (size_t)(sy * h / SH) * w * 2;
                uint8_t* d = &still[(size_t)sy * SW * 2];
                for (int sx = 0; sx < SW; sx += 2) { const uint8_t* s = r + (size_t)((sx * w / SW) & ~1) * 2; memcpy(d + sx * 2, s, 4); }
            }
        }
    }
    // thumbnail every 15 s
    const uint64_t every = (uint64_t)std::llround(fps * 15);
    if ((frames - 1) % every == 0) {
        AnaThumb t; t.t = (frames - 1) / fps; t.uyvy.resize((size_t)TW * TH * 2);
        for (int ty = 0; ty < TH; ty++) {
            const uint8_t* r = f + (size_t)(ty * h / TH) * w * 2;
            uint8_t* d = &t.uyvy[(size_t)ty * TW * 2];
            for (int tx = 0; tx < TW; tx += 2) {
                const uint8_t* s = r + (size_t)((tx * w / TW) & ~1) * 2;
                d[tx * 2] = s[0]; d[tx * 2 + 1] = s[1]; d[tx * 2 + 2] = s[2]; d[tx * 2 + 3] = s[3];
            }
        }
        thumbs.push_back(std::move(t));
    }
    if (cur.frames >= (int)std::llround(fps * 2)) closeWindow();
}

AnaGeoBucket& LevelCollector::bucket(size_t bi) {
    while (geo.size() <= bi) {
        AnaGeoBucket g; g.t = geo.size() * 60.0;
        g.cS.assign(w, 0); g.cQ.assign(w, 0); g.rS.assign(h, 0); g.rQ.assign(h, 0);
        g.colRatio.assign((size_t)2 * AnaGeoBucket::EC * AnaGeoBucket::NB, 0); g.rowNoise.assign((size_t)2 * AnaGeoBucket::ER * AnaGeoBucket::NB, 0);
        geo.push_back(std::move(g));
    }
    return geo[bi];
}

void LevelCollector::addGeometry(const uint8_t* f) {
    const size_t bi = (size_t)((frames - 1) / std::max(1.0, fps * 60));
    AnaGeoBucket& g = bucket(bi); g.n++;
    static thread_local std::vector<double> col, row, dif;
    col.assign(w, 0); row.assign(h, 0); dif.assign(h, 0);
    int ny = 0;
    for (int y = 0; y < h; y += 2, ny++) { const uint8_t* r = f + (size_t)y * w * 2 + 1; for (int x = 0; x < w; x++) col[x] += r[x * 2]; }
    for (int x = 0; x < w; x++) col[x] /= ny;
    const int x0 = w / 18, x1 = w - w / 18;
    for (int y = 0; y < h; y++) {
        const uint8_t* r = f + (size_t)y * w * 2 + 1; const uint8_t* up = y >= 2 ? r - (size_t)2 * w * 2 : nullptr;
        int s = 0, d = 0, n = 0, nd = 0;
        for (int x = 0; x < w; x += 2, n++) { s += r[x * 2]; if (up && x >= x0 && x < x1) { d += abs(r[x * 2] - up[x * 2]); nd++; } }
        row[y] = (double)s / n; dif[y] = nd ? (double)d / nd : 0;
    }
    addGeoStats(g, col.data(), row.data(), dif.data());
}

void LevelCollector::addGeoStats(AnaGeoBucket& g, const double* col, const double* row, const double* dif) {
    const int EC = AnaGeoBucket::EC, ER = AnaGeoBucket::ER, NB = AnaGeoBucket::NB;
    double blk = 40;
    for (int x = 0; x < w; x++) { g.cS[x] += col[x]; g.cQ[x] += col[x] * col[x]; blk = std::min(blk, col[x]); }
    for (int y = 0; y < h; y++) { g.rS[y] += row[y]; g.rQ[y] += row[y] * row[y]; }
    // columns at each edge against the column 4 px further in (only where that one shows picture)
    for (int side = 0; side < 2; side++)
        for (int i = 0; i < EC; i++) {
            const double v = side ? col[w - 1 - i] : col[i], ref = side ? col[w - 5 - i] : col[i + 4];
            if (ref - blk <= 30) continue;
            const int b = std::min(NB - 1, std::max(0, (int)((v - blk) / (ref - blk) * 40)));
            uint16_t& k = g.colRatio[((size_t)side * EC + i) * NB + b]; if (k < 65535) k++;
        }
    // lines at each edge: how unlike their same-field neighbour they are, against lines 10-30 from that edge
    double locT = 0, locB = 0;
    for (int i = 10; i < 30; i++) { locT += dif[i + 2]; locB += dif[h - 1 - i]; }
    locT /= 20; locB /= 20;
    for (int i = 0; i < ER; i++) {
        const double qT = dif[i + 2] / (locT + 1), qB = dif[h - 1 - i] / (locB + 1);
        uint16_t& a = g.rowNoise[((size_t)0 * ER + i) * NB + std::min(NB - 1, (int)(qT * 20))]; if (a < 65535) a++;
        uint16_t& b = g.rowNoise[((size_t)1 * ER + i) * NB + std::min(NB - 1, (int)(qB * 20))]; if (b < 65535) b++;
    }
}

void LevelCollector::addAudio(const int16_t* s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (s[2 * i] == s[2 * i + 1]) audioSame++;
    audioFrames += n;
}

void LevelCollector::closeWindow() {
    if (!cur.frames) return;
    const double b = bcN ? bSum / bcN : 0, g = (bcN ? cSum / bcN : 100) / 100.0;
    auto toS = [&](float y) { return (float)(16 + (y - 16 - b) / std::max(0.05, g)); };
    if (accN) {
        pctOf(acc, accN, cur.p0, cur.p9); cur.sB = toS(cur.p0); cur.sW = toS(cur.p9);
        cur.floorPct = (float)(100.0 * (acc[0] + acc[1]) / accN); cur.ceilPct = (float)(100.0 * (acc[254] + acc[255]) / accN);
    }
    if (accAnyN) {
        pctOf(accAny, accAnyN, cur.p0Any, cur.p9Any); cur.sBAny = toS(cur.p0Any); cur.sWAny = toS(cur.p9Any);
        cur.floorAny = (float)(100.0 * (accAny[0] + accAny[1]) / accAnyN); cur.ceilAny = (float)(100.0 * (accAny[254] + accAny[255]) / accAnyN);
    }
    wins.push_back(cur);
    const double next = cur.t + cur.frames / fps;
    cur = AnaWindow(); cur.t = next;
    memset(acc, 0, sizeof acc); memset(accAny, 0, sizeof accAny); accN = accAnyN = 0; bSum = cSum = 0; bcN = 0;
}

void LevelCollector::finish() { if (cur.frames >= (int)(fps / 2)) closeWindow(); }

// ---- evaluation ---------------------------------------------------------------------------------------
static float pct(std::vector<float> v, double q) {
    if (v.empty()) return 0;
    size_t k = (size_t)std::min<double>(v.size() - 1, std::max(0.0, q / 100.0 * (v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + k, v.end()); return v[k];
}
static double frac(const std::vector<float>& v, float th) {
    if (v.empty()) return 0; size_t n = 0; for (float x : v) if (x > th) n++; return (double)n / v.size();
}

struct Lv { std::vector<float> sB, sW, fl, ce; double t0 = 0, t1 = 0; };

// Levels model of the TW9910, measured on the GV-USB2: out = 16 + b + (c / 100) * (s - 16), where s is the
// signal independent of the settings, b the brightness register (signed) and c the contrast register.
// Targets: the darkest typical scenes (10th percentile of each window's 0.5 % darkest pixels) at 16, the
// brightest (97th percentile of each window's 0.5 % brightest) at most 230. Blacks that sit a little high are
// left alone; contrast is only lowered (never raised) so nothing is stretched that the tape does not have.
static AnaPart recommend(const Lv& L, int b, int c) {
    const double Tb = 16, Tw = 230, g = c / 100.0;
    AnaPart p{}; p.t0 = L.t0; p.t1 = L.t1; p.altB = p.altC = -1;
    double Bs = pct(L.sB, 10), Ws = pct(L.sW, 97);
    const bool blackClip = frac(L.fl, 0.5f) > 0.05;
    const bool whiteSig = frac(L.ce, 0.5f) > 0.02, whiteMinor = !whiteSig && frac(L.ce, 0.1f) > 0.02;
    auto out = [&](double s, double bb, double gg) { return 16 + bb + gg * (s - 16); };
    if ((whiteSig || whiteMinor) && out(Ws, b, g) >= 250) Ws += (262 - out(Ws, b, g)) / g;   // clipped: the real peak is higher
    if (blackClip) Bs -= 4 / g;
    const double Bout = out(Bs, b, g);
    const bool fixBlack = blackClip || Bout < 12 || Bout > 34;
    const double tb = fixBlack ? Tb : Bout;
    double g2 = g, b2 = tb - 16 - g2 * (Bs - 16);
    if ((out(Ws, b2, g2) > 235 && !whiteMinor) || whiteSig) {
        g2 = std::min(g, (Tw - tb) / std::max(1.0, Ws - Bs));
        b2 = tb - 16 - g2 * (Bs - 16);
    }
    if (whiteMinor) {
        double ga = std::min(g, (Tw - tb) / std::max(1.0, Ws - Bs)), ba = tb - 16 - ga * (Bs - 16);
        int aB = std::clamp((int)std::lround(ba) + 128, 0, 255), aC = std::clamp((int)std::lround(ga * 100 / 1.022), 0, 255);
        if (std::abs(aC - (int)std::lround(g2 * 100 / 1.022)) >= 3) { p.altB = aB; p.altC = aC; }
    }
    p.blackOut = (int)std::lround(std::clamp(Bout, 0.0, 255.0)); p.whiteOut = (int)std::lround(std::clamp(out(pct(L.sW, 97), b, g), 0.0, 255.0));
    p.blackClip = blackClip ? 2 : (frac(L.fl, 0.1f) > 0.02 ? 1 : 0);
    p.whiteClip = whiteSig ? 2 : whiteMinor ? 1 : 0;
    p.recB = std::clamp((int)std::lround(b2) + 128, 0, 255);
    p.recC = std::clamp((int)std::lround(g2 * 100 / 1.022), 0, 255);
    const int curB = b + 128, curC = (int)std::lround(c / 1.022);
    p.change = std::abs(p.recB - curB) > 2 || std::abs(p.recC - curC) > 2;
    if (!p.change) { p.recB = curB; p.recC = curC; }
    return p;
}

// Borders. Each edge is the "dead" part (columns or lines that never change and stay dark: the black bar the
// decoder or the VCR leaves) plus the transition next to it: columns clearly darker than the column 4 px further
// in, or lines with head-switching noise (bottom) or half-lines (top), much less like their same-field neighbour
// than the lines just inside. Both are medians over many frames, compared with the picture right next to the
// edge, so scene content (a dark corner, a lit wall, the camcorder's date) does not move the result.
static AnaCrop cropOf(const AnaGeoBucket& g, int w, int h) {
    const int EC = AnaGeoBucket::EC, ER = AnaGeoBucket::ER, NB = AnaGeoBucket::NB;
    AnaCrop k; if (g.n < 30) return k;
    auto msd = [&](const std::vector<double>& S, const std::vector<double>& Q, int i, double& m, double& sd) {
        m = S[i] / g.n; sd = std::sqrt(std::max(0.0, Q[i] / g.n - m * m));
    };
    std::vector<double> cs(w); double S = 0;
    for (int x = 0; x < w; x++) { double m; msd(g.cS, g.cQ, x, m, cs[x]); }
    { std::vector<double> v(cs.begin() + w / 4, cs.begin() + 3 * w / 4); std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      S = v[v.size() / 2]; if (S < 2) return k; }                   // a still picture: nothing tells border from picture
    // dead: dark, unchanging and at the level of the outermost line (a dark static object near the edge is not)
    auto dead = [&](const std::vector<double>& S, const std::vector<double>& Q, int n, bool rev, int lim, double maxSd) {
        int i = 0; double m, sd, m0 = -1;
        while (i < lim) {
            msd(S, Q, rev ? n - 1 - i : i, m, sd);
            if (m0 < 0) m0 = m;
            if (sd >= maxSd || m >= 50 || std::fabs(m - m0) > 6) break;
            i++;
        }
        return i;
    };
    // median bin of a histogram; -1 with too few samples
    auto med = [&](const uint16_t* hst) {
        int tot = 0; for (int b = 0; b < NB; b++) tot += hst[b];
        if (tot < 10) return -1;
        int c = 0; for (int b = 0; b < NB; b++) { c += hst[b]; if (c * 2 >= tot) return b; }
        return NB - 1;
    };
    auto cols = [&](int side) {
        int x = dead(g.cS, g.cQ, w, side == 1, w / 10, std::min(2.5, S / 4));   // a bar is much stiller than the picture
        for (int lim = x + 6; x < lim && x < EC; x++) {
            const int m = med(&g.colRatio[((size_t)side * EC + x) * NB]);
            if (m < 0 || m >= 36) break;                            // ratio >= 0.9: picture
        }
        return x;
    };
    auto rows = [&](int side) {
        int y = dead(g.rS, g.rQ, h, side == 1, h / 12, std::min(4.0, S / 2));
        // bottom: a line is noise if it is noisy (ratio > 1.3) in at least 15 % of the frames: head switching moves by
        // a line or two from frame to frame, and a line that flickers a third of the time is visible
        auto noisy = [&](int i) {
            const uint16_t* hst = &g.rowNoise[((size_t)side * ER + i) * NB]; int tot = 0, hi = 0;
            for (int b = 0; b < NB; b++) { tot += hst[b]; if (b > 26) hi += hst[b]; }
            if (side == 0) return tot >= 10 && hi * 2 > tot;      // top: half-lines are there in most frames
            return tot >= 10 && hi * 100 >= tot * 15;
        };
        while (y < 16 && (noisy(y) || noisy(y + 1) || noisy(y + 2))) y++;
        return y;
    };
    auto even = [](int v) { return (v + 1) & ~1; };                  // even: keeps 4:2:x chroma and the field order intact
    k.l = even(cols(0)); k.r = even(cols(1)); k.t = even(rows(0)); k.b = even(rows(1)); k.valid = true;
    return k;
}

static void addBucket(AnaGeoBucket& s, const AnaGeoBucket& g) {
    if (s.cS.empty()) { s = g; return; }
    s.n += g.n;
    for (size_t i = 0; i < s.cS.size(); i++) { s.cS[i] += g.cS[i]; s.cQ[i] += g.cQ[i]; }
    for (size_t i = 0; i < s.rS.size(); i++) { s.rS[i] += g.rS[i]; s.rQ[i] += g.rQ[i]; }
    for (size_t i = 0; i < s.colRatio.size(); i++) s.colRatio[i] = (uint16_t)std::min(65535, s.colRatio[i] + g.colRatio[i]);
    for (size_t i = 0; i < s.rowNoise.size(); i++) s.rowNoise[i] = (uint16_t)std::min(65535, s.rowNoise[i] + g.rowNoise[i]);
}

// The crop for a stretch: measured minute by minute and, per side, the 90th percentile of the minutes, so it
// covers the whole stretch when the head-switching band grows a little. Short recordings: all minutes together.
AnaCrop cropFor(const LevelCollector& lc, double t0, double t1) {
    std::vector<int> L, R, T, B; AnaGeoBucket all;
    for (const AnaGeoBucket& g : lc.geo) {
        if (std::min(t1, g.t + 60) - std::max(t0, g.t) < std::min(30.0, (t1 - t0) / 2)) continue;   // mostly inside the stretch
        addBucket(all, g);
        AnaCrop c = cropOf(g, lc.w, lc.h); if (!c.valid) continue;
        L.push_back(c.l); R.push_back(c.r); T.push_back(c.t); B.push_back(c.b);
    }
    if (L.size() < 3) return all.cS.empty() ? AnaCrop() : cropOf(all, lc.w, lc.h);
    auto p90 = [](std::vector<int> v) { std::sort(v.begin(), v.end()); return v[std::min(v.size() - 1, (size_t)std::floor(v.size() * 0.9))]; };
    AnaCrop k; k.l = p90(L); k.r = p90(R); k.t = p90(T); k.b = p90(B); k.valid = true;
    return k;
}

// Borders measured on the VCR's screen: lines darker than the screen colour, from each edge. Head-switching noise
// does not exist there (it comes from playing a tape), so the bottom only gets the black lines.
static AnaCrop screenCrop(const LevelCollector& lc) {
    AnaCrop k; if (lc.screenN < 10) return k;
    const int w = lc.w, h = lc.h;
    std::vector<double> c(w), r(h);
    for (int x = 0; x < w; x++) c[x] = lc.screenCol[x] / lc.screenN / (h / 2);
    for (int y = 0; y < h; y++) r[y] = lc.screenRow[y] / lc.screenN;
    std::vector<double> mid(c.begin() + w / 4, c.begin() + 3 * w / 4); std::nth_element(mid.begin(), mid.begin() + mid.size() / 2, mid.end());
    const double M = mid[mid.size() / 2], blk = std::min(*std::min_element(c.begin(), c.end()), *std::min_element(r.begin(), r.end()));
    if (M - blk < 20) {                                             // no darker edge at all (or a black screen: cannot tell)
        if (M > 45) { k.valid = true; k.fromScreen = true; }
        return k;
    }
    auto border = [&](double v) { return v - blk < 0.8 * (M - blk); };
    auto scan = [&](int lim, const std::function<bool(int)>& b) { int i = 0; while (i < lim && b(i)) i++; return i; };
    auto even = [](int v) { return (v + 1) & ~1; };
    k.l = even(scan(w / 10, [&](int i) { return border(c[i]); }));
    k.r = even(scan(w / 10, [&](int i) { return border(c[w - 1 - i]); }));
    k.t = even(scan(h / 12, [&](int i) { return border(r[i]); }));
    k.b = even(scan(h / 12, [&](int i) { return border(r[h - 1 - i]); }));
    k.valid = true; k.fromScreen = true;
    return k;
}

AnaResult analyzeCapture(const LevelCollector& lc, std::vector<AnaEvent> events, int curB, int curC) {
    AnaResult r;
    r.bw = lc.frames > 0 && lc.noColorFrames > lc.frames * 6 / 10;
    r.mono = lc.audioFrames > 48000 && lc.audioSame > lc.audioFrames * 99 / 100;
    r.crop = cropFor(lc, 0, 1e18);
    if (!r.crop.valid) r.crop = screenCrop(lc);
    const auto& W = lc.wins;
    auto isContent = [&](const AnaWindow& w) { return (r.bw ? w.contentAny : w.content) * 2 >= w.frames && w.frames > 0; };

    // stretches without picture: runs of windows with no content (at least 6 s)
    std::vector<AnaStretch> blanks;
    for (size_t i = 0; i < W.size();) {
        if (isContent(W[i])) { i++; continue; }
        size_t j = i; int so = 0, bl = 0, nc = 0;
        while (j < W.size() && !isContent(W[j])) { so += W[j].solid; bl += W[j].black; nc += r.bw ? 0 : W[j].noColor; j++; }
        double t0 = W[i].t, t1 = j < W.size() ? W[j].t : W[j - 1].t + 2;
        const bool atStart = i == 0, atEnd = j == W.size();
        if (t1 - t0 >= 6 || ((atStart || atEnd) && !(atStart && atEnd))) {
            int kind = nc >= so && nc >= bl ? 1 : so >= bl ? 2 : 3;
            if ((atStart || atEnd) && !(atStart && atEnd)) r.edgeBlank = true;   // before Play / after the tape: normal
            else blanks.push_back({ t0, t1, kind, 0, 0, 0 });
        }
        i = j;
    }
    { size_t a = 0, b = W.size(); while (a < b && !isContent(W[a])) a++; while (b > a && !isContent(W[b - 1])) b--;
      if (a < b) { r.picStart = W[a].t; r.picEnd = b < W.size() ? W[b].t : W[b - 1].t + W[b - 1].frames / lc.fps; } }
    // trouble spots from the timeline events, clustered (gap up to 20 s)
    std::sort(events.begin(), events.end(), [](const AnaEvent& a, const AnaEvent& b) { return a.t < b.t; });
    std::vector<AnaStretch> trouble;
    for (const AnaEvent& ev : events) {
        if (trouble.empty() || ev.t - trouble.back().t1 > 20) trouble.push_back({ ev.t, ev.t, 0, 0, 0, 0 });
        AnaStretch& s = trouble.back(); s.t1 = std::max(s.t1, ev.t);
        if (ev.kind == 0) s.damaged += ev.n; else if (ev.kind == 1) s.inserted += ev.n; else if (ev.kind == 2) s.realigns++;
    }
    // a lone damaged frame or two is not worth listing
    trouble.erase(std::remove_if(trouble.begin(), trouble.end(), [](const AnaStretch& s) { return s.inserted == 0 && s.realigns == 0 && s.damaged < 3; }), trouble.end());
    for (AnaStretch& s : trouble) {
        s.t1 = std::max(s.t1, s.t0 + 1);
        for (AnaStretch& b : blanks)
            if (b.t0 < s.t1 + 5 && b.t1 > s.t0 - 5) { if (b.kind == 1) s.kind = 1; s.t0 = std::min(s.t0, b.t0); s.t1 = std::max(s.t1, b.t1); b.t1 = -1; }
    }
    for (const AnaStretch& b : blanks) if (b.t1 >= 0) trouble.push_back(b);
    std::sort(trouble.begin(), trouble.end(), [](const AnaStretch& a, const AnaStretch& b) { return a.t0 < b.t0; });
    r.stretches = trouble;

    // levels: content windows, split into parts where the tape's levels change notably
    std::vector<size_t> idx;
    for (size_t i = 0; i < W.size(); i++) if (isContent(W[i])) idx.push_back(i);
    if (idx.empty()) return r;
    auto lv = [&](size_t a, size_t bnd) {
        Lv L; L.t0 = W[idx[a]].t; L.t1 = bnd < idx.size() ? W[idx[bnd]].t : W[idx[bnd - 1]].t + 2;
        for (size_t k = a; k < bnd; k++) {
            const AnaWindow& w = W[idx[k]];
            L.sB.push_back(r.bw ? w.sBAny : w.sB); L.sW.push_back(r.bw ? w.sWAny : w.sW);
            L.fl.push_back(r.bw ? w.floorAny : w.floorPct); L.ce.push_back(r.bw ? w.ceilAny : w.ceilPct);
        }
        return L;
    };
    std::vector<double> bounds;                                          // likely recording changes
    for (const AnaStretch& s : trouble) bounds.push_back((s.t0 + s.t1) / 2);
    auto cost = [&](size_t a, size_t bnd) {
        Lv L = lv(a, bnd); float mB = pct(L.sB, 50), mW = pct(L.sW, 50); double c = 0;
        for (size_t k = 0; k < L.sB.size(); k++) c += std::fabs(L.sB[k] - mB) + std::fabs(L.sW[k] - mW);
        return c;
    };
    const size_t minWin = (size_t)std::llround(300.0 / 2);              // parts of at least 5 minutes
    std::vector<std::pair<size_t, size_t>> parts;
    std::function<void(size_t, size_t, int)> split = [&](size_t a, size_t bnd, int depth) {
        if (depth < 2 && bnd - a >= 2 * minWin) {
            std::vector<size_t> cand;
            for (double t : bounds) {
                size_t k = a; while (k < bnd && W[idx[k]].t < t) k++;
                if (k >= a + minWin && k + minWin <= bnd) cand.push_back(k);
            }
            if (cand.empty()) for (size_t k = a + minWin; k + minWin <= bnd; k += 5) cand.push_back(k);
            double best = 1e300; size_t bk = 0;
            for (size_t k : cand) { double c = cost(a, k) + cost(k, bnd); if (c < best) { best = c; bk = k; } }
            if (bk) {
                AnaPart p1 = recommend(lv(a, bk), curB, curC), p2 = recommend(lv(bk, bnd), curB, curC);
                if (std::abs(p1.recB - p2.recB) >= 10 || std::abs(p1.recC - p2.recC) >= 8) { split(a, bk, depth + 1); split(bk, bnd, depth + 1); return; }
            }
        }
        parts.push_back({ a, bnd });
    };
    split(0, idx.size(), 0);
    // neighbours that ended up with nearly the same recommendation are one part
    for (bool merged = true; merged && parts.size() > 1;) {
        merged = false;
        for (size_t i = 0; i + 1 < parts.size(); i++) {
            AnaPart p1 = recommend(lv(parts[i].first, parts[i].second), curB, curC), p2 = recommend(lv(parts[i + 1].first, parts[i + 1].second), curB, curC);
            if (std::abs(p1.recB - p2.recB) < 10 && std::abs(p1.recC - p2.recC) < 8) {
                parts[i].second = parts[i + 1].second; parts.erase(parts.begin() + i + 1); merged = true; break;
            }
        }
    }
    for (auto& pr : parts) r.parts.push_back(recommend(lv(pr.first, pr.second), curB, curC));
    if (!r.parts.empty()) { r.parts.front().t0 = 0; r.parts.back().t1 = W.back().t + W.back().frames / lc.fps; }
    for (size_t i = 1; i < r.parts.size(); i++) r.parts[i - 1].t1 = r.parts[i].t0;
    for (AnaPart& p : r.parts) { p.crop = r.parts.size() > 1 ? cropFor(lc, p.t0, p.t1) : r.crop; if (!p.crop.valid) p.crop = r.crop; }
    return r;
}
