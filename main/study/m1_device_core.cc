#include "m1_device_core.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <iomanip>
#include <random>
#include <sstream>

#ifdef ESP_PLATFORM
#include <esp_partition.h>
#include <esp_random.h>
#include <nvs.h>
#include <nvs_flash.h>
#endif

namespace study_m1 {
namespace {

constexpr std::string_view kEventStoreKey = "events";
constexpr std::string_view kPageStoreKey = "page";
constexpr std::string_view kEpochStoreKey = "epoch";
constexpr size_t kSha256Bytes = 32;

bool IsAsciiAlphaNum(char value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9');
}

bool IsNameChar(char value) {
    return IsAsciiAlphaNum(value) || value == '_' || value == '-' || value == '.';
}

std::string HexNonce() {
    uint64_t value = 0;
#ifdef ESP_PLATFORM
    value = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
#else
    std::random_device random;
    value = (static_cast<uint64_t>(random()) << 32) | random();
#endif
    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << value;
    return stream.str();
}

std::string NormalizeHeader(std::string_view value) {
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) {
        return {};
    }
    const size_t end = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(begin, end - begin + 1));
}

std::string NormalizeToken(std::string_view value) {
    std::string normalized = NormalizeHeader(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](char value) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
    });
    return normalized;
}

void SetError(std::string* error, const char* message) {
    if (error != nullptr) {
        *error = message;
    }
}

uint32_t Rotr(uint32_t value, uint32_t bits) { return (value >> bits) | (value << (32 - bits)); }

void Sha256Transform(std::array<uint32_t, 8>* state, const uint8_t block[64]) {
    static constexpr std::array<uint32_t, 64> kRound = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    std::array<uint32_t, 64> words{};
    for (size_t index = 0; index < 16; ++index) {
        const size_t offset = index * 4;
        words[index] = (static_cast<uint32_t>(block[offset]) << 24) |
                       (static_cast<uint32_t>(block[offset + 1]) << 16) |
                       (static_cast<uint32_t>(block[offset + 2]) << 8) |
                       static_cast<uint32_t>(block[offset + 3]);
    }
    for (size_t index = 16; index < words.size(); ++index) {
        const uint32_t s0 =
            Rotr(words[index - 15], 7) ^ Rotr(words[index - 15], 18) ^ (words[index - 15] >> 3);
        const uint32_t s1 =
            Rotr(words[index - 2], 17) ^ Rotr(words[index - 2], 19) ^ (words[index - 2] >> 10);
        words[index] = words[index - 16] + s0 + words[index - 7] + s1;
    }
    uint32_t a = (*state)[0];
    uint32_t b = (*state)[1];
    uint32_t c = (*state)[2];
    uint32_t d = (*state)[3];
    uint32_t e = (*state)[4];
    uint32_t f = (*state)[5];
    uint32_t g = (*state)[6];
    uint32_t h = (*state)[7];
    for (size_t index = 0; index < words.size(); ++index) {
        const uint32_t s1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
        const uint32_t choice = (e & f) ^ (~e & g);
        const uint32_t temp1 = h + s1 + choice + kRound[index] + words[index];
        const uint32_t s0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    (*state)[0] += a;
    (*state)[1] += b;
    (*state)[2] += c;
    (*state)[3] += d;
    (*state)[4] += e;
    (*state)[5] += f;
    (*state)[6] += g;
    (*state)[7] += h;
}

std::string Sha256Raw(std::string_view data) {
    std::array<uint32_t, 8> state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    size_t offset = 0;
    while (data.size() - offset >= 64) {
        Sha256Transform(&state, reinterpret_cast<const uint8_t*>(data.data() + offset));
        offset += 64;
    }
    uint8_t tail[128] = {};
    const size_t remaining = data.size() - offset;
    if (remaining != 0) {
        std::memcpy(tail, data.data() + offset, remaining);
    }
    tail[remaining] = 0x80;
    const size_t tail_size = remaining < 56 ? 64 : 128;
    const uint64_t bit_length = static_cast<uint64_t>(data.size()) * 8;
    for (size_t index = 0; index < 8; ++index) {
        tail[tail_size - 1 - index] = static_cast<uint8_t>(bit_length >> (index * 8));
    }
    Sha256Transform(&state, tail);
    if (tail_size == 128) {
        Sha256Transform(&state, tail + 64);
    }
    std::string raw(kSha256Bytes, '\0');
    for (size_t index = 0; index < state.size(); ++index) {
        raw[index * 4] = static_cast<char>(state[index] >> 24);
        raw[index * 4 + 1] = static_cast<char>(state[index] >> 16);
        raw[index * 4 + 2] = static_cast<char>(state[index] >> 8);
        raw[index * 4 + 3] = static_cast<char>(state[index]);
    }
    return raw;
}

uint32_t Crc32(std::string_view data) {
    uint32_t crc = 0xffffffffU;
    for (unsigned char byte : data) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1) ^ (0xedb88320U & mask);
        }
    }
    return ~crc;
}

