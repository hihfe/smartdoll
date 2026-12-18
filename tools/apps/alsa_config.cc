#include "alsa_config.h"

#include <cctype>

namespace doll::app {
namespace {

constexpr std::string_view kCardPrefix = "CARD=";

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
        text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);
    return text;
}

std::string_view parse_card_id(std::string_view pcm) {
    const size_t at = pcm.find(kCardPrefix);
    if (at == std::string_view::npos) return {};
    const size_t begin = at + kCardPrefix.size();
    const size_t comma = pcm.find(',', begin);
    const size_t end = comma == std::string_view::npos ? pcm.size() : comma;
    return trim(pcm.substr(begin, end - begin));
}

std::string_view parse_numeric_index(std::string_view pcm) {
    const bool numeric_device = pcm.starts_with("hw:") || pcm.starts_with("plughw:");
    if (!numeric_device) return {};
    const size_t begin = pcm.find(':') + 1;
    const size_t comma = pcm.find(',', begin);
    const size_t end = comma == std::string_view::npos ? pcm.size() : comma;
    const std::string_view index = trim(pcm.substr(begin, end - begin));
    if (index.empty()) return {};
    for (const char c : index)
        if (!std::isdigit(static_cast<unsigned char>(c))) return {};
    return index;
}

}

std::string alsa_control_device(std::string_view pcm, std::string_view fallback) {
    const std::string_view card = parse_card_id(pcm);
    if (!card.empty()) return "CARD=" + std::string(card);
    const std::string_view index = parse_numeric_index(pcm);
    if (!index.empty()) return "hw:" + std::string(index);
    return std::string(fallback);
}

}
