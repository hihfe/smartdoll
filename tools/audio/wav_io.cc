// ===== wav_io.cc：RIFF/WAVE PCM16 读写 =====
// 只支持 16000/1/16 的 PCM（doc/media.md）；不合规格返回 kFormat，不做重采样。
// 用 POSIX fd：pread 解析块（不改文件位置），lseek 后仅搬 data 块；写入用 pwrite 回填长度。

#include "wav_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <utility>

namespace doll::audio {
namespace {

constexpr uint32_t kFmtPcm = 1;
constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kMono = 1;
constexpr uint16_t kBits16 = 16;
constexpr size_t   kRiffHeaderBytes = 44;

uint16_t u16(const std::byte* p) {
    return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

uint32_t u32(const std::byte* p) {
    return uint32_t(uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
                    (uint32_t(p[3]) << 24));
}

void put_u16(std::byte* p, uint16_t v) {
    p[0] = std::byte(uint8_t(v & 0xff));
    p[1] = std::byte(uint8_t((v >> 8) & 0xff));
}

void put_u32(std::byte* p, uint32_t v) {
    p[0] = std::byte(uint8_t(v & 0xff));
    p[1] = std::byte(uint8_t((v >> 8) & 0xff));
    p[2] = std::byte(uint8_t((v >> 16) & 0xff));
    p[3] = std::byte(uint8_t((v >> 24) & 0xff));
}

bool read_exact(int fd, std::byte* dst, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(fd, dst + done, len - done, off + off_t(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += size_t(n);
    }
    return true;
}

bool write_exact(int fd, const std::byte* src, size_t len) {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::write(fd, src + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += size_t(n);
    }
    return true;
}

bool pwrite_exact(int fd, const std::byte* src, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pwrite(fd, src + done, len - done, off + off_t(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += size_t(n);
    }
    return true;
}

bool tag_is(const std::byte* p, const char* tag) {
    return std::memcmp(p, tag, 4) == 0;
}

bool format_ok(const AudioFormat& f) {
    return f.sample_rate == kSampleRate && f.channels == kMono &&
           f.bits_per_sample == kBits16;
}

}  // namespace

WavReader::~WavReader() {
    if (fd_ >= 0) ::close(fd_);
}

WavReader::WavReader(WavReader&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), fmt_(other.fmt_),
      data_bytes_(other.data_bytes_), remaining_(other.remaining_) {}

WavReader& WavReader::operator=(WavReader&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = std::exchange(other.fd_, -1);
        fmt_ = other.fmt_;
        data_bytes_ = other.data_bytes_;
        remaining_ = other.remaining_;
    }
    return *this;
}

std::expected<WavReader, WavError> WavReader::open(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::unexpected(WavError::kOpen);

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return std::unexpected(WavError::kOpen);
    }
    const uint64_t file_bytes = uint64_t(st.st_size);

    std::array<std::byte, 12> riff{};
    if (file_bytes < riff.size() || !read_exact(fd, riff.data(), riff.size(), 0) ||
        !tag_is(riff.data(), "RIFF") || !tag_is(riff.data() + 8, "WAVE")) {
        ::close(fd);
        return std::unexpected(WavError::kFormat);
    }

    AudioFormat fmt{};
    bool has_fmt = false;
    bool has_data = false;
    uint64_t data_offset = 0;
    uint64_t data_size = 0;

    uint64_t pos = 12;
    while (pos + 8 <= file_bytes) {
        std::array<std::byte, 8> head{};
        if (!read_exact(fd, head.data(), head.size(), off_t(pos))) {
            ::close(fd);
            return std::unexpected(WavError::kIo);
        }
        const uint32_t chunk_size = u32(head.data() + 4);
        const uint64_t payload = pos + 8;
        if (payload > file_bytes) break;

        if (tag_is(head.data(), "fmt ")) {
            std::array<std::byte, 16> f{};
            if (chunk_size < f.size() ||
                !read_exact(fd, f.data(), f.size(), off_t(payload))) {
                ::close(fd);
                return std::unexpected(WavError::kFormat);
            }
            const uint16_t audio_format = u16(f.data());
            fmt.sample_rate = u32(f.data() + 4);
            fmt.channels = u16(f.data() + 2);
            fmt.bits_per_sample = u16(f.data() + 14);
            fmt.period_frames = 0;
            if (audio_format != kFmtPcm || !format_ok(fmt)) {
                ::close(fd);
                return std::unexpected(WavError::kFormat);
            }
            has_fmt = true;
        } else if (tag_is(head.data(), "data")) {
            has_data = true;
            data_offset = payload;
            const uint64_t available = file_bytes - payload;
            data_size = std::min<uint64_t>(chunk_size, available);
        }

        const uint64_t advance = uint64_t(chunk_size) + (chunk_size & 1u);
        if (advance == 0 || payload + advance <= pos) break;   // 防御零长/回绕块
        pos = payload + advance;
    }

    if (!has_fmt || !has_data) {
        ::close(fd);
        return std::unexpected(WavError::kFormat);
    }
    if (::lseek(fd, off_t(data_offset), SEEK_SET) < 0) {
        ::close(fd);
        return std::unexpected(WavError::kIo);
    }

    WavReader r;
    r.fd_ = fd;
    r.fmt_ = fmt;
    r.data_bytes_ = data_size;
    r.remaining_ = data_size;
    return r;
}

size_t WavReader::read(std::span<std::byte> dst) {
    if (fd_ < 0 || remaining_ == 0 || dst.empty()) return 0;
    const size_t want = size_t(std::min<uint64_t>(dst.size(), remaining_));
    size_t done = 0;
    while (done < want) {
        const ssize_t n = ::read(fd_, dst.data() + done, want - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            remaining_ = 0;
            break;
        }
        if (n == 0) {
            remaining_ = 0;
            break;
        }
        done += size_t(n);
    }
    remaining_ -= done;
    return done;
}

WavWriter::~WavWriter() {
    close();
}

WavWriter::WavWriter(WavWriter&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), fmt_(other.fmt_),
      written_(other.written_) {}

WavWriter& WavWriter::operator=(WavWriter&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        fmt_ = other.fmt_;
        written_ = other.written_;
    }
    return *this;
}

std::expected<WavWriter, WavError> WavWriter::open(const std::string& path, AudioFormat fmt) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return std::unexpected(WavError::kOpen);

