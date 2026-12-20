#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace relay {

constexpr uint8_t kRoleHub  = 1;
constexpr uint8_t kRoleStio = 2;
constexpr uint8_t kRoleAi   = 3;
constexpr uint8_t kRoleDlg  = 4;
constexpr uint8_t kRoleNet  = 5;
constexpr uint8_t kRoleTxio = 6;
constexpr uint8_t kRoleBionic = 7;

constexpr size_t kTagBytes = 1;

inline bool known_role(uint8_t role) {
    return role >= kRoleHub && role <= kRoleBionic;
}

inline std::vector<std::byte> tagged(uint8_t role, std::span<const std::byte> payload) {
    std::vector<std::byte> out(kTagBytes + payload.size());
    out[0] = std::byte(role);
    if (!payload.empty())
        std::memcpy(out.data() + kTagBytes, payload.data(), payload.size());
    return out;
}

inline bool split(uint8_t& role, std::span<const std::byte>& payload) {
    if (payload.size() < kTagBytes) return false;
    role = static_cast<uint8_t>(payload[0]);
    payload = payload.subspan(kTagBytes);
    return known_role(role);
}

}
