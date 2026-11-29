// tests/common：假 PCM 壳（注入缝 PcmFactory 的测试替身）。
// 采集侧 = 测试喂块、readi 出队；播放侧 = writei 落壳、测试读回。
// 失败可各预置一次（负 errno），用于 xrun 自愈路径；wait 由条件变量驱动。
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <vector>

#include "stio.h"

namespace doll::test {

class FakePcmShell final : public PcmShell {
public:
    explicit FakePcmShell(const StreamSpec& spec) : dir_(spec.dir) {}

    // ===== 驱动口（测试线程） =====

    void feed(std::vector<std::byte> block) {          // 采集侧：排入一拍
        {
            std::lock_guard lk(mu_);
            reads_.push_back(std::move(block));
        }
        cv_.notify_all();
    }
    void fail_next_read(int err) { std::lock_guard lk(mu_); next_read_error_ = err; }
    void fail_next_write(int err) { std::lock_guard lk(mu_); next_write_error_ = err; }
    void close() {
        {
            std::lock_guard lk(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    size_t pending_reads() const { std::lock_guard lk(mu_); return reads_.size(); }
    int readi_count() const { return readi_calls_.load(); }

    // ===== 观测口 =====

    std::vector<std::vector<std::byte>> played() const {
        std::lock_guard lk(mu_);
        return played_;
    }
    int recover_count() const { return recover_count_.load(); }
    int last_recover_err() const { return last_recover_err_.load(); }

    // ===== PcmShell =====

    bool wait(int timeout_ms) override {
        std::unique_lock lk(mu_);
        if (dir_ == kPlayback) return true;             // 播放侧恒可写（writei 自阻塞）
        if (closed_) return false;
        return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                            [&] { return closed_ || next_read_error_ != 0 || !reads_.empty(); });
    }
    int readi(std::span<std::byte> out) override {
        readi_calls_.fetch_add(1);
        std::lock_guard lk(mu_);
        if (next_read_error_ != 0) {
            const int err = next_read_error_;
            next_read_error_ = 0;                             // 预置只生效一次
            return err;
        }
        if (reads_.empty()) return 0;
        auto block = std::move(reads_.front());
        reads_.pop_front();
        const size_t copied_bytes = std::min(out.size(), block.size());
        std::memcpy(out.data(), block.data(), copied_bytes);
        return int(copied_bytes);
    }
    int writei(std::span<const std::byte> in) override {
        std::lock_guard lk(mu_);
        if (next_write_error_ != 0) {
            const int err = next_write_error_;
            next_write_error_ = 0;
            return err;
        }
        played_.emplace_back(in.begin(), in.end());
        return int(in.size());
    }
    void recover(int err) override {
        recover_count_.fetch_add(1);
        last_recover_err_.store(err);
    }

private:
    uint8_t dir_;

    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    std::deque<std::vector<std::byte>> reads_;
    std::vector<std::vector<std::byte>> played_;
    int  next_read_error_ = 0;      // 负 errno；0 = 未预置
    int  next_write_error_ = 0;
    bool closed_ = false;
    std::atomic<int> recover_count_{0};
    std::atomic<int> last_recover_err_{0};
    std::atomic<int> readi_calls_{0};
};

}  // namespace doll::test
