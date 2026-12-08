// User-space driver for the I-O DATA GV-USB2 (USB 04bb:0532: Syntek STK1150 bridge + Techwell TW9910
// video decoder), built on libusb. No kernel extension is needed on macOS.
// The wire protocol follows Isaac Lozano's Linux driver (BSD/GPL dual licence); this is an independent
// implementation of that protocol.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

struct libusb_context; struct libusb_device_handle; struct libusb_transfer;

// ---- stream parser (no USB dependency, so it can be tested without the device) -----------------
// Video arrives as isochronous packets with a 4-byte header: a "status" packet (bit 7 of byte 0) marks
// the start of a field (bit 6 = first/top field), data packets carry a 6-bit sequence counter in byte 1
// and raw UYVY lines after the header.
class GvStreamParser {
public:
    // frame = interlaced UYVY, top field in the even rows. tsStart/tsEnd in 100 ns units.
    typedef std::function<void(const uint8_t* frame, uint32_t bytes, int64_t tsStart, int64_t tsEnd, bool damaged)> FrameFn;
    void reset(int width, int height, FrameFn fn);
    void packet(const uint8_t* p, int len, int64_t ts);
    std::atomic<uint64_t> frames{0}, damagedFrames{0}, counterGaps{0}, shortFields{0}, lostFieldMarks{0}, tinyPackets{0};
private:
    void fieldStart(bool top, int64_t ts);
    void beginFrame(int64_t ts);
    void submit(int64_t ts);
    void copy(const uint8_t* p, int len);
    FrameFn fn_;
    std::vector<uint8_t> buf_;
    int w_ = 720, h_ = 480, bufPos_ = 0, linePos_ = 0, field_ = 0, counter_ = 0;
    int fieldBytes_[2] = { 0, 0 }, norm_[2] = { 0, 0 };
    bool active_ = false, synced_ = false, damaged_ = false, haveCounter_ = false;
    int sinceStatus_ = 1000000, emptyRun_ = 0, curBytes_ = 0, prevBytes_ = 0; bool lastTop_ = false, phaseFlip_ = false; int wrongStreak_ = 0;
    // Field pacing by time (see packet()): last accepted field boundary and how often the ID disagreed.
    int64_t lastFieldTs_ = 0, anchorTs_ = 0, accepted_ = 0; bool haveFieldTs_ = false; int disagree_ = 0, noTop_ = 0, cleanRun_ = 0;
public:
    bool swapFields = false;       // exchange which field goes to the even rows
    std::atomic<uint64_t> statusFields{0}, gapFields{0}, inferredFields{0}, glitchFields{0}, flipRestarts{0};
    int lastFieldBytes[2] = { 0, 0 };
    std::atomic<uint64_t> autoFlips{0}; double orderA = 0, orderB = 0;
private:
    int64_t tsStart_ = 0;
};

struct GvConfig {
    bool pal = false;            // false = 525 lines / 59.94 (NTSC, PAL-M); true = 625 lines / 50
    bool svideo = true;          // false = composite
    int chipStd = 7;             // TW9910 SDT.STD: 0 NTSC(M), 1 PAL(B,D,G,H,I), 2 SECAM, 3 NTSC4.43, 4 PAL(M), 5 PAL(CN), 6 PAL60, 7 auto
    bool setup75 = false;        // CNTRL1.SET7: true = the input's black sits 7.5 IRE above blanking (NTSC-M, PAL-M)
    int brightness = INT32_MIN;  // TW9910 reg 0x10, -128..127. INT32_MIN = leave the chip default
    int contrast = -1;           // reg 0x11, 0..255
    int saturation = -1;         // regs 0x13/0x14, 0..255
    int hue = INT32_MIN;         // reg 0x15, -128..127
    int sharpness = -1;          // reg 0x12 low nibble, 0..15
};

struct GvSink {
    virtual void onVideo(const uint8_t* uyvy, uint32_t bytes, int64_t tsStart, int64_t tsEnd, bool damaged) = 0;
    virtual void onAudio(const uint8_t* pcm, uint32_t bytes, int64_t tsStart, int64_t tsEnd) = 0;  // 48 kHz s16le stereo
    virtual ~GvSink() {}
};