void AppendU8(std::string* out, uint8_t value) { out->push_back(static_cast<char>(value)); }

void AppendU16(std::string* out, uint16_t value) {
    AppendU8(out, static_cast<uint8_t>(value));
    AppendU8(out, static_cast<uint8_t>(value >> 8));
}

void AppendU32(std::string* out, uint32_t value) {
    for (size_t index = 0; index < 4; ++index) {
        AppendU8(out, static_cast<uint8_t>(value >> (index * 8)));
    }
}

void AppendU64(std::string* out, uint64_t value) {
    for (size_t index = 0; index < 8; ++index) {
        AppendU8(out, static_cast<uint8_t>(value >> (index * 8)));
    }
}

bool ReadU8(std::string_view input, size_t* offset, uint8_t* value) {
    if (*offset >= input.size()) {
        return false;
    }
    *value = static_cast<uint8_t>(input[*offset]);
    ++*offset;
    return true;
}

bool ReadU16(std::string_view input, size_t* offset, uint16_t* value) {
    uint8_t low = 0;
    uint8_t high = 0;
    if (!ReadU8(input, offset, &low) || !ReadU8(input, offset, &high)) {
        return false;
    }
    *value = static_cast<uint16_t>(low | (static_cast<uint16_t>(high) << 8));
    return true;
}

bool ReadU32(std::string_view input, size_t* offset, uint32_t* value) {
    uint32_t result = 0;
    for (size_t index = 0; index < 4; ++index) {
        uint8_t byte = 0;
        if (!ReadU8(input, offset, &byte)) {
            return false;
        }
        result |= static_cast<uint32_t>(byte) << (index * 8);
    }
    *value = result;
    return true;
}

bool ReadU64(std::string_view input, size_t* offset, uint64_t* value) {
    uint64_t result = 0;
    for (size_t index = 0; index < 8; ++index) {
        uint8_t byte = 0;
        if (!ReadU8(input, offset, &byte)) {
            return false;
        }
        result |= static_cast<uint64_t>(byte) << (index * 8);
    }
    *value = result;
    return true;
}

bool ReadString(std::string_view input, size_t* offset, size_t length, std::string* value) {
    if (*offset > input.size() || length > input.size() - *offset) {
        return false;
    }
    value->assign(input.substr(*offset, length));
    *offset += length;
    return true;
}

bool IsCacheToken(std::string_view value, size_t max_length) {
    if (value.empty() || value.size() > max_length) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        const unsigned char byte = static_cast<unsigned char>(character);
        return byte >= 0x21 && byte <= 0x7e;
    });
}

void AppendChecksum(std::string* out) { AppendU32(out, Crc32(*out)); }

bool VerifyChecksum(std::string_view input) {
    if (input.size() < 4) {
        return false;
    }
    const size_t offset = input.size() - 4;
    uint32_t stored = 0;
    size_t cursor = offset;
    return ReadU32(input, &cursor, &stored) && stored == Crc32(input.substr(0, offset));
}

bool IsHexSha256(std::string_view value) {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    });
}

bool ParseDigits(std::string_view value, size_t offset, size_t length, uint32_t* result) {
    if (offset > value.size() || length > value.size() - offset || result == nullptr) {
        return false;
    }
    uint32_t parsed = 0;
    for (size_t index = 0; index < length; ++index) {
        const char character = value[offset + index];
        if (character < '0' || character > '9') {
            return false;
        }
        parsed = parsed * 10 + static_cast<uint32_t>(character - '0');
    }
    *result = parsed;
    return true;
}

bool IsLeapYear(uint32_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }

uint32_t DaysInMonth(uint32_t year, uint32_t month) {
    static constexpr uint32_t kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    if (month == 2 && IsLeapYear(year)) {
        return 29;
    }
    return kDays[month - 1];
}

int64_t DaysFromCivil(uint32_t year, uint32_t month, uint32_t day) {
    int64_t adjusted_year = static_cast<int64_t>(year);
    const uint32_t adjusted_month = month > 2 ? month - 3 : month + 9;
    if (month <= 2) {
        --adjusted_year;
    }
    const int64_t era = adjusted_year / 400;
    const uint32_t year_of_era = static_cast<uint32_t>(adjusted_year - era * 400);
    const uint32_t day_of_year = (153 * adjusted_month + 2) / 5 + day - 1;
    const uint32_t day_of_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + static_cast<int64_t>(day_of_era) - 719468;
}

