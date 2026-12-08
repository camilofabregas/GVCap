#include "gvusb2.h"
#include <libusb.h>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#endif

static int64_t now100() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}
static void msleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// =================================================================================================
// Stream parser
// =================================================================================================
void GvStreamParser::reset(int width, int height, FrameFn fn) {
    w_ = width; h_ = height; fn_ = fn;
    buf_.assign((size_t)w_ * h_ * 2, 0);
    active_ = synced_ = damaged_ = haveCounter_ = false; counter_ = 0; statusFields = 0; gapFields = 0; norm_[0] = norm_[1] = 0; phaseFlip_ = false; wrongStreak_ = 0; autoFlips = 0; orderA = orderB = 0; sinceStatus_ = 1000000; emptyRun_ = 0; curBytes_ = prevBytes_ = 0; lastTop_ = false;
    haveFieldTs_ = false; lastFieldTs_ = 0; disagree_ = 0; noTop_ = 0; anchorTs_ = 0; accepted_ = 0; cleanRun_ = 0; inferredFields = 0; glitchFields = 0;
    frames = 0; damagedFrames = 0; counterGaps = 0; shortFields = 0; lostFieldMarks = 0; tinyPackets = 0;
}

void GvStreamParser::beginFrame(int64_t ts) {
    bufPos_ = 0; linePos_ = 0; field_ = 0; fieldBytes_[0] = fieldBytes_[1] = 0; damaged_ = false; tsStart_ = ts; active_ = true;
}

void GvStreamParser::submit(int64_t ts) {
    // A field counts as short when it has over a line less than what that field normally carries
    // (the device may deliver a line or two under the nominal 240/288; that alone is not damage).
    for (int k = 0; k < 2; k++) {
        if (fieldBytes_[k] > norm_[k]) norm_[k] = fieldBytes_[k];
        if (fieldBytes_[k] < norm_[k] - w_ * 2) { shortFields++; damaged_ = true; }
    }
    // Field order comes from the device's own field flag and is never changed on the fly. (An earlier
    // version tried to "correct" it from picture statistics; vertical camera motion and the VCR's
    // non-interlaced blue screen fooled it, and each wrong correction damaged a second of video.)
    // The two numbers below are kept only as a read-out for the dump mode.
    if ((frames & 7) == 0) {
        double dA = 0, dB = 0;
        for (int y = 40; y + 2 < h_ - 40; y += 12) {
            const uint8_t* r0 = buf_.data() + (size_t)y * w_ * 2 + 1; const uint8_t* r1 = r0 + w_ * 2; const uint8_t* r2 = r1 + w_ * 2;
            for (int x = 100; x < w_ - 100; x += 4) { dA += abs(r0[2 * x] - r1[2 * x]); dB += abs(r1[2 * x] - r2[2 * x]); }
        }
        orderA = orderA * 0.9 + dA * 0.1; orderB = orderB * 0.9 + dB * 0.1;
    }
    if (damaged_) damagedFrames++;
    frames++;
    if (fn_) fn_(buf_.data(), (uint32_t)buf_.size(), tsStart_, ts, damaged_);
}

void GvStreamParser::copy(const uint8_t* p, int len) {
    const int bpl = w_ * 2, total = (int)buf_.size();
    while (len > 0) {
        int n = bpl - linePos_; if (n > len) n = len;
        if (bufPos_ + n > total) return;                 // more lines than the frame holds: ignore the excess
        memcpy(buf_.data() + bufPos_, p, n);
        bufPos_ += n; linePos_ += n; fieldBytes_[field_] += n; len -= n; p += n;
        if (linePos_ == bpl) { bufPos_ += bpl; linePos_ = 0; }   // skip the other field's line (weave)
    }
}

void GvStreamParser::fieldStart(bool top, int64_t ts) {
    if (!synced_) {                                      // wait for the first top field so frame 0 is whole
        if (top) { synced_ = true; beginFrame(ts); }
        return;
    }
    // A top field less than 1.5 field periods after the frame began means the parity flipped (the frame has only
    // one field so far): start the frame again instead of emitting a one-field frame, which would add time.
    const int64_t P = h_ > 500 ? 200000 : 166833;
    if (top && field_ == 0 && ts - tsStart_ < P * 3 / 2) { flipRestarts++; beginFrame(ts); damaged_ = true; return; }
    if (top) { submit(ts); beginFrame(ts); }
    else if (field_ == 1) {                              // two bottom fields in a row: a top field went missing
        lostFieldMarks++; damaged_ = true;
        submit(ts); beginFrame(ts - P); damaged_ = true;  // the new frame's top field is the missing one:
        field_ = 1; bufPos_ = w_ * 2; linePos_ = 0;         // this field goes to the bottom rows, and the frame
                                                            // nominally began one field ago (keeps the cadence)
    } else { field_ = 1; bufPos_ = w_ * 2; linePos_ = 0; }
}

