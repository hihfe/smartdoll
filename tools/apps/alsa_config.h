#pragma once

#include <string>
#include <string_view>

namespace doll::app {

std::string alsa_control_device(std::string_view pcm, std::string_view fallback);

}
