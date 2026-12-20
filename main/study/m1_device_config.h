#ifndef STUDY_M1_DEVICE_CONFIG_H
#define STUDY_M1_DEVICE_CONFIG_H

#include "settings.h"

#include <string>
#include <utility>

namespace study_m1 {

struct DeviceConfig {
    std::string agent_origin;
    std::string device_id;
    std::string device_token;
};

inline bool IsSafeHeaderValue(const std::string& value) {
    for (unsigned char character : value) {
        if (character <= 0x20 || character >= 0x7f) {
            return false;
        }
    }
    return true;
}

// NVS namespace "study_m1" is the provisioning boundary for the thin M1
// terminal. Tokens stay in RAM only for the duration of a request and must
// never be logged or persisted into generated images.
inline bool LoadDeviceConfig(DeviceConfig* out, std::string* error = nullptr) {
    if (out == nullptr) {
        return false;
    }
    Settings settings("study_m1", false);
    DeviceConfig loaded;
    loaded.agent_origin = settings.GetString("agent_origin", "");
    loaded.device_id = settings.GetString("device_id", "");
    loaded.device_token = settings.GetString("device_token", "");
    while (!loaded.agent_origin.empty() && loaded.agent_origin.back() == '/') {
        loaded.agent_origin.pop_back();
    }
    const size_t scheme_length = loaded.agent_origin.rfind("https://", 0) == 0  ? 8
                                 : loaded.agent_origin.rfind("http://", 0) == 0 ? 7
                                                                                : 0;
    bool valid_authority = scheme_length > 0 && loaded.agent_origin.size() > scheme_length;
    for (size_t i = scheme_length; valid_authority && i < loaded.agent_origin.size(); ++i) {
        const unsigned char value = static_cast<unsigned char>(loaded.agent_origin[i]);
        if (value <= 0x20 || value >= 0x7f || value == '/' || value == '?' || value == '#' ||
            value == '@' || value == '\\') {
            valid_authority = false;
        }
    }
    if (loaded.agent_origin.size() > 256 || !valid_authority) {
        if (error != nullptr) {
            *error = "invalid agent origin";
        }
        return false;
    }
    if (loaded.device_id.empty() || loaded.device_id.size() > 128 || loaded.device_token.empty() ||
        loaded.device_token.size() > 1024 || !IsSafeHeaderValue(loaded.device_id) ||
        !IsSafeHeaderValue(loaded.device_token)) {
        if (error != nullptr) {
            *error = "missing or invalid device credentials";
        }
        return false;
    }
    *out = std::move(loaded);
    return true;
}

}  // namespace study_m1

#endif  // STUDY_M1_DEVICE_CONFIG_H