void GvStreamParser::packet(const uint8_t* p, int len, int64_t ts) {
    if (len < 4) { if (len > 0) tinyPackets++; return; }
    sinceStatus_++;
    if (p[0] & 0x80) {                                   // status packet: field boundary, parity in bit 6
        counter_ = (counter_ + 1) % 64;
        const bool mark = (p[0] & 0x40) != 0;
        statusFields++;
        // Fields are paced by time, not only by the device's field ID. A damaged tape played without a TBC
        // produces extra vertical syncs (fields cut short), irregular field rates and IDs that repeat or stick.
        // Taking every boundary at face value turned those into extra half-frames, which pushed the video ahead
        // of real time and the audio out of sync. Now a boundary is accepted only while the number of fields
        // accepted since an anchor point stays within the time elapsed (at most 0.6 field ahead); anything
        // earlier is a glitch inside the current field and is ignored. The anchor moves forward after every
        // 300 clean fields, so the VCR's own speed and phase are followed. Parity follows from the elapsed
        // periods (one = the other field, two = the same one); the device's ID only takes over when it
        // disagrees four fields in a row.
        const double P = h_ > 500 ? 200000.0 : 166833.0;   // field period in 100 ns: 50 Hz or 59.94 Hz
        int n = 1;
        if (haveFieldTs_ && synced_) {
            const double E = (double)(ts - anchorTs_) / P;   // field periods elapsed since the anchor
            if ((double)(accepted_ + 1) > E + 0.6) { glitchFields++; damaged_ = true; cleanRun_ = 0; return; }
            n = (int)std::floor(E - (double)accepted_ + 0.5); if (n < 1) n = 1;
            if (n > 3) { anchorTs_ = ts; accepted_ = 0; cleanRun_ = 0; }   // long interruption: restart the count here
            else {
                accepted_ += n;
                if (std::fabs(E - (double)accepted_) < 0.25) { if (++cleanRun_ >= 300) { anchorTs_ = ts; accepted_ = 0; cleanRun_ = 0; } }
                else cleanRun_ = 0;
            }
        } else { anchorTs_ = ts; accepted_ = 0; cleanRun_ = 0; }
        haveFieldTs_ = true; lastFieldTs_ = ts;
        const bool expected = (n & 1) ? !lastTop_ : lastTop_;
        bool top;
        if (!synced_ && !mark && ++noTop_ >= 6) { top = !lastTop_; inferredFields++; }   // ID never says "top" (non-interlaced source): start anyway
        else if (!synced_ || mark == expected) { top = mark; disagree_ = 0; }
        else if (++disagree_ >= 4) { top = mark; disagree_ = 0; }
        else { top = expected; inferredFields++; }
        if (curBytes_ > 0) lastFieldBytes[lastTop_ ? 0 : 1] = curBytes_;
        lastTop_ = top; prevBytes_ = curBytes_;
        sinceStatus_ = 0; emptyRun_ = 0; curBytes_ = 0;
        fieldStart((top != swapFields) != phaseFlip_, ts);
        return;
    }
    if (haveCounter_ && counter_ != p[1]) { counterGaps++; damaged_ = true; }   // packets lost on the bus
    counter_ = (p[1] + 1) % 64; haveCounter_ = true;
    if (len <= 4) { emptyRun_++; return; }
    // Fallback when the bridge sends no status packets: the vertical blanking shows up as a run of empty
    // packets between fields. The two fields then differ by one line, which tells them apart.
    if (emptyRun_ >= 3 && sinceStatus_ > 400 && curBytes_ > 0) {
        bool nextTop;
        if (prevBytes_ > 0 && curBytes_ != prevBytes_) nextTop = !(curBytes_ > prevBytes_);   // longer field = "A" = top (unless swapped)
        else nextTop = !lastTop_;
        lastFieldBytes[lastTop_ ? 0 : 1] = curBytes_;
        prevBytes_ = curBytes_; curBytes_ = 0; gapFields++;
        lastTop_ = nextTop;
        fieldStart((nextTop != swapFields) != phaseFlip_, ts);
    }
    emptyRun_ = 0; curBytes_ += len - 4;
    if (active_) copy(p + 4, len - 4);
}

// =================================================================================================
// Register access
// =================================================================================================
bool GvUsb2::rd(uint16_t reg, uint8_t& v) {
    uint8_t b = 0;
    int r = libusb_control_transfer(h_, 0xC0, 0x00, 0x0000, reg, &b, 1, 1000);
    v = b; return r == 1;
}
bool GvUsb2::wr(uint16_t reg, uint8_t v) {
    return libusb_control_transfer(h_, 0x40, 0x01, v, reg, nullptr, 0, 1000) >= 0;
}
bool GvUsb2::mask(uint16_t reg, uint8_t m, uint8_t v) {
    uint8_t cur;
    if (!rd(reg, cur)) return false;
    return wr(reg, (uint8_t)((cur & ~m) | v));
}
bool GvUsb2::i2cWait(uint8_t bit) {
    for (int i = 0; i < 200; i++) { uint8_t f = 0; if (rd(0x0201, f) && (f & bit)) return true; }
    return false;
}
static const uint8_t kTw9910 = 0x44;
bool GvUsb2::i2cRd(uint8_t reg, uint8_t& v) {
    return wr(0x0203, (uint8_t)((kTw9910 << 1) | 1)) && wr(0x0208, reg) && wr(0x0200, 0x60) && i2cWait(0x01) && rd(0x0209, v);
}
bool GvUsb2::i2cWrRaw(uint8_t reg, uint8_t v) {
    return wr(0x0203, (uint8_t)(kTw9910 << 1)) && wr(0x0204, reg) && wr(0x0205, v) && wr(0x0200, 0x05) && i2cWait(0x04);
}
// The bridge's "done" flag can still be set from the previous operation, so a write may be skipped
// silently. Every write is therefore read back and repeated until it sticks.
bool GvUsb2::i2cWr(uint8_t reg, uint8_t v, bool verify) {
    for (int attempt = 0; attempt < 6; attempt++) {
        bool ok = i2cWrRaw(reg, v);
        msleep(2);
        if (!verify) return ok;
        uint8_t back = 0;
        if (ok && i2cRd(reg, back) && back == v) return true;
        i2cRetries++;
    }
    i2cFailures++;
    fprintf(stderr, "warning: decoder register 0x%02x did not accept value 0x%02x\n", reg, v);
    return false;
}
bool GvUsb2::i2cMask(uint8_t reg, uint8_t m, uint8_t v) {
    uint8_t cur;
    if (!i2cRd(reg, cur)) return false;
    return i2cWr(reg, (uint8_t)((cur & ~m) | v));
}