#ifdef ESP_PLATFORM
class EspNvsPartitionBlobStore final : public BlobStore {
public:
    EspNvsPartitionBlobStore(const char* partition_label, const char* namespace_name)
        : partition_label_(partition_label), namespace_name_(namespace_name) {
        nvs_open_from_partition(partition_label_.c_str(), namespace_name_.c_str(), NVS_READWRITE,
                                &handle_);
    }

    ~EspNvsPartitionBlobStore() override {
        if (handle_ != 0) {
            nvs_close(handle_);
        }
    }

    bool valid() const { return handle_ != 0; }

    BlobReadResult Read(std::string_view key, std::string* value) override {
        if (handle_ == 0 || value == nullptr || key.empty() || key.size() > 15) {
            return BlobReadResult::kError;
        }
        const std::string key_string(key);
        size_t length = 0;
        esp_err_t result = nvs_get_blob(handle_, key_string.c_str(), nullptr, &length);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            return BlobReadResult::kNotFound;
        }
        if (result != ESP_OK) {
            return BlobReadResult::kError;
        }
        value->assign(length, '\0');
        result = nvs_get_blob(handle_, key_string.c_str(), value->data(), &length);
        if (result != ESP_OK) {
            value->clear();
            return BlobReadResult::kError;
        }
        value->resize(length);
        return BlobReadResult::kFound;
    }

    bool Write(std::string_view key, std::string_view value) override {
        if (handle_ == 0 || key.empty() || key.size() > 15) {
            return false;
        }
        const std::string key_string(key);
        if (nvs_set_blob(handle_, key_string.c_str(), value.data(), value.size()) != ESP_OK) {
            return false;
        }
        return nvs_commit(handle_) == ESP_OK;
    }

    bool Erase(std::string_view key) override {
        if (handle_ == 0 || key.empty() || key.size() > 15) {
            return false;
        }
        const std::string key_string(key);
        const esp_err_t result = nvs_erase_key(handle_, key_string.c_str());
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            return true;
        }
        return result == ESP_OK && nvs_commit(handle_) == ESP_OK;
    }

private:
    std::string partition_label_;
    std::string namespace_name_;
    nvs_handle_t handle_ = 0;
};
#endif

}  // namespace

bool ParseDeploymentEnvironment(std::string_view value, DeploymentEnvironment* environment) {
    if (environment == nullptr) {
        return false;
    }
    if (value == "dev") {
        *environment = DeploymentEnvironment::kDev;
        return true;
    }
    if (value == "prod") {
        *environment = DeploymentEnvironment::kProd;
        return true;
    }
    return false;
}

std::string_view DeploymentEnvironmentName(DeploymentEnvironment environment) {
    return environment == DeploymentEnvironment::kDev ? "dev" : "prod";
}

std::string_view DeploymentEnvironmentLabel(DeploymentEnvironment environment) {
    return environment == DeploymentEnvironment::kDev ? "DEV" : "PROD";
}

bool CacheEnvironmentMatches(std::string_view cached_environment,
                             DeploymentEnvironment active_environment) {
    DeploymentEnvironment parsed = DeploymentEnvironment::kProd;
    return ParseDeploymentEnvironment(cached_environment, &parsed) && parsed == active_environment;
}

bool IsOpaqueId(std::string_view value) {
    if (value.size() < 8 || value.size() > 128) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        return IsAsciiAlphaNum(character) || character == '_' || character == '-';
    });
}

