#ifndef STUDY_M1_DEVICE_CONFIG_H
#define STUDY_M1_DEVICE_CONFIG_H

#include "m1_device_core.h"
#include "settings.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace study_m1 {

constexpr char kEnvironmentNvsKey[] = "env";
constexpr char kDevOriginNvsKey[] = "dev_origin";
constexpr char kProdOriginNvsKey[] = "prod_origin";
constexpr char kDevDeviceIdNvsKey[] = "dev_device_id";
constexpr char kProdDeviceIdNvsKey[] = "prod_device_id";
constexpr char kDevTokenNvsKey[] = "dev_token";
constexpr char kProdTokenNvsKey[] = "prod_token";
constexpr char kCacheEnvironmentNvsKey[] = "cache_env";

constexpr bool IsValidEnvironmentNvsKey(const char* key) {
    std::size_t length = 0;
    while (key[length] != '\0') {
        ++length;
    }
    return length > 0 && length <= 15;
}

static_assert(IsValidEnvironmentNvsKey(kEnvironmentNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kDevOriginNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kProdOriginNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kDevDeviceIdNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kProdDeviceIdNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kDevTokenNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kProdTokenNvsKey), "NVS key exceeds 15 bytes");
static_assert(IsValidEnvironmentNvsKey(kCacheEnvironmentNvsKey), "NVS key exceeds 15 bytes");

struct DeviceConfig {
    std::string agent_origin;
    std::string device_id;
    std::string device_token;
};

inline bool IsSafeHeaderValue(std::string_view value) {
    for (unsigned char character : value) {
        if (character <= 0x20 || character >= 0x7f) {
            return false;
        }
    }
    return true;
}

inline bool NormalizeAgentOrigin(const std::string& input, std::string* out) {
    if (out == nullptr) {
        return false;
    }
    std::string origin = input;
    while (!origin.empty() && origin.back() == '/') {
        origin.pop_back();
    }
    const size_t scheme_length = origin.rfind("https://", 0) == 0  ? 8
                                 : origin.rfind("http://", 0) == 0 ? 7
                                                                   : 0;
    bool valid_authority = scheme_length > 0 && origin.size() > scheme_length;
    for (size_t i = scheme_length; valid_authority && i < origin.size(); ++i) {
        const unsigned char value = static_cast<unsigned char>(origin[i]);
        if (value <= 0x20 || value >= 0x7f || value == '/' || value == '?' || value == '#' ||
            value == '@' || value == '\\') {
            valid_authority = false;
        }
    }
    if (origin.size() > 256 || !valid_authority) {
        return false;
    }
    *out = std::move(origin);
    return true;
}

inline bool DeviceCredentialsValid(std::string_view device_id, std::string_view device_token) {
    return !device_id.empty() && device_id.size() <= 128 && !device_token.empty() &&
           device_token.size() <= 1024 && IsSafeHeaderValue(device_id) &&
           IsSafeHeaderValue(device_token);
}

inline const char* OriginNvsKey(DeploymentEnvironment environment) {
    return environment == DeploymentEnvironment::kDev ? kDevOriginNvsKey : kProdOriginNvsKey;
}

inline const char* DeviceIdNvsKey(DeploymentEnvironment environment) {
    return environment == DeploymentEnvironment::kDev ? kDevDeviceIdNvsKey : kProdDeviceIdNvsKey;
}

inline const char* DeviceTokenNvsKey(DeploymentEnvironment environment) {
    return environment == DeploymentEnvironment::kDev ? kDevTokenNvsKey : kProdTokenNvsKey;
}

inline std::string ConfiguredAgentOrigin(DeploymentEnvironment environment) {
    if (environment == DeploymentEnvironment::kDev) {
#ifdef CONFIG_STUDY_M1_DEV_AGENT_ORIGIN
        return CONFIG_STUDY_M1_DEV_AGENT_ORIGIN;
#else
        return {};
#endif
    }
#ifdef CONFIG_STUDY_M1_AGENT_ORIGIN
    return CONFIG_STUDY_M1_AGENT_ORIGIN;
#else
    return {};
#endif
}

inline void SyncConfiguredAgentOrigin(Settings& settings, DeploymentEnvironment environment) {
    std::string configured = ConfiguredAgentOrigin(environment);
    if (configured.empty()) {
        return;
    }
    std::string normalized;
    if (!NormalizeAgentOrigin(configured, &normalized)) {
        return;
    }
    if (settings.GetString(OriginNvsKey(environment), "") != normalized) {
        settings.SetString(OriginNvsKey(environment), normalized);
    }
}

// The active profile is captured during boot and remains immutable until the
// next restart. Persisting a different env value must not make a running
// worker mix old caches with new-environment credentials.
inline DeploymentEnvironment& RuntimeEnvironmentStorage() {
    static DeploymentEnvironment environment = DeploymentEnvironment::kProd;
    return environment;
}

