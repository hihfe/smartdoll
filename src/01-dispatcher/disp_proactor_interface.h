#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "disp.h"

namespace disp::detail {

struct Completion {
    int64_t res;
    OpCtx*  op;
    bool    silent = false;
};

class Proactor {
public:
    virtual ~Proactor() = default;
    virtual bool   arm(OpCtx& op) = 0;
    virtual size_t wait(std::vector<Completion>& out) = 0;
    virtual size_t cancel_fd(int fd, std::vector<Completion>& out) {
        (void)fd;
        (void)out;
        return 0;
    }
    virtual const char* name() const = 0;
};

std::unique_ptr<Proactor> make_uring();
std::unique_ptr<Proactor> make_epoll();

}