// =================================================================================================
// Open / describe
// =================================================================================================
bool GvUsb2::present() {
    libusb_context* c = nullptr;
    if (libusb_init(&c) < 0) return false;
    libusb_device** list = nullptr; bool found = false;
    ssize_t n = libusb_get_device_list(c, &list);
    for (ssize_t i = 0; i < n && !found; i++) {
        libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) == 0 && d.idVendor == 0x04bb && d.idProduct == 0x0532) found = true;
    }
    if (list) libusb_free_device_list(list, 1);
    libusb_exit(c);
    return found;
}

bool GvUsb2::open(std::string& err, bool usbReset) {
    close();
    int r = libusb_init(&ctx_);
    if (r < 0) { err = std::string("libusb_init: ") + libusb_error_name(r); ctx_ = nullptr; return false; }
    h_ = libusb_open_device_with_vid_pid(ctx_, 0x04bb, 0x0532);
    if (!h_) { err = "GV-USB2 (USB 04bb:0532) not found, or it could not be opened."; return false; }
    if (usbReset) {                                          // like unplugging and replugging: the bridge returns to its initial state
        r = libusb_reset_device(h_);
        if (r == LIBUSB_ERROR_NOT_FOUND || r == LIBUSB_ERROR_NO_DEVICE) {   // it re-enumerated: open it again
            libusb_close(h_); h_ = nullptr;
            for (int i = 0; i < 30 && !h_; i++) { msleep(100); h_ = libusb_open_device_with_vid_pid(ctx_, 0x04bb, 0x0532); }
            if (!h_) { err = "The GV-USB2 did not come back after the reset."; return false; }
        }
        msleep(300);
    }
    libusb_set_auto_detach_kernel_driver(h_, 1);            // not supported everywhere; harmless
    productName = "GV-USB2";
    {
        libusb_device_descriptor dd; unsigned char b[128];
        if (libusb_get_device_descriptor(libusb_get_device(h_), &dd) == 0 && dd.iProduct &&
            libusb_get_string_descriptor_ascii(h_, dd.iProduct, b, sizeof b) > 0) {
            std::string s((const char*)b);
            if (s.find("GV") != std::string::npos) productName = s;   // keep the friendly name if the string is generic
        }
    }
    r = libusb_claim_interface(h_, 0);
    if (r == LIBUSB_ERROR_ACCESS || r == LIBUSB_ERROR_BUSY) { err = "The GV-USB2 is in use by another app. Close it and GVCap connects automatically."; return false; }
    if (r < 0) { err = std::string("Could not claim the video interface (0): ") + libusb_error_name(r); return false; }
    claimed0_ = true;
    r = libusb_claim_interface(h_, 2);
    claimed2_ = r >= 0;
    if (!claimed2_) fprintf(stderr, "warning: could not claim the audio interface (2): %s\n", libusb_error_name(r));
    return true;
}

std::string GvUsb2::describe() {
    std::string s; char b[256];
    libusb_device* d = libusb_get_device(h_);
    libusb_device_descriptor dd;
    if (libusb_get_device_descriptor(d, &dd) == 0) {
        snprintf(b, sizeof b, "Dispositivo %04x:%04x  USB %x.%02x  velocidad=%d (3=high)  configuraciones=%d\n", dd.idVendor, dd.idProduct,
                 dd.bcdUSB >> 8, dd.bcdUSB & 255, libusb_get_device_speed(d), dd.bNumConfigurations); s += b;
    }
    libusb_config_descriptor* cd = nullptr;
    if (libusb_get_active_config_descriptor(d, &cd) == 0 && cd) {
        for (int i = 0; i < cd->bNumInterfaces; i++) {
            const libusb_interface& itf = cd->interface[i];
            for (int a = 0; a < itf.num_altsetting; a++) {
                const libusb_interface_descriptor& id = itf.altsetting[a];
                snprintf(b, sizeof b, "  interfaz %d alt %d  clase %02x/%02x  endpoints %d\n", id.bInterfaceNumber, id.bAlternateSetting, id.bInterfaceClass, id.bInterfaceSubClass, id.bNumEndpoints); s += b;
                for (int e = 0; e < id.bNumEndpoints; e++) {
                    const libusb_endpoint_descriptor& ed = id.endpoint[e];
                    snprintf(b, sizeof b, "      ep %02x  attr %02x  wMaxPacketSize %04x  bInterval %d\n", ed.bEndpointAddress, ed.bmAttributes, ed.wMaxPacketSize, ed.bInterval); s += b;
                    if (id.bInterfaceNumber == 0 && ed.bEndpointAddress == 0x82 && ed.wMaxPacketSize == 0x1400) vInterval_ = ed.bInterval ? ed.bInterval : 1;
                    if (id.bInterfaceNumber == 2 && ed.bEndpointAddress == 0x84) aInterval_ = ed.bInterval ? ed.bInterval : 1;
                }
            }
        }
        libusb_free_config_descriptor(cd);
    }
    return s;
}

