#include "avi.h"
#include <cstring>

namespace {
inline uint32_t FCC(const char* s) {
    return (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8) | ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
}
struct Buf {
    std::vector<uint8_t>& v;
    explicit Buf(std::vector<uint8_t>& vv) : v(vv) {}
    void u8(uint8_t x) { v.push_back(x); }
    void u16(uint16_t x) { u8(x & 255); u8(x >> 8); }
    void u32(uint32_t x) { u16(x & 0xFFFF); u16(x >> 16); }
    void u64(uint64_t x) { u32((uint32_t)x); u32((uint32_t)(x >> 32)); }
    void fcc(const char* s) { u32(FCC(s)); }
    void bytes(const void* d, size_t n) { const uint8_t* p = (const uint8_t*)d; v.insert(v.end(), p, p + n); }
    size_t begin(const char* id) { fcc(id); u32(0); return v.size(); }
    size_t beginList(const char* type) { size_t s = begin("LIST"); fcc(type); return s; }
    void end(size_t start) {
        uint32_t n = (uint32_t)(v.size() - start);
        memcpy(&v[start - 4], &n, 4);
        if (n & 1) u8(0);
    }
};
}

void AviWriter::put(const void* d, size_t n) { io_->append(d, n); pos_ += n; }
void AviWriter::put32(uint32_t v) { put(&v, 4); }

void AviWriter::open(AviIo* io, const AviParams& p) {
    io_ = io; p_ = p;
    for (int i = 0; i < 2; i++) st_[i] = Stream();
    st_[0].ckid = FCC("00dc"); st_[0].ixid = FCC("ix00");
    st_[1].ckid = FCC("01wb"); st_[1].ixid = FCC("ix01");
    idx1_.clear();
    pos_ = 0; riffStart_ = 0; riff0Size_ = movi0Size_ = framesFirstRiff_ = 0; seg_ = 0;
    std::vector<uint8_t> h;
    buildHeader(h);
    put(h.data(), h.size());
    base_ = HEADER_SIZE - 4;      // position of the 'movi' fourcc
    open_ = true;
}

