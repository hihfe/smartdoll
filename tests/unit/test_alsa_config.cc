#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

#include "alsa_config.h"

namespace {

constexpr const char* kDefaultCard = "hw:0";
constexpr const char* kFallbackControl = "CARD=AP0316";
constexpr const char* kUsbPcm = "plughw:CARD=AP0316,DEV=0";
constexpr const char* kUsbControl = "CARD=AP0316";
constexpr const char* kHwPcm = "hw:1,0";
constexpr const char* kHwControl = "hw:1";
constexpr const char* kPlughwPcm = "plughw:2,0";
constexpr const char* kPlughwControl = "hw:2";
constexpr const char* kDefaultPcm = "default";
constexpr const char* kVirtualPcm = "file:/tmp/out.raw";
constexpr const char* kEmptyCardPcm = "plughw:CARD=,DEV=0";
constexpr const char* kMissingIndexPcm = "hw:";
constexpr const char* kMalformedIndexPcm = "hw:1x";
constexpr const char* kPaddedCardPcm = "plughw:CARD= AP0316 ,DEV=0";

}

TEST_CASE("stio：USB plughw 的 CARD= 解析为 mixer 控制设备", "[stio]") {
    struct Fx {
        std::string control;
    };

    auto build_usb_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_parse_control_device = [](Fx& fx) {
        fx.control = doll::app::alsa_control_device(kUsbPcm, kDefaultCard);
    };
    auto expect_card_control = [](const Fx& fx) {
        REQUIRE(fx.control == kUsbControl);
    };

    auto fx = build_usb_pcm();
    run_parse_control_device(*fx);
    expect_card_control(*fx);
}

TEST_CASE("stio：hw/plughw 数字卡号保留为 hw:N", "[stio]") {
    struct Fx {
        std::string hw_control;
        std::string plughw_control;
    };

    auto build_numeric_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_parse_numeric_cards = [](Fx& fx) {
        fx.hw_control = doll::app::alsa_control_device(kHwPcm, kDefaultCard);
        fx.plughw_control = doll::app::alsa_control_device(kPlughwPcm, kDefaultCard);
    };
    auto expect_numeric_cards = [](const Fx& fx) {
        REQUIRE(fx.hw_control == kHwControl);
        REQUIRE(fx.plughw_control == kPlughwControl);
    };

    auto fx = build_numeric_pcm();
    run_parse_numeric_cards(*fx);
    expect_numeric_cards(*fx);
}

TEST_CASE("stio：无卡号 PCM 名回退默认 mixer 设备", "[stio]") {
    struct Fx {
        std::string default_control;
        std::string virtual_control;
    };

    auto build_nameless_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_parse_fallback = [](Fx& fx) {
        fx.default_control = doll::app::alsa_control_device(kDefaultPcm, kDefaultCard);
        fx.virtual_control = doll::app::alsa_control_device(kVirtualPcm, kFallbackControl);
    };
    auto expect_fallback = [](const Fx& fx) {
        REQUIRE(fx.default_control == kDefaultCard);
        REQUIRE(fx.virtual_control == kFallbackControl);
    };

    auto fx = build_nameless_pcm();
    run_parse_fallback(*fx);
    expect_fallback(*fx);
}

TEST_CASE("stio：空卡号或畸形 hw 卡号回退默认 mixer 设备", "[stio]") {
    struct Fx {
        std::string empty_card;
        std::string missing_index;
        std::string malformed_index;
    };

    auto build_malformed_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_parse_malformed = [](Fx& fx) {
        fx.empty_card = doll::app::alsa_control_device(kEmptyCardPcm, kDefaultCard);
        fx.missing_index = doll::app::alsa_control_device(kMissingIndexPcm, kDefaultCard);
        fx.malformed_index = doll::app::alsa_control_device(kMalformedIndexPcm, kDefaultCard);
    };
    auto expect_malformed_fallback = [](const Fx& fx) {
        REQUIRE(fx.empty_card == kDefaultCard);
        REQUIRE(fx.missing_index == kDefaultCard);
        REQUIRE(fx.malformed_index == kDefaultCard);
    };

    auto fx = build_malformed_pcm();
    run_parse_malformed(*fx);
    expect_malformed_fallback(*fx);
}

TEST_CASE("stio：CARD= 前后空白裁剪后仍解析为控制设备", "[stio]") {
    struct Fx {
        std::string control;
    };

    auto build_padded_card_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_parse_padded_card = [](Fx& fx) {
        fx.control = doll::app::alsa_control_device(kPaddedCardPcm, kDefaultCard);
    };
    auto expect_trimmed_card = [](const Fx& fx) {
        REQUIRE(fx.control == kUsbControl);
    };

    auto fx = build_padded_card_pcm();
    run_parse_padded_card(*fx);
    expect_trimmed_card(*fx);
}
