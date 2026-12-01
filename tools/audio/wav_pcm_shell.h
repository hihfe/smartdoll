#pragma once

// ===== wav_pcm_shell.h：PcmShell 的 WAV 文件实现（T3 的无设备壳） =====
// 采集：按 period_frames/sample_rate 节拍从输入 WAV 读一块；EOF 后持续补静音，
//       让 06 的 VAD（kVadSilenceCutNs）能切出最后一句。
// 播放：writei 追加到输出 WAV；析构/close 时回填 RIFF/data 长度。
// 规格校验在构造时完成（16k/mono/16bit PCM）；失败返回 opened() == false。
#include <memory>
#include <string>

#include "ipc.h"
#include "media.h"
#include "stio.h"

namespace doll::audio {

class WavPcmShell final : public PcmShell {
public:
    // dir = kCapture：path 为输入；dir = kPlayback：path 为输出。
    // loop = true：EOF 后补 loop_gap_ms 静音再回卷重放（T3 demo 多轮；默认关闭）。
    WavPcmShell(std::string path, const StreamSpec& spec, bool loop = false,
                uint32_t loop_gap_ms = 1000);
    ~WavPcmShell() override;

    bool opened() const;
    bool wait(int timeout_ms) override;
    int  readi(std::span<std::byte> dst) override;
    int  writei(std::span<const std::byte> src) override;
    void recover(int err) override;

    bool      capture_eof() const;
    uint64_t  captured() const;
    uint64_t  written() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 采集用 in_path、播放用 out_path；按 spec.dir 选一边。gap_ms 为回卷前静音时长。
PcmFactory make_wav_factory(std::string in_path, std::string out_path,
                            uint32_t gap_ms = 5000);

}  // namespace doll::audio
