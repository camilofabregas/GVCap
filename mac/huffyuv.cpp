#include "huffyuv.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
}
#include <cstring>

bool HuffyuvEncoder::open(int width, int height, int fpsNum, int fpsDen, std::string& err) {
    close();
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_HUFFYUV);
    if (!codec) { err = "libavcodec does not include the huffyuv encoder"; return false; }
    c_ = avcodec_alloc_context3(codec);
    w_ = width; h_ = height;
    c_->width = width; c_->height = height; c_->pix_fmt = AV_PIX_FMT_YUV422P;
    c_->time_base = AVRational{ fpsDen, fpsNum };
    c_->thread_count = 1;
    c_->flags |= AV_CODEC_FLAG_INTERLACED_ME;            // predict from the same field (better on interlaced video)
    av_opt_set(c_->priv_data, "pred", "median", 0);       // still lossless; compresses better than "left"
    int r = avcodec_open2(c_, codec, nullptr);
    if (r < 0) { char b[128]; av_strerror(r, b, sizeof b); err = std::string("could not open huffyuv: ") + b; close(); return false; }
    f_ = av_frame_alloc(); pkt_ = av_packet_alloc();
    f_->format = AV_PIX_FMT_YUV422P; f_->width = width; f_->height = height;
    if (av_frame_get_buffer(f_, 32) < 0) { err = "out of memory for the frame"; close(); return false; }
    return true;
}

void HuffyuvEncoder::close() {
    if (pkt_) av_packet_free(&pkt_);
    if (f_) av_frame_free(&f_);
    if (c_) avcodec_free_context(&c_);
}

std::vector<uint8_t> HuffyuvEncoder::aviFormat() const {
    std::vector<uint8_t> v(40 + (c_ ? c_->extradata_size : 0), 0);
    auto put32 = [&](int off, uint32_t x) { memcpy(&v[off], &x, 4); };
    put32(0, (uint32_t)v.size()); put32(4, (uint32_t)w_); put32(8, (uint32_t)h_);
    uint16_t planes = 1, bits = (uint16_t)(c_ && c_->bits_per_coded_sample ? c_->bits_per_coded_sample : 16);
    memcpy(&v[12], &planes, 2); memcpy(&v[14], &bits, 2);
    memcpy(&v[16], "HFYU", 4);
    put32(20, (uint32_t)(w_ * h_ * 2));
    if (c_ && c_->extradata_size) memcpy(&v[40], c_->extradata, c_->extradata_size);
    return v;
}

bool HuffyuvEncoder::encode(const uint8_t* in, uint32_t inSize, uint32_t frameNo, const uint8_t** out, uint32_t* outSize, bool* key) {
    if (!c_ || inSize < (uint32_t)(w_ * h_ * 2)) return false;
    if (av_frame_make_writable(f_) < 0) return false;
    // UYVY packed -> planar 4:2:2. Pure byte shuffling: no value is changed.
    for (int y = 0; y < h_; y++) {
        const uint8_t* s = in + (size_t)y * w_ * 2;
        uint8_t* Y = f_->data[0] + (size_t)y * f_->linesize[0];
        uint8_t* U = f_->data[1] + (size_t)y * f_->linesize[1];
        uint8_t* V = f_->data[2] + (size_t)y * f_->linesize[2];
        for (int x = 0; x < w_ / 2; x++, s += 4) { U[x] = s[0]; Y[2 * x] = s[1]; V[x] = s[2]; Y[2 * x + 1] = s[3]; }
    }
    f_->pts = frameNo;
    av_packet_unref(pkt_);
    if (avcodec_send_frame(c_, f_) < 0) return false;
    if (avcodec_receive_packet(c_, pkt_) < 0) return false;
    *out = pkt_->data; *outSize = (uint32_t)pkt_->size; *key = true;
    return true;
}
