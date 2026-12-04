#pragma once

#include <array>
#include <string>
#include <string_view>

namespace sparkbot {

struct OttoAnimation {
    const char* id;
    const char* name;
};

inline constexpr std::array<OttoAnimation, 21> kOttoAnimations = {{
    {"neutral", "待机"},     {"happy", "开心"},     {"laughing", "大笑"}, {"funny", "搞怪"},
    {"sad", "难过"},         {"angry", "生气"},     {"crying", "哭泣"},   {"loving", "爱心"},
    {"embarrassed", "害羞"}, {"surprised", "惊讶"}, {"shocked", "震惊"},  {"thinking", "思考"},
    {"winking", "眨眼"},     {"cool", "耍酷"},      {"relaxed", "放松"},  {"delicious", "美味"},
    {"kissy", "亲亲"},       {"confident", "自信"}, {"sleepy", "困倦"},   {"silly", "傻笑"},
    {"confused", "困惑"},
}};

// Only these 42 asset IDs and their Chinese commands are accepted; never a file path.
inline std::string ResolveOttoAnimation(std::string_view command) {
    for (const auto& animation : kOttoAnimations) {
        if (command == animation.id || command == std::string("浅色") + animation.name ||
            command == animation.name) {
            return animation.id;
        }
        const std::string dark_id = std::string("dark_") + animation.id;
        if (command == dark_id || command == std::string("深色") + animation.name) {
            return dark_id;
        }
    }
    return {};
}

}  // namespace sparkbot