// Runs once before OTA, networking or StudyController startup. The first boot
// with environment support migrates the old single-environment credential
// keys into the prod profile; otherwise cache_env is left absent so startup
// fails closed and discards state from an unknown environment.
inline void InitializeDeviceProfiles() {
#if CONFIG_STUDY_M1_ENV_SWITCH
    DeploymentEnvironment current = DeploymentEnvironment::kProd;
    {
        Settings settings("study_m1", true);

        const std::string raw_environment = settings.GetString(kEnvironmentNvsKey, "");
        const std::string raw_cache_environment = settings.GetString(kCacheEnvironmentNvsKey, "");
        const bool environment_valid = ParseDeploymentEnvironment(raw_environment, &current);
        if (!environment_valid) {
            current = DeploymentEnvironment::kProd;
            settings.SetString(
                kEnvironmentNvsKey,
                std::string(DeploymentEnvironmentName(DeploymentEnvironment::kProd)));
            if (!raw_environment.empty() || !raw_cache_environment.empty()) {
                // An invalid explicit marker must never preserve possible cache data.
                settings.EraseKey(kCacheEnvironmentNvsKey);
            } else {
                // First boot after upgrading the previous single-environment
                // firmware: its cache belongs to prod and can be kept.
                settings.SetString(
                    kCacheEnvironmentNvsKey,
                    std::string(DeploymentEnvironmentName(DeploymentEnvironment::kProd)));
            }
        }

        SyncConfiguredAgentOrigin(settings, DeploymentEnvironment::kDev);
        SyncConfiguredAgentOrigin(settings, DeploymentEnvironment::kProd);

        const std::string legacy_origin = settings.GetString("agent_origin", "");
        std::string prod_origin = settings.GetString(kProdOriginNvsKey, "");
        std::string normalized_origin;
        if (!NormalizeAgentOrigin(prod_origin, &normalized_origin)) {
            if (NormalizeAgentOrigin(legacy_origin, &normalized_origin)) {
                settings.SetString(kProdOriginNvsKey, normalized_origin);
                prod_origin = normalized_origin;
            }
        }
        if (!prod_origin.empty()) {
            settings.EraseKey("agent_origin");
        }

        const std::string legacy_device_id = settings.GetString("device_id", "");
        const std::string legacy_device_token = settings.GetString("device_token", "");
        const std::string prod_device_id = settings.GetString(kProdDeviceIdNvsKey, "");
        const std::string prod_device_token = settings.GetString(kProdTokenNvsKey, "");
        if (DeviceCredentialsValid(legacy_device_id, legacy_device_token) &&
            !DeviceCredentialsValid(prod_device_id, prod_device_token)) {
            settings.SetString(kProdDeviceIdNvsKey, legacy_device_id);
            settings.SetString(kProdTokenNvsKey, legacy_device_token);
        }
        if (!legacy_device_id.empty()) {
            settings.EraseKey("device_id");
        }
        if (!legacy_device_token.empty()) {
            settings.EraseKey("device_token");
        }
    }
    RuntimeEnvironmentStorage() = current;
#endif
}

inline DeploymentEnvironment CurrentEnvironment() {
#if CONFIG_STUDY_M1_ENV_SWITCH
    return RuntimeEnvironmentStorage();
#endif
    return DeploymentEnvironment::kProd;
}

inline bool ResolveAgentOrigin(DeploymentEnvironment environment, std::string* out,
                               std::string* error = nullptr) {
    if (out == nullptr) {
        return false;
    }
    std::string configured = ConfiguredAgentOrigin(environment);
    if (!configured.empty()) {
        std::string normalized;
        if (!NormalizeAgentOrigin(configured, &normalized)) {
            if (error != nullptr) {
                *error = "invalid configured agent origin";
            }
            return false;
        }
        *out = std::move(normalized);
        return true;
    }

    Settings settings("study_m1", false);
    std::string saved;
    if (!NormalizeAgentOrigin(settings.GetString(OriginNvsKey(environment), ""), &saved)) {
        if (error != nullptr) {
            *error = std::string("invalid ") + std::string(DeploymentEnvironmentName(environment)) +
                     " agent origin";
        }
        return false;
    }
    *out = std::move(saved);
    return true;
}

