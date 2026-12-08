#include "recorder.h"
#include "resample.h"
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

struct Item {
    enum Type { Frame, Null, Audio, Quit } type = Null;
    int buf = -1;
    std::vector<uint8_t> audio;
};
struct ABlock { RefTime ts, arrStart; std::vector<uint8_t> data; };

struct Recorder::Impl {
    // frame pool + ordered work queue
    std::vector<std::vector<uint8_t>> pool;
    std::vector<int> freeBufs;
    std::deque<Item> q;
    std::mutex mx;
    std::condition_variable cv;
    std::thread th;

    // video timeline (video capture thread only)
    bool vStarted = false;
    double expected = 0;
    bool pending = false; int pendingBuf = -1; RefTime pendingT = 0; int pendingN = 0;
    uint32_t frameNo = 0;

    // A/V start alignment
    std::mutex amx;                       // protects hist + the fields below
    std::deque<ABlock> hist; uint64_t histBytes = 0;
    bool haveV0 = false; RefTime v0Ts = kNoTime, v0Arr = 0;
    bool aStarted = false;
    // video position seen by the audio thread (for the sync controller)
    std::atomic<uint64_t> timelineFrames{0};
    std::atomic<int64_t> lastFrameArr{0};
    // audio sync controller (audio thread only, under amx)
    Resampler rs; bool rsOn = false;
    uint64_t aOut = 0; double tRec = 0, e0Sum = 0, es = 0, ratioSum = 0; int e0N = 0; bool e0Done = false; uint64_t ratioN = 0;
    double ratio = 1.0;
    std::mutex emx; std::vector<RecEvent> ev;
    void event(RecEvent::Type t, uint64_t f, int n) { std::lock_guard<std::mutex> lk(emx); if (ev.size() < 2000) ev.push_back({ t, f, n }); }
    std::mutex vcb;                       // held while a video callback runs (lets stop() wait for it)
};

Recorder::Recorder() : d_(new Impl) {}
std::vector<RecEvent> Recorder::events() { std::lock_guard<std::mutex> lk(d_->emx); return d_->ev; }
Recorder::~Recorder() { stop(); delete d_; }

void Recorder::logf(const char* fmt, ...) {
    if (!log) return;
    char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    log(b);
}

bool Recorder::start(const RecConfig& cfg, IFrameEncoder* enc, std::string& err) {
    if (state_ != 0) { err = "already recording"; return false; }
    state_ = 1;
    {
        std::lock_guard<std::mutex> w(d_->vcb);
        std::lock_guard<std::mutex> lk(d_->amx);  // onAudio reads cfg_ under this lock
        cfg_ = cfg; d_->haveV0 = false; d_->aStarted = false;
        d_->rsOn = cfg.resampleAudio && cfg.avi.hasAudio && cfg.avi.aBits == 16;
        d_->rs.reset(cfg.avi.aChannels ? cfg.avi.aChannels : 2);
        d_->aOut = 0; d_->tRec = 0; d_->e0Sum = 0; d_->e0N = 0; d_->e0Done = false; d_->es = 0; d_->ratio = 1.0; d_->ratioSum = 0; d_->ratioN = 0;
        d_->timelineFrames = 0; d_->lastFrameArr = 0;
        { std::lock_guard<std::mutex> e(d_->emx); d_->ev.clear(); }
    }
    enc_ = enc; failed_ = false; failReason_ = "";
    if (!file_.open(cfg.path, cfg.diskQueueBytes)) { err = "cannot create output file"; state_ = 0; return false; }
    avi_.open(&file_, cfg.avi);

    stats.frames = 0; stats.inserted = 0; stats.dropped = 0; stats.lateFrames = 0; stats.tsResyncs = 0; stats.audioSamples = 0;
    stats.fileBytes = 0; stats.rawBytes = 0; stats.encBytes = 0; stats.queueDepth = 0; stats.queuePeak = 0;
    stats.encMicros = 0; stats.encMicrosMax = 0; stats.syncPpm10 = 0; stats.syncErrUs = 0; stats.syncPpm10Avg = 0; stats.startOffsetTs = 0; stats.startOffsetArr = 0;

    d_->pool.assign(cfg.poolFrames, std::vector<uint8_t>());
    d_->freeBufs.clear();
    for (int i = 0; i < cfg.poolFrames; i++) { d_->pool[i].resize(cfg.frameBytes); d_->freeBufs.push_back(i); }
    d_->q.clear();
    d_->vStarted = false; d_->pending = false; d_->frameNo = 0;
    d_->th = std::thread(&Recorder::encoderThread, this);
    state_ = 2;
    return true;
}

