#include "m1_device_core.h"

#include <algorithm>
#include <cctype>
#include <random>
#include <sstream>

#ifdef ESP_PLATFORM
#include <esp_random.h>
#endif

namespace study_m1 {
namespace {

bool IsNameChar(char value) {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_' || value == '-' ||
           value == '.';
}

std::string HexNonce() {
    uint32_t value = 0;
#ifdef ESP_PLATFORM
    value = esp_random();
#else
    std::random_device random;
    value = random();
#endif
    std::ostringstream stream;
    stream << std::hex << value;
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
        return std::isalnum(static_cast<unsigned char>(character)) || character == '_' ||
               character == '-';
    });
}

PageDisposition ClassifyPageResponse(
    int status,
    int64_t content_length,
    std::string_view content_encoding,
    std::string_view etag,
    bool has_same_cached_page,
    std::string* error) {
    const std::string encoding = NormalizeHeader(content_encoding);
    if (!encoding.empty() && !(encoding.size() == 8 &&
                               std::equal(encoding.begin(), encoding.end(), "identity",
                                          [](char left, char right) {
                                              return std::tolower(static_cast<unsigned char>(left)) ==
                                                     std::tolower(static_cast<unsigned char>(right));
                                          }))) {
        SetError(error, "compressed learning page is not supported");
        return PageDisposition::kInvalid;
    }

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
    if (name.empty() || name.size() > 64 ||
        !std::all_of(name.begin(), name.end(), IsNameChar)) {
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
    events_.push_back(std::move(event));
    return true;
}

bool DeviceEventQueue::NextForSend(std::string* json, std::string* event_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& event : events_) {
        if (event.terminal_error) {
            continue;
        }
        if (json != nullptr) {
            *json = "{\"type\":\"device.event\",\"event_id\":\"" + event.event_id +
                    "\",\"seq\":" + std::to_string(event.seq) +
                    ",\"kind\":\"intent\",\"name\":\"" + event.name +
                    "\",\"payload\":" + event.payload_json + "}";
        }
        if (event_id != nullptr) {
            *event_id = event.event_id;
        }
        return true;
    }
    return false;
}

bool DeviceEventQueue::Acknowledge(std::string_view event_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find_if(events_.begin(), events_.end(),
                                 [event_id](const DeviceEvent& event) {
                                     return event.event_id == event_id;
                                 });
    if (it == events_.end()) {
        return false;
    }
    events_.erase(it);
    return true;
}

bool DeviceEventQueue::Reject(std::string_view event_id, bool retryable) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find_if(events_.begin(), events_.end(),
                                 [event_id](const DeviceEvent& event) {
                                     return event.event_id == event_id;
                                 });
    if (it == events_.end()) {
        return false;
    }
    it->terminal_error = !retryable;
    return true;
}

bool DeviceEventQueue::HasDeliverable() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(events_.begin(), events_.end(), [](const DeviceEvent& event) {
        return !event.terminal_error;
    });
}

size_t DeviceEventQueue::PendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_.size();
}

}  // namespace study_m1
