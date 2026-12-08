// HuffYUV encoder (libavcodec's "huffyuv", the variant that stays compatible with the classic Windows codec).
#pragma once
#include "../src/recorder.h"
#include <string>
#include <vector>
struct AVCodecContext; struct AVFrame; struct AVPacket;

class HuffyuvEncoder : public IFrameEncoder {
public:
    ~HuffyuvEncoder() { close(); }
    // Input frames are packed UYVY 4:2:2 (what the capture device delivers), interlaced.
    bool open(int width, int height, int fpsNum, int fpsDen, std::string& err);
    void close();
    bool encode(const uint8_t* in, uint32_t inSize, uint32_t frameNo, const uint8_t** out, uint32_t* outSize, bool* key) override;
    std::vector<uint8_t> aviFormat() const;      // BITMAPINFOHEADER + codec tables, for the AVI 'strf' chunk
private:
    AVCodecContext* c_ = nullptr; AVFrame* f_ = nullptr; AVPacket* pkt_ = nullptr;
    int w_ = 0, h_ = 0;
};