void Recorder::stop() {
    if (state_ != 2) return;
    state_ = 1;                                   // capture callbacks stop feeding
    { std::lock_guard<std::mutex> w(d_->vcb); }   // wait for a video callback in flight
    {
        std::lock_guard<std::mutex> lk(d_->mx);
        if (d_->pending) {                        // flush the frame held for gap confirmation
            d_->event(RecEvent::Inserted, d_->timelineFrames, d_->pendingN);
            for (int i = 0; i < d_->pendingN; i++) { Item n; n.type = Item::Null; d_->q.push_back(std::move(n)); stats.inserted++; }
            Item it; it.type = d_->pendingBuf >= 0 ? Item::Frame : Item::Null; it.buf = d_->pendingBuf;
            d_->q.push_back(std::move(it));
            d_->pending = false;
        }
        Item quit; quit.type = Item::Quit; d_->q.push_back(std::move(quit));
    }
    d_->cv.notify_all();
    if (d_->th.joinable()) d_->th.join();
    avi_.close();
    if (!file_.close() && !failed_) { failed_ = true; failReason_ = "disk write error"; }
    stats.fileBytes = avi_.size();
    d_->pool.clear(); d_->pool.shrink_to_fit();
    logf("stop: frames=%llu inserted=%llu dropped=%llu late=%llu audioSamples=%llu bytes=%llu diskQueuePeak=%lluMB",
         (unsigned long long)stats.frames, (unsigned long long)stats.inserted, (unsigned long long)stats.dropped,
         (unsigned long long)stats.lateFrames, (unsigned long long)stats.audioSamples,
         (unsigned long long)stats.fileBytes, (unsigned long long)(file_.peakQueued() >> 20));
    state_ = 0;
}

void Recorder::encoderThread() {
    using clk = std::chrono::steady_clock;
    double avg = 0;
    for (;;) {
        Item it;
        {
            std::unique_lock<std::mutex> lk(d_->mx);
            d_->cv.wait(lk, [&] { return !d_->q.empty(); });
            it = std::move(d_->q.front()); d_->q.pop_front();
            stats.queueDepth = (int)d_->q.size();
        }
        if (it.type == Item::Quit) break;
        bool bad = failed_;
        if (it.type == Item::Audio) {
            if (!bad) { avi_.writeAudio(it.audio.data(), (uint32_t)it.audio.size()); stats.audioSamples = avi_.audioSamples(); }
        } else if (it.type == Item::Null) {
            if (!bad) avi_.writeVideo(nullptr, 0, false);
        } else {
            if (!bad) {
                const uint8_t* out = nullptr; uint32_t n = 0; bool key = true;
                auto t0 = clk::now();
                bool ok = enc_->encode(d_->pool[it.buf].data(), cfg_.frameBytes, d_->frameNo++, &out, &n, &key);
                int us = (int)std::chrono::duration_cast<std::chrono::microseconds>(clk::now() - t0).count();
                avg = avg == 0 ? us : avg * 0.95 + us * 0.05;
                stats.encMicros = (int)avg;
                if (us > stats.encMicrosMax) stats.encMicrosMax = us;
                if (!ok) { failed_ = true; failReason_ = "the codec failed to compress a frame"; }
                else { avi_.writeVideo(out, n, key); stats.rawBytes += cfg_.frameBytes; stats.encBytes += n; }
            }
            std::lock_guard<std::mutex> lk(d_->mx);
            d_->freeBufs.push_back(it.buf);
        }
        stats.frames = avi_.videoFrames();
        stats.fileBytes = avi_.size();
        if (file_.failed() && !failed_) { failed_ = true; failReason_ = "disk write error (disk full?)"; }
    }
}

