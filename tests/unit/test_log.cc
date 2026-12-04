// log.h 单测：DOLL_LOG_FILE 开关、行格式（时间戳/pid/who/what/detail）、追加不撕裂。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "log.h"

namespace {

std::string temp_log_path(const char* tag) {
    static std::atomic<int> counter{0};
    return "/tmp/doll-log-" + std::to_string(::getpid()) + "-" + tag + "-" +
           std::to_string(counter.fetch_add(1)) + ".log";
}

std::vector<std::string> read_lines(const std::string& path) {
    std::ifstream in(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    return lines;
}

bool file_exists(const std::string& path) {
    std::ifstream in(path);
    return in.good();
}

// 每个用例自备环境：构造期设/清 DOLL_LOG_FILE，析构期还原并清掉临时文件，避免用例间串味。
struct EnvGuard {
    bool restore = false;
    std::string previous;
    std::string opened;

    void set(const std::string& path) {
        if (const char* old = std::getenv("DOLL_LOG_FILE")) {
            previous = old;
            restore = true;
        }
        ::setenv("DOLL_LOG_FILE", path.c_str(), 1);
        opened = path;
    }
    void clear() {
        if (const char* old = std::getenv("DOLL_LOG_FILE")) {
            previous = old;
            restore = true;
        }
        ::unsetenv("DOLL_LOG_FILE");
    }
    ~EnvGuard() {
        if (!opened.empty()) ::unlink(opened.c_str());
        if (!restore) return;
        if (previous.empty()) ::unsetenv("DOLL_LOG_FILE");
        else ::setenv("DOLL_LOG_FILE", previous.c_str(), 1);
    }
};

}  // namespace

TEST_CASE("log：未设 DOLL_LOG_FILE 时零输出（不建文件）", "[log]") {
    struct Fx {
        EnvGuard env;
        std::string path;
        bool exists_after = true;
    };

    auto build_without_switch = [] {
        auto fx = std::make_unique<Fx>();
        fx->env.clear();
        fx->path = temp_log_path("off");
        return fx;
    };
    auto run_mark_and_markf = [](Fx& fx) {
        doll::log::mark("unit", "silent");
        doll::log::markf("unit", "silent", "n=%d", 1);
        fx.exists_after = file_exists(fx.path);
    };
    auto expect_no_file = [](const Fx& fx) {
        REQUIRE_FALSE(fx.exists_after);
        REQUIRE_FALSE(doll::log::enabled());
    };

    auto fx = build_without_switch();
    run_mark_and_markf(*fx);
    expect_no_file(*fx);
}

TEST_CASE("log：开关打开后按 [log] 行格式写文件，含 pid/who/what/detail", "[log]") {
    struct Fx {
        EnvGuard env;
        std::string path;
        std::vector<std::string> lines;
    };

    auto build_with_switch = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_log_path("format");
        fx->env.set(fx->path);
        return fx;
    };
    auto run_one_markf = [](Fx& fx) {
        doll::log::markf("unit", "probe", "n=%d", 7);
        fx.lines = read_lines(fx.path);
    };
    auto expect_single_well_formed_line = [](const Fx& fx) {
        REQUIRE(fx.lines.size() == 1);
        const std::string& line = fx.lines.front();
        REQUIRE(line.starts_with("[log] "));
        REQUIRE(line.find(" " + std::to_string(::getpid()) + " unit probe n=7") !=
                std::string::npos);
    };

    auto fx = build_with_switch();
    run_one_markf(*fx);
    expect_single_well_formed_line(*fx);
}

TEST_CASE("log：多行追加不撕裂，每行以换行结束", "[log]") {
    struct Fx {
        EnvGuard env;
        std::string path;
        std::vector<std::string> lines;
        std::string raw;
    };

    auto build_with_switch = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_log_path("append");
        fx->env.set(fx->path);
        return fx;
    };
    auto run_many_marks = [](Fx& fx) {
        for (int i = 0; i < 32; ++i) doll::log::markf("unit", "seq", "i=%d", i);
        fx.lines = read_lines(fx.path);
        std::ifstream in(fx.path);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        fx.raw = buffer.str();
    };
    auto expect_all_lines_well_formed = [](const Fx& fx) {
        REQUIRE(fx.lines.size() == 32);
        for (const auto& line : fx.lines) REQUIRE(line.starts_with("[log] "));
        REQUIRE(fx.raw.ends_with("\n"));
    };

    auto fx = build_with_switch();
    run_many_marks(*fx);
    expect_all_lines_well_formed(*fx);
}