bool IsMediaId(std::string_view value) {
    constexpr std::string_view kPrefix = "med_";
    constexpr size_t kHexLength = 32;
    if (value.size() != kPrefix.size() + kHexLength ||
        value.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    return std::all_of(value.begin() + static_cast<std::ptrdiff_t>(kPrefix.size()), value.end(),
                       [](char character) {
                           return (character >= '0' && character <= '9') ||
                                  (character >= 'a' && character <= 'f');
                       });
}

std::string Sha256Hex(std::string_view data) {
    const std::string raw = Sha256Raw(data);
    std::ostringstream stream;
    stream << std::hex << std::setfill('0');
    for (unsigned char byte : raw) {
        stream << std::setw(2) << static_cast<unsigned int>(byte);
    }
    return stream.str();
}

bool ParseUtcIso8601(std::string_view value, uint64_t* unix_seconds) {
    if (unix_seconds == nullptr || value.size() < 20 || value[4] != '-' || value[7] != '-' ||
        value[10] != 'T' || value[13] != ':' || value[16] != ':') {
        return false;
    }
    uint32_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    uint32_t hour = 0;
    uint32_t minute = 0;
    uint32_t second = 0;
    if (!ParseDigits(value, 0, 4, &year) || !ParseDigits(value, 5, 2, &month) ||
        !ParseDigits(value, 8, 2, &day) || !ParseDigits(value, 11, 2, &hour) ||
        !ParseDigits(value, 14, 2, &minute) || !ParseDigits(value, 17, 2, &second)) {
        return false;
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > DaysInMonth(year, month) ||
        hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    size_t offset = 19;
    if (offset < value.size() && value[offset] == '.') {
        ++offset;
        const size_t fraction_start = offset;
        while (offset < value.size() && value[offset] >= '0' && value[offset] <= '9') {
            ++offset;
        }
        const size_t fraction_length = offset - fraction_start;
        if (fraction_length == 0 || fraction_length > 9) {
            return false;
        }
    }
    if (offset + 1 != value.size() || value[offset] != 'Z') {
        return false;
    }
    const int64_t days = DaysFromCivil(year, month, day);
    if (days < 0) {
        return false;
    }
    *unix_seconds = static_cast<uint64_t>(days) * 86400ULL + static_cast<uint64_t>(hour) * 3600ULL +
                    static_cast<uint64_t>(minute) * 60ULL + static_cast<uint64_t>(second);
    return true;
}

#ifdef ESP_PLATFORM
std::unique_ptr<BlobStore> CreateEspNvsPartitionBlobStore(const char* partition_label,
                                                          const char* namespace_name,
                                                          std::string* error) {
    if (partition_label == nullptr || namespace_name == nullptr ||
        std::string_view(partition_label) != "study_data" ||
        std::string_view(namespace_name).empty() || std::string_view(namespace_name).size() > 15) {
        SetError(error, "invalid study partition storage configuration");
        return nullptr;
    }
    esp_err_t result = nvs_flash_init_partition(partition_label);
    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        const esp_partition_t* partition = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
        if (partition == nullptr ||
            esp_partition_erase_range(partition, 0, partition->size) != ESP_OK) {
            SetError(error, "cannot recover study data partition");
            return nullptr;
        }
        result = nvs_flash_init_partition(partition_label);
    }
    if (result != ESP_OK) {
        SetError(error, "cannot initialize study data partition");
        return nullptr;
    }
    auto store = std::make_unique<EspNvsPartitionBlobStore>(partition_label, namespace_name);
    if (!store->valid()) {
        SetError(error, "cannot open study data namespace");
        return nullptr;
    }
    return store;
}
#endif

std::string_view TrimOrigin(std::string_view agent_origin) {
    while (!agent_origin.empty() && agent_origin.back() == '/') {
        agent_origin.remove_suffix(1);
    }
    return agent_origin;
}

bool IsAgentOriginUrl(std::string_view url, std::string_view agent_origin) {
    agent_origin = TrimOrigin(agent_origin);
    if (agent_origin.size() < 8 ||
        !(agent_origin.substr(0, 7) == "http://" ||
          (agent_origin.size() >= 8 && agent_origin.substr(0, 8) == "https://"))) {
        return false;
    }
    return url.size() > agent_origin.size() && url.substr(0, agent_origin.size()) == agent_origin &&
           url[agent_origin.size()] == '/';
}

bool IsAgentAudioUrl(std::string_view url, std::string_view agent_origin) {
    agent_origin = TrimOrigin(agent_origin);
    if (!IsAgentOriginUrl(url, agent_origin)) {
        return false;
    }
    const std::string prefix = std::string(agent_origin) + "/device/v1/audio/";
    if (url.size() <= prefix.size() || url.substr(0, prefix.size()) != prefix) {
        return false;
    }
    const size_t query = url.find('?', prefix.size());
    if (query == std::string_view::npos) {
        return false;
    }
    return url.substr(query) == "?rate=normal" &&
           IsOpaqueId(url.substr(prefix.size(), query - prefix.size()));
}

bool IsAgentMediaUrl(std::string_view url, std::string_view agent_origin) {
    agent_origin = TrimOrigin(agent_origin);
    if (!IsAgentOriginUrl(url, agent_origin)) {
        return false;
    }
    const std::string prefix = std::string(agent_origin) + "/device/v1/media/";
    if (url.size() <= prefix.size() || url.substr(0, prefix.size()) != prefix) {
        return false;
    }
    return IsMediaId(url.substr(prefix.size()));
}

bool ShouldKeepStudyModeLock(bool current_locked, std::string_view status) {
    if (status == "paused" || status == "awaiting_response" || status == "active") {
        return true;
    }
    return current_locked;
}

PageDisposition ClassifyPageResponse(int status, int64_t content_length,
                                     std::string_view content_type,
                                     std::string_view content_encoding, std::string_view etag,
                                     bool has_same_cached_page, std::string* error) {
    if (status == 304) {
        if (!has_same_cached_page) {
            SetError(error, "304 received without the same cached page");
            return PageDisposition::kInvalid;
        }
        return PageDisposition::kNotModified;
    }
    if (status == 409) {
        SetError(error, "learning page is stale");
        return PageDisposition::kStale;
    }
    if (status == 410) {
        SetError(error, "learning page expired");
        return PageDisposition::kExpired;
    }
    if (status == 401 || status == 403) {
        SetError(error, "device authorization was rejected");
        return PageDisposition::kUnauthorized;
    }
    if (status == 429 || status >= 500) {
        SetError(error, "learning page service is temporarily unavailable");
        return PageDisposition::kUnavailable;
    }
    if (status != 200) {
        SetError(error, "learning page request was rejected");
        return PageDisposition::kInvalid;
    }
    const std::string encoding = NormalizeToken(content_encoding);
    if (!encoding.empty() && encoding != "identity") {
        SetError(error, "compressed learning page is not supported");
        return PageDisposition::kInvalid;
    }
    const std::string media_type = NormalizeToken(content_type);
    const auto parameter = media_type.find(';');
    const std::string type_only = media_type.substr(0, parameter);
    if (type_only != "application/octet-stream") {
        SetError(error, "learning page has an invalid content type");
        return PageDisposition::kInvalid;
    }
    if (content_length >= 0 && content_length != kPageBytes) {
        SetError(error, "learning page has an invalid content length");
        return PageDisposition::kInvalid;
    }
    if (NormalizeHeader(etag).empty()) {
        SetError(error, "learning page is missing an ETag");
        return PageDisposition::kInvalid;
    }
    return PageDisposition::kAccept;
}

DeviceEventQueue::DeviceEventQueue(size_t capacity)
    : capacity_(std::max<size_t>(1, capacity)), boot_nonce_(HexNonce()) {}

bool DeviceEventQueue::Add(std::string_view name, std::string_view payload_json,
                           std::string* event_id, std::string* error) {
    return AddAt(name, payload_json, event_id, error, false);
}

bool DeviceEventQueue::AddFront(std::string_view name, std::string_view payload_json,
                                std::string* event_id, std::string* error) {
    return AddAt(name, payload_json, event_id, error, true);
}

bool DeviceEventQueue::AddAt(std::string_view name, std::string_view payload_json,
                             std::string* event_id, std::string* error, bool front) {
    if (name.empty() || name.size() > 64 || !std::all_of(name.begin(), name.end(), IsNameChar)) {
        SetError(error, "invalid event name");
        return false;
    }
    if (payload_json.size() > kMaxEventPayloadBytes || payload_json.size() < 2 ||
        payload_json.front() != '{' || payload_json.back() != '}') {
        SetError(error, "event payload must be a small JSON object");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.size() >= capacity_) {
        SetError(error, "event queue is full");
        return false;
    }
    if (next_seq_ == UINT32_MAX) {
        SetError(error, "event sequence exhausted");
        return false;
    }
    DeviceEvent event;
    event.seq = ++next_seq_;
    event.event_id = "evt_" + boot_nonce_ + "_" + std::to_string(event.seq);
    event.name = name;
    event.payload_json = payload_json;
    if (event_id != nullptr) {
        *event_id = event.event_id;
    }
    if (front) {
        events_.insert(events_.begin(), std::move(event));
    } else {
        events_.push_back(std::move(event));
    }
    if (!PersistLocked()) {
        if (front) {
            events_.erase(events_.begin());
        } else {
            events_.pop_back();
        }
        --next_seq_;
        if (event_id != nullptr) {
            event_id->clear();
        }
        SetError(error, "persistent event store unavailable");
        return false;
    }
    return true;
}

bool DeviceEventQueue::NextForSend(std::string* json, std::string* event_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) {
        return false;
    }
    const auto& event = events_.front();
    if (json != nullptr) {
        *json = "{\"type\":\"device.event\",\"event_id\":\"" + event.event_id +
                "\",\"seq\":" + std::to_string(event.seq) + ",\"kind\":\"intent\",\"name\":\"" +
                event.name + "\",\"payload\":" + event.payload_json + "}";
    }
    if (event_id != nullptr) {
        *event_id = event.event_id;
    }
    return true;
}