class GvUsb2 {
public:
    ~GvUsb2() { close(); }
    static bool present();                          // is a GV-USB2 on the bus? (enumeration only, nothing is opened)
    bool open(std::string& err, bool usbReset = false);   // find + claim the device (usbReset: reinicio USB antes)
    std::string describe();                         // USB descriptors, for diagnostics
    std::string productName;                        // what the device calls itself (USB product string), e.g. "GV-USB2"
    bool init(const GvConfig& cfg, std::string& err); // bridge + decoder set-up (no streaming yet)
    std::string decoderInfo();                      // chip id, lock status, picture registers
    bool setStandard(int chipStd, bool setup75);    // colour system + black pedestal, while streaming (same line count only)
    int  detectStandard(int timeoutMs);             // runs the chip's auto-detection; returns STDNOW 0..6, or -1
    int  currentStandard();                         // STDNOW as the chip reports it now (0..6), -1 if not valid
    bool start(GvSink* sink, bool audio, std::string& err);
    void stop();
    void close();
    int width() const { return 720; }
    int height() const { return cfg_.pal ? 576 : 480; }

    GvStreamParser parser;
    std::atomic<uint64_t> isoErrorsV{0}, isoErrorsA{0}, xferErrors{0}, clockResyncsV{0}, clockResyncsA{0}, videoBytes{0}, audioBytes{0};
    bool hasAudio = false;
    std::atomic<uint64_t> i2cRetries{0}, i2cFailures{0};

    // diagnostics (mode "dump"): what actually arrives on the wire
    bool diag = false;
    std::string dump();

    // raw register access (exposed for --probe / experiments)
    bool rd(uint16_t reg, uint8_t& v); bool wr(uint16_t reg, uint8_t v); bool mask(uint16_t reg, uint8_t m, uint8_t v);
    bool i2cRd(uint8_t reg, uint8_t& v); bool i2cWr(uint8_t reg, uint8_t v, bool verify = true); bool i2cWrRaw(uint8_t reg, uint8_t v); bool i2cMask(uint8_t reg, uint8_t m, uint8_t v);

private:
    struct IsoClock { double next = 0, per = 1250; bool valid = false; };
    struct Xfer { GvUsb2* self; bool video; };
    static void cbTrampoline(libusb_transfer* t);
    void onTransfer(libusb_transfer* t, bool video);
    bool submitAll(uint8_t ep, int packetSize, int packets, int count, bool video, std::string& err);
    bool i2cWait(uint8_t bit);
    void eventLoop();

    libusb_context* ctx_ = nullptr; libusb_device_handle* h_ = nullptr;
    GvConfig cfg_; GvSink* sink_ = nullptr;
    std::vector<libusb_transfer*> xfers_; std::vector<std::vector<uint8_t>> bufs_; std::vector<Xfer*> tags_;
    std::thread th_; std::atomic<bool> running_{false}, stopping_{false}; std::atomic<int> active_{0};
public:
    std::atomic<bool> lost{false};                  // the device disappeared from the bus (unplugged)
private:
    IsoClock ckV_, ckA_;
    int revision_ = 0; bool claimed0_ = false, claimed2_ = false, streaming_ = false;
    std::vector<uint8_t> abuf_;
    struct Diag {
        uint64_t vPackets = 0, vEmpty = 0, aPackets = 0, aEmpty = 0, vTransfers = 0, aTransfers = 0, statusBad = 0;
        struct Run { uint8_t b0; bool empty; uint32_t count; uint64_t bytes; }; std::vector<Run> runs;
        uint32_t byte2[256] = { 0 }, byte3[256] = { 0 };
        std::vector<std::vector<uint8_t>> edge; std::vector<int> edgeLen; std::vector<const char*> edgeWhat; uint8_t lastData[12] = { 0 }; int lastDataLen = 0; bool inGap = false;
        uint32_t vLen[3073] = { 0 }, aLen[257] = { 0 }, byte0[256] = { 0 };
        std::vector<std::vector<uint8_t>> samples; std::vector<int> sampleLen;
    } dg_;
    int vInterval_ = 1, aInterval_ = 1;
};
