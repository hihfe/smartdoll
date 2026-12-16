#pragma once

#include <cstdint>
#include <type_traits>

struct AudioFormat {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t period_frames;
};

struct VoiceMeta {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t sequence;
    uint8_t  is_final;
};

struct VoiceBlockHeader {
    uint32_t  peer;
    VoiceMeta meta;
    uint32_t  pcm_len;
};
static_assert(std::is_trivially_copyable_v<VoiceBlockHeader>,
              "media: VoiceBlockHeader 必须可按字节 memcpy（共享内存线格式）");

constexpr uint32_t kKindVoicePcm = 1;

constexpr uint8_t kQosCritical = 1;
constexpr uint8_t kQosRealtime = 2;
