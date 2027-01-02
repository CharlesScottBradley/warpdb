#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace warpdb::spill_codec {

constexpr uint32_t kMaxSpillStrBytes = 256U * 1024U * 1024U;
constexpr uint32_t kMaxSpillVecElems = 16U * 1024U * 1024U;
constexpr int kMaxSpillDepth = 64;

// RAII unlinker for temporary spill files on scope exit or exception unwind
struct SpillFileGuard {
    std::string path;
    SpillFileGuard() = default;
    explicit SpillFileGuard(std::string p) : path(std::move(p)) {}
    SpillFileGuard(const SpillFileGuard&) = delete;
    SpillFileGuard& operator=(const SpillFileGuard&) = delete;
    SpillFileGuard(SpillFileGuard&& o) noexcept : path(std::move(o.path)) { o.path.clear(); }
    SpillFileGuard& operator=(SpillFileGuard&& o) noexcept {
        if (this != &o) {
            unlink_now();
            path = std::move(o.path);
            o.path.clear();
        }
        return *this;
    }
    ~SpillFileGuard() { unlink_now(); }
    void unlink_now() noexcept {
        if (!path.empty()) {
            ::unlink(path.c_str());
            path.clear();
        }
    }
    void release() noexcept { path.clear(); }
};

class SpillBufWriter {
public:
    explicit SpillBufWriter(int fd, size_t cap = 65536) : fd_(fd), cap_(cap > 256 ? cap : 256) {
        buf_.reserve(cap_);
    }

    bool write_raw(const void* data, size_t nbytes) {
        if (io_err_) return false;
        if (nbytes == 0) return true;
        const auto* p = static_cast<const uint8_t*>(data);
        if (buf_.size() + nbytes <= cap_) {
            buf_.insert(buf_.end(), p, p + nbytes);
            return true;
        }
        if (!flush()) return false;
        if (nbytes >= cap_) {
            return write_all_fd(p, nbytes);
        }
        buf_.insert(buf_.end(), p, p + nbytes);
        return true;
    }

    template <typename T>
    bool write_pod(const T& v) {
        return write_raw(&v, sizeof(T));
    }

    bool write_bytes(std::string_view sv) {
        if (sv.size() > kMaxSpillStrBytes) {
            io_err_ = true;
            return false;
        }
        uint32_t len = static_cast<uint32_t>(sv.size());
        if (!write_pod(len)) return false;
        return len == 0 ? true : write_raw(sv.data(), len);
    }

    bool flush() {
        if (io_err_) return false;
        if (buf_.empty()) return true;
        bool ok = write_all_fd(buf_.data(), buf_.size());
        buf_.clear();
        return ok;
    }

    bool ok() const { return !io_err_; }
    uint64_t bytes_written() const { return written_; }

private:
    bool write_all_fd(const uint8_t* p, size_t nbytes) {
        if (fd_ < 0) {
            io_err_ = true;
            return false;
        }
        size_t off = 0;
        while (off < nbytes) {
            ssize_t n = ::write(fd_, p + off, nbytes - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                io_err_ = true;
                return false;
            }
            if (n == 0) {
                io_err_ = true;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        written_ += nbytes;
        return true;
    }

    int fd_ = -1;
    size_t cap_ = 65536;
    std::vector<uint8_t> buf_;
    uint64_t written_ = 0;
    bool io_err_ = false;
};

class SpillBufReader {
public:
    explicit SpillBufReader(int fd, size_t cap = 65536) : fd_(fd), buf_(cap > 256 ? cap : 256) {}

    // Returns 1 if a byte is available, 0 on clean EOF, -1 on I/O error
    int has_more() {
        if (io_err_) return -1;
        if (pos_ < len_) return 1;
        return refill() ? 1 : (io_err_ ? -1 : 0);
    }

    bool read_raw(void* dst, size_t nbytes) {
        if (io_err_) return false;
        if (nbytes == 0) return true;
        auto* out = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < nbytes) {
            size_t avail = len_ - pos_;
            if (avail > 0) {
                size_t take = (nbytes - done < avail) ? (nbytes - done) : avail;
                std::memcpy(out + done, buf_.data() + pos_, take);
                pos_ += take;
                done += take;
                continue;
            }
            if (!refill()) {
                io_err_ = true;
                return false;
            }
        }
        return true;
    }

    template <typename T>
    bool read_pod(T& v) {
        return read_raw(&v, sizeof(T));
    }

    bool read_string(std::string& out) {
        uint32_t len = 0;
        if (!read_pod(len)) return false;
        if (len > kMaxSpillStrBytes) {
            io_err_ = true;
            return false;
        }
        out.resize(len);
        return len == 0 ? true : read_raw(out.data(), len);
    }

    bool io_error() const { return io_err_; }

private:
    bool refill() {
        if (fd_ < 0 || io_err_) {
            io_err_ = true;
            return false;
        }
        pos_ = 0;
        len_ = 0;
        for (;;) {
            ssize_t n = ::read(fd_, buf_.data(), buf_.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                io_err_ = true;
                return false;
            }
            if (n == 0) return false;
            len_ = static_cast<size_t>(n);
            return true;
        }
    }

    int fd_ = -1;
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    size_t len_ = 0;
    bool io_err_ = false;
};

}  // namespace warpdb::spill_codec