bool DeviceEventQueue::FrontName(std::string* name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) {
        return false;
    }
    if (name != nullptr) {
        *name = events_.front().name;
    }
    return true;
}

bool DeviceEventQueue::Acknowledge(std::string_view event_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it =
        std::find_if(events_.begin(), events_.end(),
                     [event_id](const DeviceEvent& event) { return event.event_id == event_id; });
    if (it == events_.end()) {
        return false;
    }
    const size_t index = static_cast<size_t>(it - events_.begin());
    DeviceEvent removed = std::move(*it);
    events_.erase(it);
    if (!PersistLocked()) {
        events_.insert(events_.begin() + static_cast<std::ptrdiff_t>(index), std::move(removed));
        return false;
    }
    return true;
}

bool DeviceEventQueue::Reject(std::string_view event_id, bool retryable) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it =
        std::find_if(events_.begin(), events_.end(),
                     [event_id](const DeviceEvent& event) { return event.event_id == event_id; });
    if (it == events_.end()) {
        return false;
    }
    if (!retryable) {
        const size_t index = static_cast<size_t>(it - events_.begin());
        DeviceEvent removed = std::move(*it);
        events_.erase(it);
        if (!PersistLocked()) {
            events_.insert(events_.begin() + static_cast<std::ptrdiff_t>(index),
                           std::move(removed));
            return false;
        }
    }
    return true;
}

