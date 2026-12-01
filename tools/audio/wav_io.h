#pragma once

// ===== wav_io.h：PCM16 WAV 读写的唯一落点（T3 对话链路的文件出入口） =====
// 规格见 doc/media.md「WAV 文件规格」：RIFF/WAVE、PCM、16k/mono/16bit、little-endian。
// 不做隐式重采样；不满足规格即返回 kFormat（调用方报错，不猜）。
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "media.h"

namespace doll::audio {

enum class WavError {
    kOpen,       // 打不开 / 建不了
    kFormat,     // 非 PCM16 / 非 16k / 非单声道 / 非 16bit
    kIo,         // 读失败 / 写失败
};

// 流式读者：open 时解析 RIFF 头并校验规格，read 只搬 data 块字节。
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
    // 读至多 dst.size() 字节；返回实际拷贝字节数（0 = EOF）。
    size_t read(std::span<std::byte> dst);
    bool eof() const { return remaining_ == 0; }

private:
    int      fd_ = -1;
    AudioFormat fmt_{};
    uint64_t data_bytes_ = 0;
    uint64_t remaining_ = 0;
};

// 流式写者：构造即写占位 RIFF 头，close/析构时回填真实长度。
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

// 整文件读：测试与冒烟脚本用（内部用 WavReader）。
std::expected<std::vector<std::byte>, WavError> read_all(const std::string& path,
                                                         AudioFormat* format = nullptr);

}  // namespace doll::audio