// =================================================================================================
// Initialisation (STK1150 bridge + TW9910 decoder)
// =================================================================================================
bool GvUsb2::init(const GvConfig& cfg, std::string& err) {
    cfg_ = cfg;
    describe();                                              // also reads the endpoint intervals
    int r = libusb_set_interface_alt_setting(h_, 0, 5);      // alt 5 = 3x1024-byte high-bandwidth iso endpoint
    if (r < 0) { err = std::string("set_interface(0,5): ") + libusb_error_name(r); return false; }

    // bridge GPIO: decoder reset line as output, pulse it
    if (!mask(0x0002, 0x08, 0x08) || !mask(0x0000, 0x08, 0x08)) { err = "The capture device does not respond to control requests."; return false; }
    uint8_t g = 0; rd(0x0000, g);
    wr(0x0000, g & 0xf7); msleep(15);
    wr(0x0000, (uint8_t)((g & 0xf7) | 0x08)); msleep(15);

    static const struct { uint16_t reg; uint8_t val; } bridge[] = {
        {0x000d, 0x00}, {0x000f, 0x00}, {0x0018, 0x10}, {0x001b, 0x0e}, {0x001c, 0x46}, {0x001a, 0x14}, {0x0019, 0x00},
        {0x0300, 0x12}, {0x0350, 0x41}, {0x0351, 0x00}, {0x0352, 0x00}, {0x0353, 0x00}, {0x0300, 0x80}, {0x0018, 0x10},
        {0x0103, 0x00}, {0x0100, 0x33}, {0x0202, 0x08},
    };
    for (auto& e : bridge) wr(e.reg, e.val);
    wr(0x0202, 0x08);                                        // I2C clock divider
    wr(0x02ff, 0x00);                                        // alternate I2C off

    // capture window inside the bridge: 1440 bytes x (lines per field)
    const int lines = cfg.pal ? 288 : 240, hs = 4, vs = 2;
    wr(0x0110, hs); wr(0x0111, 0); wr(0x0114, (uint8_t)((hs + 1440) & 0xff)); wr(0x0115, (uint8_t)((hs + 1440) >> 8));
    wr(0x0112, vs); wr(0x0113, 0); wr(0x0116, (uint8_t)((vs + lines) & 0xff)); wr(0x0117, (uint8_t)((vs + lines) >> 8));

    // decoder: power up, identify
    if (!i2cMask(0x06, 0x0e, 0x00) || !i2cMask(0x1a, 0x40, 0x00)) { err = "The TW9910 decoder does not respond over I2C."; return false; }
    uint8_t id = 0;
    if (!i2cRd(0x00, id)) { err = "Could not read the TW9910 ID."; return false; }
    revision_ = id & 7;
    if ((id >> 3) != 0x0b) fprintf(stderr, "warning: unexpected decoder ID 0x%02x (expected TW9910 = 0x0b)\n", id >> 3);

    static const struct { uint8_t reg, val; } dec[] = {
        {0x06, 0x00}, {0x03, 0xa2}, {0x05, 0x01}, {0x19, 0xde}, {0x1a, 0x0f}, {0x1b, 0x00}, {0x6e, 0x28}, {0x06, 0x80},
    };
    for (auto& e : dec) i2cWr(e.reg, e.val, e.reg != 0x06);     // 0x06 holds a self-clearing reset bit
    msleep(5);
    mask(0x05f0, 0x08, 0x08);

    // line standard: vertical window of the decoder
    if (!cfg.pal) { i2cMask(0x55, 0x10, 0x10); i2cWr(0x07, 0x02); i2cWr(0x08, 18); i2cWr(0x09, 240); }
    else          { i2cMask(0x55, 0x10, 0x00); i2cWr(0x07, 0x12); i2cWr(0x08, 24); i2cWr(0x09, 288 & 0xff); }

    // input select: S-Video (mux 1) or composite (mux 0)
    i2cMask(0x02, 0x3c, cfg.svideo ? 0x14 : 0x00);

    // picture controls: only when asked for; otherwise the chip's own defaults stay
    if (cfg.brightness != INT32_MIN) i2cWr(0x10, (uint8_t)(int8_t)cfg.brightness);
    if (cfg.contrast >= 0) i2cWr(0x11, (uint8_t)cfg.contrast);
    if (cfg.saturation >= 0) { i2cWr(0x13, (uint8_t)cfg.saturation); i2cWr(0x14, (uint8_t)cfg.saturation); }
    if (cfg.hue != INT32_MIN) i2cWr(0x15, (uint8_t)(int8_t)cfg.hue);
    if (cfg.sharpness >= 0) i2cMask(0x12, 0x0f, (uint8_t)(cfg.sharpness & 0x0f));

    // audio: vendor interface 2, alt 1 (raw 48 kHz stereo PCM on endpoint 0x84)
    hasAudio = false;
    if (claimed2_) {
        r = libusb_set_interface_alt_setting(h_, 2, 1);
        if (r >= 0) {
            mask(0x0002, 0x30, 0x30); mask(0x0000, 0x30, 0x10);
            wr(0x0500, 0x00); wr(0x050c, 0x01);              // AC97 off, I2S on
            hasAudio = true;
        } else fprintf(stderr, "warning: set_interface(2,1) failed: %s\n", libusb_error_name(r));
    }
    return true;
}