bool DeviceEventQueue::HasDeliverable() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !events_.empty();
}

size_t DeviceEventQueue::PendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_.size();
}

bool DeviceEventQueue::AttachStore(BlobStore* store, std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (store == nullptr) {
        SetError(error, "null event store");
        return false;
    }
    store_ = store;
    return LoadPersisted(error);
}

bool DeviceEventQueue::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.clear();
    if (store_ != nullptr && !store_->Erase(kEventStoreKey)) {
        return false;
    }
    return true;
}

bool DeviceEventQueue::LoadPersisted(std::string* error) {
    std::string record;
    const BlobReadResult read = store_->Read(kEventStoreKey, &record);
    if (read == BlobReadResult::kNotFound) {
        return true;
    }
    if (read == BlobReadResult::kError) {
        SetError(error, "cannot read persistent event queue");
        return false;
    }
    bool valid = VerifyChecksum(record) && record.size() >= 4 + 1 + 2 + 4 + 4;
    size_t offset = 4;
    uint8_t version = 0;
    uint16_t count = 0;
    uint32_t saved_next_seq = 0;
    std::vector<DeviceEvent> loaded;
    if (valid) {
        valid = record.substr(0, 4) == "M1EQ" && ReadU8(record, &offset, &version) &&
                version == 1 && ReadU16(record, &offset, &count) &&
                ReadU32(record, &offset, &saved_next_seq) && count <= capacity_;
    }
    for (uint16_t index = 0; valid && index < count; ++index) {
        uint32_t seq = 0;
        uint8_t event_id_length = 0;
        uint8_t name_length = 0;
        uint32_t payload_length = 0;
        DeviceEvent event;
        valid = ReadU32(record, &offset, &seq) && ReadU8(record, &offset, &event_id_length) &&
                ReadString(record, &offset, event_id_length, &event.event_id) &&
                ReadU8(record, &offset, &name_length) &&
                ReadString(record, &offset, name_length, &event.name) &&
                ReadU32(record, &offset, &payload_length) &&
                payload_length <= kMaxEventPayloadBytes &&
                ReadString(record, &offset, payload_length, &event.payload_json);
        event.seq = seq;
        valid = valid && seq > 0 && seq <= saved_next_seq && IsOpaqueId(event.event_id) &&
                !event.name.empty() && event.name.size() <= 64 &&
                std::all_of(event.name.begin(), event.name.end(), IsNameChar) &&
                payload_length >= 2 && event.payload_json.front() == '{' &&
                event.payload_json.back() == '}' &&
                std::none_of(loaded.begin(), loaded.end(), [&](const DeviceEvent& existing) {
                    return existing.event_id == event.event_id;
                });
        if (valid) {
            loaded.push_back(std::move(event));
        }
    }
    if (valid) {
        valid = offset == record.size() - 4;
    }
    if (!valid) {
        events_.clear();
        next_seq_ = 0;
        store_->Erase(kEventStoreKey);
        SetError(error, "discarded corrupt persistent event queue");
        return true;
    }
    events_ = std::move(loaded);
    next_seq_ = saved_next_seq;
    for (const DeviceEvent& event : events_) {
        next_seq_ = std::max(next_seq_, event.seq);
    }
    return true;
}

bool DeviceEventQueue::PersistLocked() const {
    if (store_ == nullptr) {
        return true;
    }
    if (events_.empty()) {
        return store_->Erase(kEventStoreKey);
    }
    std::string record = "M1EQ";
    AppendU8(&record, 1);
    AppendU16(&record, static_cast<uint16_t>(events_.size()));
    AppendU32(&record, next_seq_);
    for (const DeviceEvent& event : events_) {
        AppendU32(&record, event.seq);
        AppendU8(&record, static_cast<uint8_t>(event.event_id.size()));
        record.append(event.event_id);
        AppendU8(&record, static_cast<uint8_t>(event.name.size()));
        record.append(event.name);
        AppendU32(&record, static_cast<uint32_t>(event.payload_json.size()));
        record.append(event.payload_json);
    }
    AppendChecksum(&record);
    return store_->Write(kEventStoreKey, record);
}

