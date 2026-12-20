#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "disp.h"

namespace disp {

struct Cqe {
    int64_t  res;
    uint64_t user_data;
};

std::optional<Event> translate(const Cqe&, const OpCtx&, uint64_t now_ns);

size_t late_drop_count(Dispatcher&);
size_t drop_count(Dispatcher&);
size_t blocked_producer_count(Dispatcher&);

}