bool GvUsb2::setStandard(int chipStd, bool setup75) {
    cfg_.chipStd = chipStd & 7; cfg_.setup75 = setup75;
    bool ok = i2cWr(0x1c, (uint8_t)(0x08 | cfg_.chipStd), false);
    ok = i2cMask(0x0c, 0x10, setup75 ? 0x10 : 0x00) && ok;
    return ok;
}

int GvUsb2::currentStandard() {
    uint8_t v = 0;
    if (!i2cRd(0x1c, v)) return -1;
    int now = (v >> 4) & 7;
    return now == 7 ? -1 : now;
}

int GvUsb2::detectStandard(int timeoutMs) {
    const int keep = cfg_.chipStd;
    i2cWr(0x1c, 0x08 | 7, false);                           // auto detection
    i2cWr(0x1d, 0xff, false);                               // all standards enabled + ATSTART (self-clearing)
    int found = -1;
    for (int t = 0; t < timeoutMs; t += 50) {
        msleep(50);
        uint8_t v = 0;
        if (!i2cRd(0x1c, v)) continue;
        int now = (v >> 4) & 7;
        if (!(v & 0x80) && now != 7 && t >= 300) { found = now; break; }   // DETSTUS idle and a valid standard
    }
    i2cWr(0x1c, (uint8_t)(0x08 | keep), false);             // back to the selected standard
    return found;
}

static const char* kStdNames[8] = { "NTSC(M)", "PAL(B,D,G,H,I)", "SECAM", "NTSC 4.43", "PAL(M)", "PAL(CN)", "PAL 60", "auto" };

std::string GvUsb2::decoderInfo() {
    char b[600]; uint8_t id = 0, st = 0, r[6] = { 0 }, in = 0, sdt = 0, c1 = 0;
    i2cRd(0x00, id); i2cRd(0x01, st); i2cRd(0x02, in); i2cRd(0x1c, sdt); i2cRd(0x0c, c1);
    for (int i = 0; i < 6; i++) i2cRd((uint8_t)(0x10 + i), r[i]);
    int now = (sdt >> 4) & 7;
    snprintf(b, sizeof b,
             "Decoder: id 0x%02x rev %d | status 0x%02x: %s, H %s, V %s, %s | input reg 0x%02x\n"
             "Standard: selected %s, in use %s, 7.5 IRE setup %s (SDT 0x%02x, CNTRL1 0x%02x)\n"
             "Proc amp: brightness(0x10)=%d contrast(0x11)=%d sharpness(0x12)=0x%02x satU(0x13)=%d satV(0x14)=%d hue(0x15)=%d\n",
             id >> 3, id & 7, st, (st & 0x80) ? "NO SIGNAL" : "signal present", (st & 0x40) ? "locked" : "not locked",
             (st & 0x08) ? "locked" : "not locked", (st & 0x01) ? "50 Hz" : "60 Hz", in,
             kStdNames[sdt & 7], now == 7 ? "invalid" : kStdNames[now], (c1 & 0x10) ? "yes" : "no", sdt, c1,
             (int)(int8_t)r[0], r[1], r[2], r[3], r[4], (int)(int8_t)r[5]);
    return b;
}

// =================================================================================================
// Streaming
// =================================================================================================
void GvUsb2::cbTrampoline(libusb_transfer* t) { Xfer* x = (Xfer*)t->user_data; x->self->onTransfer(t, x->video); }

