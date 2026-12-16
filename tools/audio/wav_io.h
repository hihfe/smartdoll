#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "media.h"

namespace doll::audio {

enum class WavError {
    kOpen,
    kFormat,
    kIo,
};

class WavReader {
public:
    WavReader() = default;
    ~WavReader();
    WavReader(WavReader&&) noexcept;
    WavReader& operator=(WavReader&&) noexcept;
    WavReader(const WavReader&) = delete;
    WavReader& operator=(const WavReader&) = delete;

    static std::expected<WavReader, WavError> open(const std::string& path);

    const AudioFormat& format() const { return fmt_; }
    uint64_t data_bytes() const { return data_bytes_; }

    size_t read(std::span<std::byte> dst);
    bool eof() const { return remaining_ == 0; }

private:
    int      fd_ = -1;
    AudioFormat fmt_{};
    uint64_t data_bytes_ = 0;
    uint64_t remaining_ = 0;
};

class WavWriter {
public:
    WavWriter() = default;
    ~WavWriter();
    WavWriter(WavWriter&&) noexcept;
    WavWriter& operator=(WavWriter&&) noexcept;
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    static std::expected<WavWriter, WavError> open(const std::string& path, AudioFormat fmt);

    size_t write(std::span<const std::byte> bytes);
    void close();
    bool opened() const { return fd_ >= 0; }
    uint64_t written() const { return written_; }

private:
    int        fd_ = -1;
    AudioFormat fmt_{};
    uint64_t   written_ = 0;
};

std::expected<std::vector<std::byte>, WavError> read_all(const std::string& path,
                                                         AudioFormat* format = nullptr);

}
