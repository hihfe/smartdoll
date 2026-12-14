#pragma once

// tests/common：05 事务/事件设备假壳——经 DeviceShell 注入缝驱动，不依赖硬件。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

#include "txio.h"

namespace doll::test {

class FakeDeviceShell final : public DeviceShell {
public:
    int sample(uint32_t channel, double& value) override {
        sample_calls.fetch_add(1, std::memory_order_relaxed);
        last_channel.store(channel, std::memory_order_relaxed);
        {
            std::unique_lock lk(mu_);
            sample_entered_ = true;
            cv_.notify_all();
            cv_.wait(lk, [&] { return !block_sample_; });
        }
        const int rc = sample_rc.load(std::memory_order_relaxed);
        if (rc < 0) return rc;
        value = sample_value.load(std::memory_order_relaxed);
        return rc;
    }

    int command(uint32_t action, double arg) override {
        command_calls.fetch_add(1, std::memory_order_relaxed);
        last_action.store(action, std::memory_order_relaxed);
        last_arg.store(arg, std::memory_order_relaxed);
        {
            std::unique_lock lk(mu_);
            command_entered_ = true;
            cv_.notify_all();
            cv_.wait(lk, [&] { return !block_command_; });
        }
        return command_rc.load(std::memory_order_relaxed);
    }

    int poll_event(uint32_t& code) override {
        poll_calls.fetch_add(1, std::memory_order_relaxed);
        const int rc = event_rc.load(std::memory_order_relaxed);
        if (rc > 0) code = event_code.load(std::memory_order_relaxed);
        return rc;
    }

    void block_next_sample() {
        std::lock_guard lk(mu_);
        block_sample_ = true;
        sample_entered_ = false;
    }
    bool wait_sample_entered(std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return sample_entered_; });
    }
    void unblock_sample() {
        std::lock_guard lk(mu_);
        block_sample_ = false;
        cv_.notify_all();
    }

    void block_next_command() {
        std::lock_guard lk(mu_);
        block_command_ = true;
        command_entered_ = false;
    }
    bool wait_command_entered(std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return command_entered_; });
    }
    void unblock_command() {
        std::lock_guard lk(mu_);
        block_command_ = false;
        cv_.notify_all();
    }

    std::atomic<int> sample_rc{0};
    std::atomic<int> command_rc{0};
    std::atomic<int> event_rc{0};
    std::atomic<double> sample_value{0};
    std::atomic<uint32_t> event_code{0};
    std::atomic<uint32_t> last_channel{0};
    std::atomic<uint32_t> last_action{0};
    std::atomic<double> last_arg{0};
    std::atomic<int> sample_calls{0};
    std::atomic<int> command_calls{0};
    std::atomic<int> poll_calls{0};

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool block_sample_ = false;
    bool sample_entered_ = false;
    bool block_command_ = false;
    bool command_entered_ = false;
};

inline DeviceFactory fake_factory(std::shared_ptr<FakeDeviceShell> shell) {
    return [shell](const DeviceSpec&) -> DeviceShellPtr { return shell; };
}

}  // namespace doll::test