bool IsCacheablePageType(std::string_view page_type) {
    return page_type == "math_question" || page_type == "math_hint" ||
           page_type == "dictation_prompt";
}

bool IsKnownPageType(std::string_view page_type) {
    return IsCacheablePageType(page_type) || page_type == "math_retry" ||
           page_type == "dictation_complete";
}

DevicePageCache::DevicePageCache(size_t capacity)
    : capacity_(capacity == 0 ? kPageBytes : capacity) {}

bool DevicePageCache::AttachStore(BlobStore* store, std::string* error) {
    if (store == nullptr) {
        SetError(error, "null page store");
        return false;
    }
    store_ = store;
    return true;
}

bool DevicePageCache::Store(std::string_view page_id, std::string_view page_type,
                            std::string_view etag, std::string_view layout_version,
                            const uint8_t* frame, size_t frame_size, uint64_t expires_at,
                            uint64_t cache_epoch, std::string* error) {
    if (store_ == nullptr) {
        SetError(error, "page cache store unavailable");
        return false;
    }
    if (!IsOpaqueId(page_id) || !IsCacheablePageType(page_type) || !IsCacheToken(etag, 256) ||
        layout_version != kLearningPageLayoutVersion || !IsCacheToken(layout_version, 64) ||
        frame == nullptr || frame_size != capacity_ || expires_at < kMinimumTrustedUnixTime ||
        cache_epoch == 0) {
        SetError(error, "page is not eligible for persistent cache");
        return false;
    }
    const std::string_view frame_view(reinterpret_cast<const char*>(frame), frame_size);
    const std::string checksum = Sha256Hex(frame_view);
    std::string record = "M1PC";
    AppendU8(&record, 1);
    AppendU8(&record, static_cast<uint8_t>(page_id.size()));
    record.append(page_id);
    AppendU8(&record, static_cast<uint8_t>(page_type.size()));
    record.append(page_type);
    AppendU16(&record, static_cast<uint16_t>(etag.size()));
    record.append(etag);
    AppendU8(&record, static_cast<uint8_t>(layout_version.size()));
    record.append(layout_version);
    AppendU64(&record, expires_at);
    AppendU64(&record, cache_epoch);
    record.append(checksum);
    AppendU32(&record, static_cast<uint32_t>(frame_size));
    record.append(frame_view);
    AppendChecksum(&record);
    if (!store_->Write(kPageStoreKey, record)) {
        SetError(error, "cannot persist page cache");
        return false;
    }
    return true;
}

PageCacheLoadResult DevicePageCache::Load(std::string_view page_id,
                                          std::string_view expected_layout,
                                          uint64_t expected_cache_epoch, uint64_t now_seconds,
                                          uint8_t* frame, PageCacheMetadata* metadata,
                                          std::string* error) {
    if (store_ == nullptr || frame == nullptr) {
        SetError(error, "page cache unavailable");
        return PageCacheLoadResult::kUnavailable;
    }
    std::string record;
    const BlobReadResult read = store_->Read(kPageStoreKey, &record);
    if (read == BlobReadResult::kNotFound) {
        return PageCacheLoadResult::kMiss;
    }
    if (read == BlobReadResult::kError) {
        SetError(error, "cannot read page cache");
        return PageCacheLoadResult::kUnavailable;
    }
    constexpr size_t kFixedPrefix = 4 + 1 + 1 + 1 + 2 + 1 + 8 + 8 + kSha256Bytes * 2 + 4 + 4;
    bool valid =
        VerifyChecksum(record) && record.size() > kFixedPrefix && record.substr(0, 4) == "M1PC";
    size_t offset = 0;
    uint8_t version = 0;
    uint8_t page_id_length = 0;
    uint8_t page_type_length = 0;
    uint16_t etag_length = 0;
    uint8_t layout_length = 0;
    uint32_t frame_size = 0;
    PageCacheMetadata parsed;
    if (valid) {
        offset = 4;
        valid = ReadU8(record, &offset, &version) && version == 1 &&
                ReadU8(record, &offset, &page_id_length) &&
                ReadString(record, &offset, page_id_length, &parsed.page_id) &&
                ReadU8(record, &offset, &page_type_length) &&
                ReadString(record, &offset, page_type_length, &parsed.page_type) &&
                ReadU16(record, &offset, &etag_length) &&
                ReadString(record, &offset, etag_length, &parsed.etag) &&
                ReadU8(record, &offset, &layout_length) &&
                ReadString(record, &offset, layout_length, &parsed.layout_version) &&
                ReadU64(record, &offset, &parsed.expires_at) &&
                ReadU64(record, &offset, &parsed.cache_epoch) &&
                ReadString(record, &offset, kSha256Bytes * 2, &parsed.sha256) &&
                ReadU32(record, &offset, &frame_size);
    }
    valid = valid && frame_size == capacity_ && offset <= record.size() - 4 &&
            record.size() - 4 - offset == frame_size && IsOpaqueId(parsed.page_id) &&
            IsCacheablePageType(parsed.page_type) && IsCacheToken(parsed.etag, 256) &&
            parsed.layout_version == kLearningPageLayoutVersion &&
            IsCacheToken(parsed.layout_version, 64) && parsed.expires_at > 0 &&
            parsed.cache_epoch > 0 && IsHexSha256(parsed.sha256);
    if (!valid) {
        store_->Erase(kPageStoreKey);
        SetError(error, "discarded corrupt page cache");
        return PageCacheLoadResult::kCorrupt;
    }
    const std::string_view frame_view = std::string_view(record).substr(offset, frame_size);
    if (Sha256Hex(frame_view) != parsed.sha256) {
        store_->Erase(kPageStoreKey);
        SetError(error, "page cache checksum mismatch");
        return PageCacheLoadResult::kCorrupt;
    }
    if (parsed.page_id != page_id) {
        return PageCacheLoadResult::kMiss;
    }
    if (expected_cache_epoch > 0 && parsed.cache_epoch != expected_cache_epoch) {
        store_->Erase(kPageStoreKey);
        SetError(error, "page cache epoch changed");
        return PageCacheLoadResult::kEpochChanged;
    }
    if (parsed.layout_version != expected_layout) {
        store_->Erase(kPageStoreKey);
        SetError(error, "page cache layout is not supported");
        return PageCacheLoadResult::kLayoutUnsupported;
    }
    if (now_seconds < kMinimumTrustedUnixTime || now_seconds >= parsed.expires_at) {
        store_->Erase(kPageStoreKey);
        SetError(error, "page cache expired");
        return PageCacheLoadResult::kExpired;
    }
    std::memcpy(frame, frame_view.data(), frame_size);
    if (metadata != nullptr) {
        *metadata = std::move(parsed);
    }
    return PageCacheLoadResult::kHit;
}