void GvUsb2::onTransfer(libusb_transfer* t, bool video) {
    if (t->status == LIBUSB_TRANSFER_NO_DEVICE) lost = true;
    if (t->status == LIBUSB_TRANSFER_CANCELLED || t->status == LIBUSB_TRANSFER_NO_DEVICE || stopping_) { active_--; return; }
    if (t->status != LIBUSB_TRANSFER_COMPLETED) xferErrors++;

    // Timestamps: packets inside a transfer are consecutive (micro)frames of the USB bus clock, so each
    // packet gets an exact position; the completion time only anchors that clock (and re-anchors it if a
    // transfer was late, which is counted). Video and audio share the same bus clock.
    IsoClock& ck = video ? ckV_ : ckA_;
    const int n = t->num_iso_packets;
    const double span = ck.per * n, nowT = (double)now100();
    double end;
    if (!ck.valid || std::fabs(nowT - (ck.next + span)) > 600000.0) {         // first time, or >60 ms off (a late callback alone is not a gap)
        if (ck.valid) (video ? clockResyncsV : clockResyncsA)++;
        end = nowT; ck.valid = true;
    } else end = ck.next + span + 0.01 * (nowT - (ck.next + span));
    const double start = end - span;
    ck.next = end;

    if (diag) {
        (video ? dg_.vTransfers : dg_.aTransfers)++;
        if (t->status != LIBUSB_TRANSFER_COMPLETED) dg_.statusBad++;
        for (int i = 0; i < n; i++) {
            const libusb_iso_packet_descriptor& d = t->iso_packet_desc[i];
            unsigned len = d.actual_length;
            if (video) {
                dg_.vPackets++; if (!len) dg_.vEmpty++; dg_.vLen[len > 3072 ? 3072 : len]++;
                if (len >= 4) { const uint8_t* q = libusb_get_iso_packet_buffer_simple(t, i); dg_.byte2[q[2]]++; dg_.byte3[q[3]]++; }
                if (len >= 4 && dg_.vPackets > 12000) {  // headers on both sides of a few field gaps
                    const uint8_t* q = libusb_get_iso_packet_buffer_simple(t, i); bool empty = len <= 4;
                    if (!empty) { memcpy(dg_.lastData, q, 12); dg_.lastDataLen = (int)len; }
                    if (empty && !dg_.inGap && dg_.lastDataLen && dg_.edge.size() < 30) {
                        dg_.edge.emplace_back(dg_.lastData, dg_.lastData + 12); dg_.edgeLen.push_back(dg_.lastDataLen); dg_.edgeWhat.push_back("last with data   ");
                        dg_.edge.emplace_back(q, q + 4); dg_.edgeLen.push_back((int)len); dg_.edgeWhat.push_back("first empty      ");
                    }
                    if (!empty && dg_.inGap && dg_.edge.size() < 30) { dg_.edge.emplace_back(q, q + 12); dg_.edgeLen.push_back((int)len); dg_.edgeWhat.push_back("first with data  "); }
                    dg_.inGap = empty;
                }
                if (len && dg_.vPackets > 12000) {       // after 1.5 s: the steady-state packet sequence, run-length coded
                    const uint8_t b0 = libusb_get_iso_packet_buffer_simple(t, i)[0]; bool empty = len <= 4;
                    if (!dg_.runs.empty() && dg_.runs.back().b0 == b0 && dg_.runs.back().empty == empty) { dg_.runs.back().count++; dg_.runs.back().bytes += len - 4; }
                    else if (dg_.runs.size() < 400) dg_.runs.push_back({ b0, empty, 1, (uint64_t)(len > 4 ? len - 4 : 0) });
                }
                if (len) {
                    const uint8_t* p = libusb_get_iso_packet_buffer_simple(t, i);
                    dg_.byte0[p[0]]++;
                    bool isStatus = (p[0] & 0x80) != 0;
                    size_t nStatus = 0; for (size_t k = 0; k < dg_.samples.size(); k++) if (dg_.samples[k][0] & 0x80) nStatus++;
                    if ((isStatus && nStatus < 8) || (!isStatus && dg_.samples.size() - nStatus < 10)) {
                        dg_.samples.emplace_back(p, p + (len < 24 ? len : 24)); dg_.sampleLen.push_back((int)len);
                    }
                }
            } else { dg_.aPackets++; if (!len) dg_.aEmpty++; dg_.aLen[len > 256 ? 256 : len]++; }
        }
    }
    if (video) {
        for (int i = 0; i < n; i++) {
            const libusb_iso_packet_descriptor& d = t->iso_packet_desc[i];
            if (d.status != LIBUSB_TRANSFER_COMPLETED) { isoErrorsV++; continue; }
            if (!d.actual_length) continue;
            videoBytes += d.actual_length;
            parser.packet(libusb_get_iso_packet_buffer_simple(t, i), (int)d.actual_length, (int64_t)(start + ck.per * i));
        }
    } else {
        abuf_.clear(); int first = -1;
        for (int i = 0; i < n; i++) {
            const libusb_iso_packet_descriptor& d = t->iso_packet_desc[i];
            if (d.status != LIBUSB_TRANSFER_COMPLETED) { isoErrorsA++; continue; }
            if (!d.actual_length) continue;
            if (first < 0) first = i;
            const uint8_t* p = libusb_get_iso_packet_buffer_simple(t, i);
            abuf_.insert(abuf_.end(), p, p + d.actual_length);
        }
        size_t bytes = abuf_.size() & ~(size_t)3;
        if (bytes && sink_) { audioBytes += bytes; sink_->onAudio(abuf_.data(), (uint32_t)bytes, (int64_t)(start + ck.per * (first < 0 ? 0 : first)), (int64_t)end); }
    }
    int sr = libusb_submit_transfer(t);
    if (sr < 0) { if (sr == LIBUSB_ERROR_NO_DEVICE) lost = true; else xferErrors++; active_--; }
}