void AviWriter::buildHeader(std::vector<uint8_t>& out) {
    out.clear(); out.reserve(HEADER_SIZE);
    Buf b(out);
    const Stream& v = st_[0]; const Stream& a = st_[1];
    uint32_t blockAlign = p_.aChannels * p_.aBits / 8;
    uint64_t totalBytes = v.bytes + a.bytes;
    uint32_t maxBps = v.total ? (uint32_t)(totalBytes * p_.rate / p_.scale / v.total) : 0;

    b.fcc("RIFF"); b.u32(riff0Size_); b.fcc("AVI ");
    size_t hdrl = b.beginList("hdrl");
    size_t c = b.begin("avih");
    b.u32((uint32_t)(1000000ull * p_.scale / p_.rate));
    b.u32(maxBps); b.u32(0);
    b.u32(0x10 | 0x100 | 0x800);                 // HASINDEX | ISINTERLEAVED | TRUSTCKTYPE
    b.u32(framesFirstRiff_); b.u32(0);
    b.u32(p_.hasAudio ? 2 : 1);
    b.u32(v.maxChunk); b.u32(p_.width); b.u32(p_.height);
    for (int i = 0; i < 4; i++) b.u32(0);
    b.end(c);

    auto superIndex = [&](const Stream& s) {
        size_t ci = b.begin("indx");
        b.u16(4); b.u8(0); b.u8(0);              // wLongsPerEntry, subtype, AVI_INDEX_OF_INDEXES
        b.u32((uint32_t)s.super.size()); b.u32(s.ckid);
        b.u32(0); b.u32(0); b.u32(0);
        for (int i = 0; i < SUPER_N; i++) {
            if (i < (int)s.super.size()) { b.u64(s.super[i].off); b.u32(s.super[i].size); b.u32(s.super[i].dur); }
            else { b.u64(0); b.u32(0); b.u32(0); }
        }
        b.end(ci);
    };

    size_t strl = b.beginList("strl");
    c = b.begin("strh");
    b.fcc("vids"); b.u32(p_.fccHandler); b.u32(0); b.u16(0); b.u16(0); b.u32(0);
    b.u32(p_.scale); b.u32(p_.rate); b.u32(0); b.u32((uint32_t)v.total);
    b.u32(v.maxChunk); b.u32(0xFFFFFFFF); b.u32(0);
    b.u16(0); b.u16(0); b.u16((uint16_t)p_.width); b.u16((uint16_t)p_.height);
    b.end(c);
    c = b.begin("strf"); b.bytes(p_.videoFormat.data(), p_.videoFormat.size()); b.end(c);
    superIndex(v);
    if (p_.aspectX && p_.aspectY) {                 // OpenDML VideoPropHeader: players read the 4:3 frame aspect from here
        const bool pal = p_.tvStandard == 1, ntsc = p_.tvStandard == 2;
        const uint32_t nf = p_.fieldsPerFrame == 2 ? 2 : 1;
        c = b.begin("vprp");
        b.u32(pal ? 2 : ntsc ? 4 : 0);              // VideoFormatToken: PAL_CCIR_601 / NTSC_CCIR_601
        b.u32(p_.tvStandard);                        // VideoStandard
        b.u32(pal ? 50 : ntsc ? 60 : (p_.rate + p_.scale / 2) / p_.scale);   // vertical refresh (fields per second)
        b.u32(pal ? 864 : ntsc ? 858 : p_.width);   // total samples per line
        b.u32(pal ? 625 : ntsc ? 525 : p_.height);  // total lines
        b.u32((p_.aspectX << 16) | p_.aspectY);      // frame aspect ratio
        b.u32(p_.width); b.u32(p_.height);
        b.u32(nf);
        for (uint32_t i = 0; i < nf; i++) {          // VIDEO_FIELD_DESC
            uint32_t fh = p_.height / nf;
            b.u32(fh); b.u32(p_.width); b.u32(fh); b.u32(p_.width); b.u32(0); b.u32(0); b.u32(0);
            b.u32(nf == 2 ? (pal ? (i ? 336 : 23) : (i ? 285 : 22)) : 0);   // first active line of each field
        }
        b.end(c);
    }
    b.end(strl);

    if (p_.hasAudio) {
        strl = b.beginList("strl");
        c = b.begin("strh");
        b.fcc("auds"); b.u32(0); b.u32(0); b.u16(0); b.u16(0); b.u32(0);
        b.u32(blockAlign); b.u32(p_.aRate * blockAlign); b.u32(0); b.u32((uint32_t)a.total);
        b.u32(a.maxChunk); b.u32(0xFFFFFFFF); b.u32(blockAlign);
        b.u16(0); b.u16(0); b.u16(0); b.u16(0);
        b.end(c);
        c = b.begin("strf");
        b.u16(1); b.u16(p_.aChannels); b.u32(p_.aRate); b.u32(p_.aRate * blockAlign);
        b.u16((uint16_t)blockAlign); b.u16(p_.aBits);
        b.end(c);
        superIndex(a);
        b.end(strl);
    }

    size_t odml = b.beginList("odml");
    c = b.begin("dmlh"); b.u32((uint32_t)v.total); for (int i = 0; i < 61; i++) b.u32(0); b.end(c);
    b.end(odml);
    b.end(hdrl);

    // JUNK padding so that 'LIST <size> movi' ends exactly at HEADER_SIZE
    size_t junk = b.begin("JUNK");
    out.resize(HEADER_SIZE - 12, 0);
    b.end(junk);
    b.fcc("LIST"); b.u32(movi0Size_); b.fcc("movi");
}

