#pragma once

// ===== relay.h：hub 星型数据面的角色标签（hub 层约定，02 不解释） =====
// v1 的极简形：数据块在 hub ↔ 对话进程之间带 1 字节角色标签（[src] 入站 / [dst] 出站）；
// 05/06 作为叶子只搬运裸负载（hub 按来源角色定去向），避免把 hub 约定渗进设备与 AI 模块。
// 02 只搬运字节；标签的读写只在 hub 与 biz-dialog。字节布局见 doc/plans/plan-t3-dialog.md 4.2。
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

constexpr size_t kTagBytes = 1;

inline bool known_role(uint8_t role) {
    return role >= kRoleHub && role <= kRoleNet;
}

// [role] + payload：对话进程向 hub 发数据前的封装。
inline std::vector<std::byte> tagged(uint8_t role, std::span<const std::byte> payload) {
    std::vector<std::byte> out(kTagBytes + payload.size());
    out[0] = std::byte(role);
    if (!payload.empty())
        std::memcpy(out.data() + kTagBytes, payload.data(), payload.size());
    return out;
}

// 拆标签：合法角色返回 true，payload 指向标签之后。
inline bool split(uint8_t& role, std::span<const std::byte>& payload) {
    if (payload.size() < kTagBytes) return false;
    role = static_cast<uint8_t>(payload[0]);
    payload = payload.subspan(kTagBytes);
    return known_role(role);
}

}  // namespace relay
