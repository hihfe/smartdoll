#pragma once

#include <optional>
#include <string>

#include "disp.h"

namespace doll::app {

std::optional<std::string> encode_stio_event(const Event& ev);

}