bool GvUsb2::submitAll(uint8_t ep, int packetSize, int packets, int count, bool video, std::string& err) {
    for (int i = 0; i < count; i++) {
        libusb_transfer* t = libusb_alloc_transfer(packets);
        if (!t) { err = "out of memory for USB transfers"; return false; }
        bufs_.emplace_back((size_t)packetSize * packets);
        Xfer* x = new Xfer{ this, video }; tags_.push_back(x);
        libusb_fill_iso_transfer(t, h_, ep, bufs_.back().data(), packetSize * packets, packets, cbTrampoline, x, 0);
        libusb_set_iso_packet_lengths(t, (unsigned)packetSize);
        xfers_.push_back(t);
        int r = libusb_submit_transfer(t);
        if (r < 0) { err = std::string("Could not start the isochronous transfer on the ") + (video ? "video endpoint: " : "audio endpoint: ") + libusb_error_name(r); return false; }
        active_++;
    }
    return true;
}

void GvUsb2::eventLoop() {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    int grace = 0;
    while (running_ || active_ > 0) {
        timeval tv = { 0, 100000 };
        libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
        if (!running_ && stopping_ && active_ <= 0) break;
        if (!running_ && ++grace > 20) break;            // never wait more than ~2 s for cancelled transfers
    }
}

bool GvUsb2::start(GvSink* sink, bool audio, std::string& err) {
    sink_ = sink; stopping_ = false; lost = false;
    parser.reset(width(), height(), [this](const uint8_t* f, uint32_t n, int64_t t0, int64_t t1, bool bad) { if (sink_) sink_->onVideo(f, n, t0, t1, bad); });
    ckV_ = IsoClock(); ckA_ = IsoClock();
    ckV_.per = 1250.0 * (1 << (vInterval_ > 0 && vInterval_ <= 4 ? vInterval_ - 1 : 0));   // 125 us per microframe
    ckA_.per = 1250.0 * (1 << (aInterval_ > 0 && aInterval_ <= 4 ? aInterval_ - 1 : 0));

    // decoder window used while streaming (from the reference driver; 525-line values)
    // Without this the decoder ignores VACTIVE/HDELAY and uses its per-standard shadow values (240 lines),
    // which leaves each field 1-2 lines short of the bridge's capture window.
    // SDT: ATREG = 1 (use the VACTIVE/HDELAY written above, not the per-standard shadow values) + colour standard.
    // Not verified by read-back: the upper bits of this register report the detection status.
    i2cWr(0x1c, (uint8_t)(0x08 | (cfg_.chipStd & 7)), false);
    i2cMask(0x0c, 0x10, cfg_.setup75 ? 0x10 : 0x00);        // CNTRL1.SET7: black pedestal
    uint8_t r07 = 0; i2cRd(0x07, r07);
    if (!cfg_.pal) { i2cWr(0x07, r07 & 0x0f); i2cWr(0x08, 0x13); i2cWr(0x09, 0xf4); i2cWr(0x0a, 0x12); i2cWr(0x0b, 0xd2); }   // 244 lines from line 19, 722 px from 18
    else           { i2cWr(0x07, (uint8_t)((r07 & 0x0f) | 0x10)); i2cWr(0x08, 0x18); i2cWr(0x09, 0x24); i2cWr(0x0a, 0x12); i2cWr(0x0b, 0xd2); }
    i2cMask(0x03, 0x07, 0x00);                              // decoder outputs on
    i2cMask(0x06, 0x0e, 0x00); i2cMask(0x1a, 0x40, 0x00);   // decoder powered
    wr(0x0100, 0xb3); wr(0x0103, 0x00);                     // bridge: start video, no VBI

    running_ = true;
    th_ = std::thread(&GvUsb2::eventLoop, this);
    streaming_ = true;
    // 16 x 32 packets: each transfer covers 4 ms, 64 ms are always queued ahead
    if (!submitAll(0x82, 0xc00, 32, 16, true, err)) { stop(); return false; }
    if (audio && hasAudio) {
        if (!submitAll(0x84, 0x100, 20, 16, false, err)) { fprintf(stderr, "warning: audio disabled: %s\n", err.c_str()); err.clear(); hasAudio = false; }
    }
    return true;
}

void GvUsb2::stop() {
    if (!streaming_) return;
    stopping_ = true;
    for (libusb_transfer* t : xfers_) libusb_cancel_transfer(t);
    for (int i = 0; i < 100 && active_ > 0; i++) msleep(10);
    running_ = false;
    if (th_.joinable()) th_.join();
    for (libusb_transfer* t : xfers_) libusb_free_transfer(t);
    for (Xfer* x : tags_) delete x;
    xfers_.clear(); tags_.clear(); bufs_.clear(); active_ = 0;
    wr(0x0100, 0x33); wr(0x0103, 0x00);
    i2cMask(0x03, 0x07, revision_ == 0 ? 0x06 : 0x07);
    i2cMask(0x06, 0x0e, 0x0e); i2cMask(0x1a, 0x40, 0x40);
    streaming_ = false; sink_ = nullptr;
}

void GvUsb2::close() {
    stop();
    if (h_) {
        if (claimed2_) libusb_release_interface(h_, 2);
        if (claimed0_) libusb_release_interface(h_, 0);
        libusb_close(h_);
    }
    if (ctx_) libusb_exit(ctx_);
    h_ = nullptr; ctx_ = nullptr; claimed0_ = claimed2_ = false;
}

