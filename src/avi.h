// OpenDML (AVI 2.0) writer. Portable, single-threaded; all I/O goes through AviIo.
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

struct AviIo {
    virtual void append(const void* data, size_t size) = 0;               // sequential write
    virtual void patch(uint64_t offset, const void* data, size_t size) = 0; // rewrite earlier bytes
    virtual ~AviIo() {}
};

struct AviParams {
    std::vector<uint8_t> videoFormat;   // BITMAPINFOHEADER (+ codec extra data)
    uint32_t fccHandler = 0;
    uint32_t rate = 25, scale = 1;      // fps = rate/scale
    uint32_t width = 0, height = 0;
    bool     hasAudio = false;          // PCM only
    uint16_t aChannels = 2, aBits = 16;
    uint32_t aRate = 48000;
    uint64_t segmentLimit = 1000ull << 20; // bytes per RIFF segment (must stay < 2 GiB)
    // OpenDML 'vprp' video properties (aspect ratio, TV standard, interlacing). aspectX = 0: not written.
    uint32_t aspectX = 0, aspectY = 0, tvStandard = 0 /*1 PAL, 2 NTSC*/, fieldsPerFrame = 1;
};

class AviWriter {
public:
    void open(AviIo* io, const AviParams& p);
    void writeVideo(const void* data, uint32_t size, bool keyframe); // size 0 = null (drop) frame
    void writeAudio(const void* data, uint32_t bytes);
    void close();
    uint64_t videoFrames() const { return st_[0].total; }
    uint64_t audioSamples() const { return st_[1].total; }
    uint64_t size() const { return pos_; }

private:
    struct Ent { uint32_t off, size; };
    struct Sup { uint64_t off; uint32_t size, dur; };
    struct Idx1 { uint32_t ckid, flags, off, size; };
    struct Stream {
        uint32_t ckid = 0, ixid = 0;
        std::vector<Ent> ix; uint32_t ixDur = 0;
        std::vector<Sup> super;
        uint64_t total = 0, bytes = 0; uint32_t maxChunk = 0;
    };
    enum { HEADER_SIZE = 128 * 1024, SUPER_N = 2048, IX_MAX = 16000 };

    void put(const void* d, size_t n);
    void put32(uint32_t v);
    void writeChunk(int s, const void* data, uint32_t size, bool key, uint32_t dur);
    void ensureRoom(uint32_t size);
    void flushIx(int s);
    void closeSegment();
    void buildHeader(std::vector<uint8_t>& out);

    AviIo* io_ = nullptr;
    AviParams p_;
    Stream st_[2];
    std::vector<Idx1> idx1_;
    uint64_t pos_ = 0, riffStart_ = 0, base_ = 0;
    uint32_t riff0Size_ = 0, movi0Size_ = 0, framesFirstRiff_ = 0;
    int seg_ = 0;
    bool open_ = false;
};