inline bool LoadAgentOrigin(std::string* out, std::string* error = nullptr) {
    if (out == nullptr) {
        return false;
    }
#if CONFIG_STUDY_M1_ENV_SWITCH
    return ResolveAgentOrigin(CurrentEnvironment(), out, error);
#else
    std::string configured;
#ifdef CONFIG_STUDY_M1_AGENT_ORIGIN
    configured = CONFIG_STUDY_M1_AGENT_ORIGIN;
#endif
    if (!configured.empty()) {
        std::string normalized_configured;
        if (!NormalizeAgentOrigin(configured, &normalized_configured)) {
            if (error != nullptr) {
                *error = "invalid configured agent origin";
            }
            return false;
        }
        Settings settings("study_m1", true);
        std::string saved;
        const bool saved_valid =
            NormalizeAgentOrigin(settings.GetString("agent_origin", ""), &saved);
        if (!saved_valid || saved != normalized_configured) {
            settings.SetString("agent_origin", normalized_configured);
        }
        *out = std::move(normalized_configured);
        return true;
    }

    Settings settings("study_m1", false);
    if (!NormalizeAgentOrigin(settings.GetString("agent_origin", ""), out)) {
        if (error != nullptr) {
            *error = "invalid agent origin";
        }
        return false;
    }
    return true;
#endif
}

// NVS namespace "study_m1" is the provisioning boundary for the thin M1
// terminal. Tokens stay in RAM only for the duration of a request and must
// never be logged or persisted into generated images.
inline bool LoadDeviceConfig(DeviceConfig* out, std::string* error = nullptr) {
    if (out == nullptr) {
        return false;
    }
    DeviceConfig loaded;
    std::string origin;
    if (!LoadAgentOrigin(&origin, error)) {
        if (error != nullptr && error->empty()) {
            *error = "invalid agent origin";
        }
        return false;
    }
    loaded.agent_origin = std::move(origin);

    Settings settings("study_m1", false);
#if CONFIG_STUDY_M1_ENV_SWITCH
    const DeploymentEnvironment environment = CurrentEnvironment();
    loaded.device_id = settings.GetString(DeviceIdNvsKey(environment), "");
    loaded.device_token = settings.GetString(DeviceTokenNvsKey(environment), "");
#else
    loaded.device_id = settings.GetString("device_id", "");
    loaded.device_token = settings.GetString("device_token", "");
#endif
    if (!DeviceCredentialsValid(loaded.device_id, loaded.device_token)) {
        if (error != nullptr) {
            *error = "missing or invalid device credentials";
        }
        return false;
    }
    *out = std::move(loaded);
    return true;
}

inline bool SaveCurrentEnvironmentCredentials(std::string_view device_id,
                                              std::string_view device_token,
                                              std::string* error = nullptr) {
    if (!DeviceCredentialsValid(device_id, device_token)) {
        if (error != nullptr) {
            *error = "invalid device credentials";
        }
        return false;
    }
    Settings settings("study_m1", true);
#if CONFIG_STUDY_M1_ENV_SWITCH
    const DeploymentEnvironment environment = CurrentEnvironment();
    settings.SetString(DeviceIdNvsKey(environment), std::string(device_id));
    settings.SetString(DeviceTokenNvsKey(environment), std::string(device_token));
#else
    settings.SetString("device_id", std::string(device_id));
    settings.SetString("device_token", std::string(device_token));
#endif
    return true;
}

inline void ClearCurrentEnvironmentCredentials() {
    Settings settings("study_m1", true);
#if CONFIG_STUDY_M1_ENV_SWITCH
    const DeploymentEnvironment environment = CurrentEnvironment();
    settings.EraseKey(DeviceIdNvsKey(environment));
    settings.EraseKey(DeviceTokenNvsKey(environment));
#else
    settings.EraseKey("device_id");
    settings.EraseKey("device_token");
#endif
}

#if CONFIG_STUDY_M1_ENV_SWITCH
inline bool IsCacheEnvironmentCurrent(DeploymentEnvironment environment) {
    Settings settings("study_m1", false);
    return study_m1::CacheEnvironmentMatches(settings.GetString(kCacheEnvironmentNvsKey, ""),
                                             environment);
}

inline bool SaveCacheEnvironment(DeploymentEnvironment environment) {
    Settings settings("study_m1", true);
    settings.SetString(kCacheEnvironmentNvsKey,
                       std::string(DeploymentEnvironmentName(environment)));
    return true;
}

inline bool SetDeploymentEnvironment(DeploymentEnvironment environment, bool* changed = nullptr,
                                     std::string* error = nullptr) {
    const DeploymentEnvironment current = CurrentEnvironment();
    if (environment == current) {
        if (changed != nullptr) {
            *changed = false;
        }
        return true;
    }
    std::string origin;
    if (!ResolveAgentOrigin(environment, &origin, error)) {
        return false;
    }
    Settings settings("study_m1", true);
    settings.SetString(kEnvironmentNvsKey, std::string(DeploymentEnvironmentName(environment)));
    // Do not update RuntimeEnvironmentStorage here. The current boot keeps its
    // original profile until restart, after the next-boot cache revocation.
    if (changed != nullptr) {
        *changed = true;
    }
    return true;
}
#endif

}  // namespace study_m1

#endif  // STUDY_M1_DEVICE_CONFIG_H
