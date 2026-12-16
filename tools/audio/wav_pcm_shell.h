#pragma once

#include <memory>
#include <string>

#include "ipc.h"
#include "media.h"
#include "stio.h"

namespace doll::audio {

class WavPcmShell final : public PcmShell {
public:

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

PcmFactory make_wav_factory(std::string in_path, std::string out_path,
                            uint32_t gap_ms = 5000);

}