// =================================================================================================
// Diagnostics
// =================================================================================================
std::string GvUsb2::dump() {
    std::string s; char b[256];
    auto add = [&](const char* fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); s += b; };
    add("--- transfers: video %llu, audio %llu, with error status %llu, submit errors %llu\n", (unsigned long long)dg_.vTransfers,
        (unsigned long long)dg_.aTransfers, (unsigned long long)dg_.statusBad, (unsigned long long)xferErrors.load());
    add("--- VIDEO ep 0x82: %llu packets, %llu empty, %llu with errors, %llu bytes\n", (unsigned long long)dg_.vPackets, (unsigned long long)dg_.vEmpty,
        (unsigned long long)isoErrorsV.load(), (unsigned long long)videoBytes.load());
    s += "    lengths (bytes:count):";
    { int shown = 0; for (int i = 0; i <= 3072 && shown < 24; i++) if (dg_.vLen[i]) { add(" %d:%u", i, dg_.vLen[i]); shown++; } }
    { uint64_t big = 0; for (int i = 2000; i <= 3072; i++) big += dg_.vLen[i]; add("  ...  >=2000:%llu  3072:%u", (unsigned long long)big, dg_.vLen[3072]); }
    s += "\n    first byte (hex:count):";
    for (int i = 0; i < 256; i++) if (dg_.byte0[i]) add(" %02x:%u", i, dg_.byte0[i]);
    s += "\n";
    for (size_t k = 0; k < dg_.samples.size(); k++) {
        add("    packet len=%4d:", dg_.sampleLen[k]);
        for (uint8_t v : dg_.samples[k]) add(" %02x", v);
        s += "\n";
    }
    add("    parser: frames %llu, damaged %llu, sequence gaps %llu, short fields %llu, missing field IDs %llu, packets <4 bytes %llu\n",
        (unsigned long long)parser.frames.load(), (unsigned long long)parser.damagedFrames.load(), (unsigned long long)parser.counterGaps.load(),
        (unsigned long long)parser.shortFields.load(), (unsigned long long)parser.lostFieldMarks.load(), (unsigned long long)parser.tinyPackets.load());
    add("    fields detected: by status packets %llu, by inter-field gap %llu (bytes per field: %d / %d) | I2C: retries %llu, failures %llu\n",
        (unsigned long long)parser.statusFields.load(), (unsigned long long)parser.gapFields.load(), parser.lastFieldBytes[0], parser.lastFieldBytes[1],
        (unsigned long long)i2cRetries.load(), (unsigned long long)i2cFailures.load());
    add("    field order: (even,odd) pairs %.0f, (odd,even) pairs %.0f (should be similar)\n", parser.orderA, parser.orderB);
    s += "    header bytes 2 and 3 (hex:count):";
    for (int i = 0; i < 256; i++) if (dg_.byte2[i]) add(" b2=%02x:%u", i, dg_.byte2[i]);
    for (int i = 0; i < 256; i++) if (dg_.byte3[i]) add(" b3=%02x:%u", i, dg_.byte3[i]);
    s += "\n    headers around the inter-field gaps (steady state):\n";
    for (size_t k = 0; k < dg_.edge.size(); k++) { add("      %s len=%4d:", dg_.edgeWhat[k], dg_.edgeLen[k]); for (uint8_t v : dg_.edge[k]) add(" %02x", v); s += "\n"; }
    s += "    sequence (byte0 x packets = video bytes; 'v' = empty packets):\n     ";
    { int col = 0; for (auto& r : dg_.runs) { if (r.empty) add(" %02xv x%u", r.b0, r.count); else add(" %02x x%u=%llu", r.b0, r.count, (unsigned long long)r.bytes); if (++col % 8 == 0) s += "\n     "; } }
    s += "\n";
    add("--- AUDIO ep 0x84: %llu packets, %llu empty, %llu with errors, %llu bytes\n", (unsigned long long)dg_.aPackets, (unsigned long long)dg_.aEmpty,
        (unsigned long long)isoErrorsA.load(), (unsigned long long)audioBytes.load());
    s += "    lengths (bytes:count):";
    for (int i = 0; i <= 256; i++) if (dg_.aLen[i]) add(" %d:%u", i, dg_.aLen[i]);
    s += "\n--- STK1150 bridge registers:";
    static const uint16_t regs[] = { 0x0000, 0x0002, 0x000d, 0x000f, 0x0018, 0x0019, 0x001a, 0x001b, 0x001c, 0x0100, 0x0103, 0x0104, 0x0105, 0x0106, 0x0110, 0x0111, 0x0112, 0x0113,
                                     0x0114, 0x0115, 0x0116, 0x0117, 0x0200, 0x0201, 0x0202, 0x0300, 0x0350, 0x0500, 0x0504, 0x0506, 0x050c, 0x05f0 };
    int c = 0;
    for (uint16_t r : regs) { uint8_t v = 0; bool ok = rd(r, v); if (c++ % 8 == 0) s += "\n   "; if (ok) add(" %04x=%02x", r, v); else add(" %04x=??", r); }
    s += "\n--- TW9910 decoder registers (0x00-0x3f, 0x4c-0x6f):";
    for (int r = 0; r < 0x70; r++) {
        if (r == 0x40) r = 0x4c;
        uint8_t v = 0; bool ok = i2cRd((uint8_t)r, v);
        if (r % 16 == 0 || r == 0x4c) add("\n    %02x:", r);
        if (ok) add(" %02x", v); else s += " ??";
    }
    s += "\n";
    return s;
}
