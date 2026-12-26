#ifndef DISPLAY_TEXT_SCALE_H
#define DISPLAY_TEXT_SCALE_H

#include <cstdint>
#include <string_view>

#include "settings.h"

namespace display_text {

enum class TextScale : uint8_t {
    kXSmall = 0,
    kSmall = 1,
    kDefault = 2,
    kLarge = 3,
    kXLarge = 4,
};

constexpr const char* kNamespace = "display";
constexpr const char* kKey = "text_scale";

inline const char* Name(TextScale scale) {
    switch (scale) {
        case TextScale::kXSmall:
            return "xsmall";
        case TextScale::kSmall:
            return "small";
        case TextScale::kDefault:
            return "default";
        case TextScale::kLarge:
            return "large";
        case TextScale::kXLarge:
            return "xlarge";
    }
    return "default";
}

inline bool Parse(std::string_view value, TextScale* scale) {
    if (scale == nullptr) {
        return false;
    }
    if (value == "xsmall") {
        *scale = TextScale::kXSmall;
    } else if (value == "small") {
        *scale = TextScale::kSmall;
    } else if (value == "default") {
        *scale = TextScale::kDefault;
    } else if (value == "large") {
        *scale = TextScale::kLarge;
    } else if (value == "xlarge") {
        *scale = TextScale::kXLarge;
    } else {
        return false;
    }
    return true;
}

inline TextScale Load() {
    Settings settings(kNamespace, false);
    TextScale scale = TextScale::kDefault;
    Parse(settings.GetString(kKey, "default"), &scale);
    return scale;
}

inline void Store(TextScale scale) {
    Settings settings(kNamespace, true);
    settings.SetString(kKey, Name(scale));
}

}  // namespace display_text

#endif  // DISPLAY_TEXT_SCALE_H
