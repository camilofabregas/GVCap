// File writer with its own thread and a bounded memory queue, so that disk
// stalls never block the encoder (and therefore never cause dropped frames).
#pragma once
#include "avi.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
typedef std::wstring PathStr;
#else
typedef std::string PathStr;
#endif

class AsyncFile : public AviIo {
public:
    ~AsyncFile() { close(); }
    bool open(const PathStr& path, uint64_t maxQueueBytes);
    void append(const void* data, size_t size) override;
    void patch(uint64_t offset, const void* data, size_t size) override;
    bool close();                                  // flushes; returns false if any write failed
    bool failed() const { return failed_; }
    uint64_t queuedBytes() const { return queued_; }
    uint64_t maxQueue() const { return maxQueue_; }
    uint64_t peakQueued() const { return peak_; }

private:
    struct Block { uint64_t off; std::vector<uint8_t> data; };
    void enqueue(Block&& b);
    void flushCur();
    void run();
    bool rawWrite(uint64_t off, const uint8_t* d, size_t n);

    void* h_ = nullptr;
    std::thread th_;
    std::mutex mx_;
    std::condition_variable cvData_, cvSpace_;
    std::deque<Block> q_;
    Block cur_;
    uint64_t appendPos_ = 0, maxQueue_ = 0;
    std::atomic<uint64_t> queued_{0}, peak_{0};
    std::atomic<bool> failed_{false};
    bool quit_ = false, opened_ = false;
};