// ---- video -----------------------------------------------------------------
// Rule: every frame the device delivers is written, in order, exactly once. Nothing is ever
// discarded to "fix" timing. A null frame is added only when the device itself skipped a frame
// (gap of about one frame period between consecutive timestamps), and a gap is confirmed with the
// following frame first, so a frame that was merely delivered late does not count as a lost one.
void Recorder::onVideo(const uint8_t* data, uint32_t len, RefTime ts, RefTime arrival) {
    if (state_ != 2) return;
    Impl& d = *d_;
    std::lock_guard<std::mutex> cbLock(d.vcb);
    if (state_ != 2) return;
    const double dur = (double)cfg_.frameDur;
    const RefTime t = ts != kNoTime ? ts : arrival;

    if (!d.vStarted) {
        d.vStarted = true; d.expected = (double)t;
        std::lock_guard<std::mutex> lk(d.amx);
        d.v0Ts = ts; d.v0Arr = arrival - cfg_.frameDur; d.haveV0 = true;
    }

    d.lastFrameArr = arrival;
    std::unique_lock<std::mutex> lk(d.mx);
    auto takeBuf = [&]() -> int {
        if (d.freeBufs.empty() || len > cfg_.frameBytes) return -1;
        int b = d.freeBufs.back(); d.freeBufs.pop_back();
        return b;
    };
    auto push = [&](int buf) {
        Item it;
        if (buf >= 0) { it.type = Item::Frame; it.buf = buf; } else { it.type = Item::Null; stats.dropped++; d.event(RecEvent::Dropped, d.timelineFrames, 1); }
        d.q.push_back(std::move(it));
        d.timelineFrames++;
    };
    auto advance = [&](RefTime ft) {
        double resid = (double)ft - d.expected;
        if (resid > dur) resid = dur;
        if (resid < -dur) resid = -dur;
        d.expected += dur + resid * 0.05;         // follow slow clock drift, ignore jitter
    };

    if (d.pending) {
        bool wasOnlyLate = (double)(t - d.pendingT) < dur * 0.5;
        if (wasOnlyLate) { stats.lateFrames++; d.event(RecEvent::Late, d.timelineFrames, 1); }
        else {
            d.event(RecEvent::Inserted, d.timelineFrames, d.pendingN);
            for (int i = 0; i < d.pendingN; i++) { Item n; n.type = Item::Null; d.q.push_back(std::move(n)); }
            d.timelineFrames += d.pendingN;
            stats.inserted += d.pendingN;
            d.expected += dur * d.pendingN;
        }
        push(d.pendingBuf);
        advance(d.pendingT);
        d.pending = false;
    }

    int buf = takeBuf();
    if (buf >= 0) {
        lk.unlock();
        memcpy(d.pool[buf].data(), data, len);
        if (len < cfg_.frameBytes) memset(d.pool[buf].data() + len, 0, cfg_.frameBytes - len);
        lk.lock();
    }

    double err = (double)t - d.expected;
    if (err > dur * 100 || err < -dur * 2) {       // timestamp discontinuity, not a lost frame: re-anchor
        stats.tsResyncs++; d.event(RecEvent::TsResync, d.timelineFrames, 0); d.expected = (double)t; err = 0;
    }
    if (cfg_.insertNullFrames && err > dur * 0.9) {
        int n = (int)std::floor(err / dur + 0.5);
        if (n > 1500) n = 1500;
        d.pending = true; d.pendingBuf = buf; d.pendingT = t; d.pendingN = n;
        lk.unlock();
        d.cv.notify_one();
        return;
    }
    push(buf);
    advance(t);
    int depth = (int)d.q.size();
    stats.queueDepth = depth;
    if (depth > stats.queuePeak) stats.queuePeak = depth;
    lk.unlock();
    d.cv.notify_one();
}

// ---- audio sync ------------------------------------------------------------
// The VCR sets the video frame rate; the capture device's own crystal sets the audio rate. They differ
// by a few ppm, which over a 2-3 hour tape adds up to several frames. Video is the master and is never
// touched; the audio is resampled by that same few-ppm ratio so both streams end together.
// Called under amx with the blocks about to be queued; rewrites them in place.
void Recorder::syncAudio(std::vector<Item>& blocks, RefTime arrival) {
    Impl& d = *d_;
    const uint32_t ch = cfg_.avi.aChannels, ba = ch * cfg_.avi.aBits / 8;
    const double rate = cfg_.avi.aRate;
    uint64_t inFrames = 0;
    for (Item& it : blocks) {
        size_t n = it.audio.size() / ba; inFrames += n;
        if (d.rsOn) {
            std::vector<int16_t> o; o.reserve((n + 64) * ch);
            d.rs.process((const int16_t*)it.audio.data(), n, 1.0 / d.ratio, o);
            it.audio.assign((const uint8_t*)o.data(), (const uint8_t*)o.data() + o.size() * 2);
            d.aOut += o.size() / ch;
        } else d.aOut += n;
    }
    // error = audio written so far minus video position at this instant
    const double dur = (double)cfg_.frameDur;
    double part = ((double)arrival - (double)d.lastFrameArr.load()) / dur;
    part = part < 0 ? 0 : part > 1.5 ? 1.5 : part;
    double vpos = ((double)d.timelineFrames.load() + part) * dur / 1e7;
    double e = (double)d.aOut / rate - vpos;
    double dt = (double)inFrames / rate;
    d.tRec += dt;
    if (!d.e0Done) {                               // first 5 s: learn the fixed latency offset, no correction
        d.e0Sum += e; d.e0N++;
        if (d.tRec >= 5.0) { d.e0Done = true; d.es = 0; }
        else return;
    }
    double x = e - d.e0Sum / d.e0N;
    // Safety net: if audio and video are more than 200 ms apart (the video timeline jumped, e.g. on a badly
    // damaged stretch of tape), a few ppm cannot catch up. Re-align at once by adding silence or removing
    // audio, and log it, so lip sync holds for the rest of the tape.
    if (std::fabs(x) > 0.2 && !blocks.empty()) {
        int64_t k = (int64_t)std::llround(-x * rate);   // > 0: audio is short -> add silence; < 0: remove audio
        std::vector<uint8_t>& last = blocks.back().audio;
        if (k > 0) last.insert(last.end(), (size_t)k * ba, 0);
        else {
            uint64_t can = last.size() / ba, cut = (uint64_t)(-k) < can ? (uint64_t)(-k) : can;
            last.resize((size_t)(can - cut) * ba); k = -(int64_t)cut;
        }
        d.aOut += k;
        d.event(RecEvent::AudioResync, d.timelineFrames, (int)std::llround(k * 1000.0 / rate));
        d.es = 0;
        return;
    }
    double a = dt / 10.0; if (a > 1) a = 1;        // 10 s smoothing
    d.es += (x - d.es) * a;
    stats.syncErrUs = (int)(d.es * 1e6);
    if (d.rsOn) {
        double c = d.es / 60.0;                    // 1 ms of error -> 16.7 ppm of correction
        c = c > 0.001 ? 0.001 : c < -0.001 ? -0.001 : c;
        d.ratio = 1.0 - c;
        d.ratioSum += (d.ratio - 1.0) * dt; d.ratioN++;
        stats.syncPpm10 = (int)std::lround((d.ratio - 1.0) * 1e7);
        stats.syncPpm10Avg = (int)std::lround(d.ratioSum / d.tRec * 1e7);
    }
}

