#pragma once

#include <string>

#include "ai.h"

namespace doll::app {

struct AsrPick {
    SherpaAsrConfig cfg;
    std::string     error;
};

struct TtsPick {
    SherpaTtsConfig cfg;
    std::string     error;
};

struct KwsPick {
    SherpaKwsConfig cfg;
    std::string     error;
};

AsrPick pick_asr(const std::string& dir, const std::string& model_type);
TtsPick pick_tts(const std::string& dir);

KwsPick pick_kws(const std::string& dir, const std::string& keywords_file,
                 const std::string& keywords_buf = "");

}
