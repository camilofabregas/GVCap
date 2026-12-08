#include "asyncfile.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdio>
#endif

static const size_t kBlock = 2u << 20;

bool AsyncFile::open(const PathStr& path, uint64_t maxQueueBytes) {
    close();
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    h_ = h;
#else
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    h_ = f;
#endif
    maxQueue_ = maxQueueBytes; appendPos_ = 0; queued_ = 0; peak_ = 0; failed_ = false; quit_ = false;
    cur_.data.clear(); cur_.data.reserve(kBlock + (1u << 20));
    opened_ = true;
    th_ = std::thread(&AsyncFile::run, this);
    return true;
}

bool AsyncFile::rawWrite(uint64_t off, const uint8_t* d, size_t n) {
#ifdef _WIN32
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx((HANDLE)h_, li, nullptr, FILE_BEGIN)) return false;
    while (n) {
        DWORD chunk = n > (64u << 20) ? (64u << 20) : (DWORD)n, wr = 0;
        if (!WriteFile((HANDLE)h_, d, chunk, &wr, nullptr) || wr == 0) return false;
        d += wr; n -= wr;
    }
    return true;
#else
    if (fseeko((FILE*)h_, (off_t)off, SEEK_SET)) return false;
    return fwrite(d, 1, n, (FILE*)h_) == n;
#endif
}

void AsyncFile::run() {
    for (;;) {
        Block b;
        {
            std::unique_lock<std::mutex> lk(mx_);
            cvData_.wait(lk, [&] { return quit_ || !q_.empty(); });
            if (q_.empty()) return;
            b = std::move(q_.front()); q_.pop_front();
        }
        if (!failed_ && !rawWrite(b.off, b.data.data(), b.data.size())) failed_ = true;
        queued_ -= b.data.size();
        cvSpace_.notify_all();
    }
}

void AsyncFile::enqueue(Block&& b) {
    std::unique_lock<std::mutex> lk(mx_);
    cvSpace_.wait(lk, [&] { return failed_ || queued_ + b.data.size() <= maxQueue_ || q_.empty(); });
    queued_ += b.data.size();
    if (queued_ > peak_) peak_ = queued_.load();
    q_.push_back(std::move(b));
    cvData_.notify_one();
}

void AsyncFile::flushCur() {
    if (cur_.data.empty()) return;
    Block b; b.off = appendPos_ - cur_.data.size(); b.data.swap(cur_.data);
    cur_.data.reserve(kBlock + (1u << 20));
    enqueue(std::move(b));
}

void AsyncFile::append(const void* data, size_t size) {
    if (!opened_) return;
    const uint8_t* p = (const uint8_t*)data;
    cur_.data.insert(cur_.data.end(), p, p + size);
    appendPos_ += size;
    if (cur_.data.size() >= kBlock) flushCur();
}

void AsyncFile::patch(uint64_t offset, const void* data, size_t size) {
    if (!opened_) return;
    flushCur();
    Block b; b.off = offset;
    b.data.assign((const uint8_t*)data, (const uint8_t*)data + size);
    enqueue(std::move(b));
}

bool AsyncFile::close() {
    if (!opened_) return !failed_;
    flushCur();
    { std::lock_guard<std::mutex> lk(mx_); quit_ = true; }
    cvData_.notify_all();
    if (th_.joinable()) th_.join();
#ifdef _WIN32
    if (!FlushFileBuffers((HANDLE)h_)) failed_ = true;
    CloseHandle((HANDLE)h_);
#else
    if (fclose((FILE*)h_)) failed_ = true;
#endif
    h_ = nullptr; opened_ = false;
    return !failed_;
}