// ---- audio -----------------------------------------------------------------
// Audio is written exactly as delivered (no resampling). The only processing is the alignment of the
// first sample with the first video frame, using the last ~2 s of audio kept while previewing.
void Recorder::onAudio(const uint8_t* data, uint32_t len, RefTime ts, RefTime arrival) {
    Impl& d = *d_;
    const uint32_t ba = cfg_.avi.aChannels * cfg_.avi.aBits / 8;
    const uint32_t rate = cfg_.avi.aRate ? cfg_.avi.aRate : 48000;
    std::vector<Item> out;
    {
        std::lock_guard<std::mutex> lk(d.amx);
        bool rec = state_ == 2 && cfg_.avi.hasAudio;
        if (rec && d.aStarted) {
            Item it; it.type = Item::Audio; it.audio.assign(data, data + len); out.push_back(std::move(it));
            syncAudio(out, arrival);
        } else {
            RefTime blockDur = ba ? (RefTime)((uint64_t)(len / ba) * 10000000ull / rate) : 0;
            d.hist.push_back({ ts, arrival - blockDur, std::vector<uint8_t>(data, data + len) });
            d.histBytes += len;
            while (d.hist.size() > 1 && d.histBytes > (uint64_t)rate * ba * 2) { d.histBytes -= d.hist.front().data.size(); d.hist.pop_front(); }
            if (rec && d.haveV0) {
                d.aStarted = true;
                bool first = true;
                for (ABlock& b : d.hist) {
                    bool useTs = cfg_.alignByTimestamps && b.ts != kNoTime && d.v0Ts != kNoTime;
                    RefTime bStart = useTs ? b.ts : b.arrStart;
                    RefTime v0 = useTs ? d.v0Ts : d.v0Arr;
                    int64_t n = (int64_t)(b.data.size() / ba);
                    int64_t skip = first ? (int64_t)std::llround((double)(v0 - bStart) * rate / 1e7) : 0;
                    if (first && skip >= n) continue;          // block ends before the first video frame
                    Item it; it.type = Item::Audio;
                    if (first) {
                        if (b.ts != kNoTime && d.v0Ts != kNoTime) stats.startOffsetTs = b.ts - d.v0Ts;
                        stats.startOffsetArr = b.arrStart - d.v0Arr;
                        if (skip < 0) {                         // audio starts late: pad with silence (max 1 s)
                            int64_t pad = -skip; if (pad > rate) pad = rate;
                            it.audio.assign((size_t)pad * ba, 0);
                            skip = 0;
                        }
                        first = false;
                    }
                    it.audio.insert(it.audio.end(), b.data.begin() + (size_t)skip * ba, b.data.end());
                    out.push_back(std::move(it));
                }
                d.hist.clear(); d.histBytes = 0;
                if (first) d.aStarted = false;                  // nothing usable yet, try again next block
                else syncAudio(out, arrival);
            }
        }
    }
    if (out.empty()) return;
    {
        std::lock_guard<std::mutex> lk(d.mx);
        for (Item& it : out) d.q.push_back(std::move(it));
    }
    d.cv.notify_one();
}
