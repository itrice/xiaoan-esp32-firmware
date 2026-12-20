#include "m1_device_core.h"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <random>
#include <sstream>

#ifdef ESP_PLATFORM
#include <esp_random.h>
#endif

namespace study_m1 {
namespace {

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

}  // namespace

bool IsOpaqueId(std::string_view value) {
    if (value.size() < 8 || value.size() > 128) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        return IsAsciiAlphaNum(character) || character == '_' || character == '-';
    });
}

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
    events_.erase(it);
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
        events_.erase(it);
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

}  // namespace study_m1