bool DevicePageCache::Clear() {
    if (store_ == nullptr) {
        return true;
    }
    return store_->Erase(kPageStoreKey);
}

bool LoadPersistedCacheEpoch(BlobStore* store, uint64_t* epoch, std::string* error) {
    if (store == nullptr || epoch == nullptr) {
        SetError(error, "cache epoch store unavailable");
        return false;
    }
    std::string record;
    const BlobReadResult read = store->Read(kEpochStoreKey, &record);
    if (read == BlobReadResult::kNotFound) {
        *epoch = 0;
        return true;
    }
    if (read == BlobReadResult::kError) {
        SetError(error, "cannot read cache epoch");
        return false;
    }
    size_t offset = 4;
    uint8_t version = 0;
    uint64_t value = 0;
    if (!VerifyChecksum(record) || record.size() < 4 + 1 + 4 || record.substr(0, 4) != "M1CE" ||
        !ReadU8(record, &offset, &version)) {
        store->Erase(kEpochStoreKey);
        *epoch = 0;
        SetError(error, "discarded corrupt cache epoch");
        return true;
    }
    if (version == 2 && record.size() == 4 + 1 + 4) {
        // A checksummed tombstone durably revokes an epoch even when NVS erase
        // fails but a replacement write succeeds.
        *epoch = 0;
        return true;
    }
    const bool valid = version == 1 && record.size() == 4 + 1 + 8 + 4 &&
                       ReadU64(record, &offset, &value) && value > 0;
    if (!valid) {
        store->Erase(kEpochStoreKey);
        *epoch = 0;
        SetError(error, "discarded corrupt cache epoch");
        return true;
    }
    *epoch = value;
    return true;
}

bool SavePersistedCacheEpoch(BlobStore* store, uint64_t epoch, std::string* error) {
    if (store == nullptr || epoch == 0) {
        SetError(error, "invalid cache epoch");
        return false;
    }
    std::string record = "M1CE";
    AppendU8(&record, 1);
    AppendU64(&record, epoch);
    AppendChecksum(&record);
    if (!store->Write(kEpochStoreKey, record)) {
        SetError(error, "cannot persist cache epoch");
        return false;
    }
    return true;
}

bool ClearPersistedCacheEpoch(BlobStore* store) {
    if (store == nullptr) {
        return true;
    }
    if (store->Erase(kEpochStoreKey)) {
        return true;
    }
    std::string tombstone = "M1CE";
    AppendU8(&tombstone, 2);
    AppendChecksum(&tombstone);
    return store->Write(kEpochStoreKey, tombstone);
}

}  // namespace study_m1