void AviWriter::ensureRoom(uint32_t size) {
    uint64_t overhead = 64 + 8ull * (st_[0].ix.size() + st_[1].ix.size() + 2);
    if (seg_ == 0) overhead += 8 + 16ull * (idx1_.size() + 1);
    bool full = (pos_ - riffStart_) + size + 9 + overhead > p_.segmentLimit;
    if (seg_ == 0 && idx1_.size() >= 250000) full = true;
    bool hasData = pos_ > base_ + 4;
    if (!full || !hasData) return;
    closeSegment();
    seg_++;
    riffStart_ = pos_;
    uint32_t hdr[5] = { FCC("RIFF"), 0, FCC("AVIX"), FCC("LIST"), 0 };
    put(hdr, sizeof(hdr));
    base_ = pos_;
    put32(FCC("movi"));
}

void AviWriter::writeChunk(int s, const void* data, uint32_t size, bool key, uint32_t dur) {
    ensureRoom(size);
    Stream& st = st_[s];
    uint64_t hdrPos = pos_;
    uint32_t hdr[2] = { st.ckid, size };
    put(hdr, 8);
    if (size) put(data, size);
    if (size & 1) { uint8_t z = 0; put(&z, 1); }
    st.ix.push_back({ (uint32_t)(hdrPos + 8 - base_), size | (key ? 0u : 0x80000000u) });
    if (seg_ == 0) idx1_.push_back({ st.ckid, key ? 0x10u : 0u, (uint32_t)(hdrPos - base_), size });
    st.ixDur += dur; st.total += dur; st.bytes += size;
    if (size > st.maxChunk) st.maxChunk = size;
    if (st.ix.size() >= IX_MAX && st.super.size() + 64 < SUPER_N) flushIx(s);
}

void AviWriter::flushIx(int s) {
    Stream& st = st_[s];
    if (st.ix.empty() || st.super.size() >= SUPER_N) return;
    std::vector<uint8_t> v; Buf b(v);
    size_t c = b.begin("ix00"); memcpy(&v[0], &st.ixid, 4);
    b.u16(2); b.u8(0); b.u8(1);                  // AVI_INDEX_OF_CHUNKS
    b.u32((uint32_t)st.ix.size()); b.u32(st.ckid);
    b.u64(base_); b.u32(0);
    for (const Ent& e : st.ix) { b.u32(e.off); b.u32(e.size); }
    b.end(c);
    st.super.push_back({ pos_, (uint32_t)v.size(), st.ixDur });
    put(v.data(), v.size());
    st.ix.clear(); st.ixDur = 0;
}

void AviWriter::closeSegment() {
    flushIx(0); flushIx(1);
    uint32_t moviSize = (uint32_t)(pos_ - base_);
    if (seg_ == 0) movi0Size_ = moviSize; else io_->patch(base_ - 4, &moviSize, 4);
    if (seg_ == 0) {
        std::vector<uint8_t> v; Buf b(v);
        size_t c = b.begin("idx1");
        for (const Idx1& e : idx1_) { b.u32(e.ckid); b.u32(e.flags); b.u32(e.off); b.u32(e.size); }
        b.end(c);
        put(v.data(), v.size());
        idx1_.clear(); idx1_.shrink_to_fit();
        framesFirstRiff_ = (uint32_t)st_[0].total;
        riff0Size_ = (uint32_t)(pos_ - 8);
    } else {
        uint32_t riffSize = (uint32_t)(pos_ - riffStart_ - 8);
        io_->patch(riffStart_ + 4, &riffSize, 4);
    }
    std::vector<uint8_t> h;
    buildHeader(h);
    io_->patch(0, h.data(), h.size());
}

void AviWriter::writeVideo(const void* data, uint32_t size, bool keyframe) {
    if (open_) writeChunk(0, data, size, size ? keyframe : false, 1);
}
void AviWriter::writeAudio(const void* data, uint32_t bytes) {
    if (!open_ || !p_.hasAudio || !bytes) return;
    uint32_t ba = p_.aChannels * p_.aBits / 8;
    bytes -= bytes % ba;
    if (bytes) writeChunk(1, data, bytes, true, bytes / ba);
}
void AviWriter::close() {
    if (!open_) return;
    closeSegment();
    open_ = false;
}