    const uint16_t block_align = uint16_t(fmt.channels * (fmt.bits_per_sample / 8u));
    const uint32_t byte_rate = fmt.sample_rate * uint32_t(block_align);

    std::array<std::byte, kRiffHeaderBytes> h{};
    std::memcpy(h.data(), "RIFF", 4);
    put_u32(h.data() + 4, 36);                 // 占位：close 时回填
    std::memcpy(h.data() + 8, "WAVE", 4);
    std::memcpy(h.data() + 12, "fmt ", 4);
    put_u32(h.data() + 16, 16);
    put_u16(h.data() + 20, kFmtPcm);
    put_u16(h.data() + 22, fmt.channels);
    put_u32(h.data() + 24, fmt.sample_rate);
    put_u32(h.data() + 28, byte_rate);
    put_u16(h.data() + 32, block_align);
    put_u16(h.data() + 34, fmt.bits_per_sample);
    std::memcpy(h.data() + 36, "data", 4);
    put_u32(h.data() + 40, 0);                 // 占位：close 时回填

    if (!write_exact(fd, h.data(), h.size())) {
        ::close(fd);
        return std::unexpected(WavError::kIo);
    }

    WavWriter w;
    w.fd_ = fd;
    w.fmt_ = fmt;
    return w;
}

size_t WavWriter::write(std::span<const std::byte> bytes) {
    if (fd_ < 0 || bytes.empty()) return 0;
    size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::write(fd_, bytes.data() + done, bytes.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        done += size_t(n);
    }
    written_ += done;
    return done;
}

void WavWriter::close() {
    if (fd_ < 0) return;

    const bool odd = (written_ & 1u) != 0;
    if (odd) {
        const std::byte pad{0};
        (void)write_exact(fd_, &pad, 1);       // RIFF 块按偶数字节对齐
    }

    const uint32_t data_size = uint32_t(std::min<uint64_t>(
        written_, std::numeric_limits<uint32_t>::max()));
    const uint64_t padded = written_ + (odd ? 1u : 0u);
    const uint32_t riff_size = uint32_t(std::min<uint64_t>(
        36 + padded, std::numeric_limits<uint32_t>::max()));

    std::array<std::byte, 8> sizes{};
    put_u32(sizes.data(), riff_size);
    put_u32(sizes.data() + 4, data_size);
    (void)pwrite_exact(fd_, sizes.data(), 4, 4);        // RIFF size @ 4
    (void)pwrite_exact(fd_, sizes.data() + 4, 4, 40);   // data size @ 40

    ::close(fd_);
    fd_ = -1;
}

std::expected<std::vector<std::byte>, WavError> read_all(const std::string& path,
                                                         AudioFormat* format) {
    auto reader = WavReader::open(path);
    if (!reader) return std::unexpected(reader.error());
    if (format) *format = reader->format();

    std::vector<std::byte> out(size_t(reader->data_bytes()));
    size_t done = 0;
    while (done < out.size()) {
        const size_t n = reader->read(std::span<std::byte>(out).subspan(done));
        if (n == 0) break;
        done += n;
    }
    out.resize(done);
    return out;
}

}  // namespace doll::audio
