// Recording pipeline: capture threads -> frame pool/queue -> encoder thread -> AVI -> async disk writer.
// Portable (no Windows dependencies) so it can be tested off-device.
#pragma once
#include "asyncfile.h"
#include "avi.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <vector>
#include <string>

struct Item;
typedef int64_t RefTime;                 // 100 ns units, like DirectShow REFERENCE_TIME
static const RefTime kNoTime = INT64_MIN;

struct IFrameEncoder {
    // Returns false on error. *out stays valid until the next call.
    virtual bool encode(const uint8_t* in, uint32_t inSize, uint32_t frameNo,
                        const uint8_t** out, uint32_t* outSize, bool* key) = 0;
    virtual ~IFrameEncoder() {}
};

struct RecConfig {
    PathStr path;
    AviParams avi;
    uint32_t frameBytes = 0;         // size of one uncompressed input frame
    RefTime  frameDur = 400000;      // 100 ns units
    int      poolFrames = 64;        // frames buffered between capture and encoder
    uint64_t diskQueueBytes = 256ull << 20;
    bool     insertNullFrames = true;   // keep A/V sync when the device really loses frames
    bool     alignByTimestamps = false; // start alignment: driver timestamps vs. arrival time
    bool     resampleAudio = true;      // follow the VCR/audio-clock drift by resampling audio (few ppm)
};

struct RecStats {
    std::atomic<uint64_t> frames{0};        // frames written to the file (real + null)
    std::atomic<uint64_t> inserted{0};      // null frames inserted for frames the device lost
    std::atomic<uint64_t> dropped{0};       // frames we lost ourselves (pool full) -> written as null
    std::atomic<uint64_t> lateFrames{0};    // frames that arrived late but were NOT lost
    std::atomic<uint64_t> tsResyncs{0};     // timestamp discontinuities (timeline re-anchored, nothing inserted)
    std::atomic<uint64_t> audioSamples{0};
    std::atomic<uint64_t> fileBytes{0};
    std::atomic<uint64_t> rawBytes{0}, encBytes{0};
    std::atomic<int>      queueDepth{0}, queuePeak{0};
    std::atomic<int>      encMicros{0};     // smoothed encode time per frame
    std::atomic<int>      encMicrosMax{0};
    std::atomic<int>      syncPpm10{0};     // current audio correction, ppm x10 (negative = audio is being shortened)
    std::atomic<int>      syncErrUs{0};     // smoothed A/V timing error the controller is acting on, microseconds
    std::atomic<int>      syncPpm10Avg{0};  // average correction over the capture = measured clock difference
    std::atomic<int64_t>  startOffsetTs{0}, startOffsetArr{0}; // audio-vs-video start offsets (diagnostics)
};

struct RecEvent { enum Type { Inserted, Dropped, Late, TsResync, AudioResync } type; uint64_t frame; int count; };   // AudioResync: count = ms (+ silence added, - audio removed)

class Recorder {
public:
    std::vector<RecEvent> events();          // timeline incidents of the current/last recording (max 2000)

    Recorder();
    ~Recorder();
    bool start(const RecConfig& cfg, IFrameEncoder* enc, std::string& err);
    void stop();
    bool recording() const { return state_ == 2; }
    bool failed() const { return failed_; }
    const char* failReason() const { return failReason_; }

    // Called from the capture threads. ts = driver timestamp (kNoTime if none), arrival = monotonic clock.
    void onVideo(const uint8_t* data, uint32_t len, RefTime ts, RefTime arrival);
    void onAudio(const uint8_t* data, uint32_t len, RefTime ts, RefTime arrival);

    RecStats stats;
    uint64_t diskQueued() const { return file_.queuedBytes(); }
    uint64_t diskQueueMax() const { return file_.maxQueue(); }
    std::function<void(const char*)> log;

private:
    struct Impl;
    Impl* d_;
    AsyncFile file_;
    AviWriter avi_;
    RecConfig cfg_;
    IFrameEncoder* enc_ = nullptr;
    std::atomic<int> state_{0};          // 0 idle, 1 starting/stopping, 2 recording
    std::atomic<bool> failed_{false};
    const char* failReason_ = "";
    void syncAudio(std::vector<struct Item>& blocks, RefTime arrival);
    void encoderThread();
    void logf(const char* fmt, ...);
};
