#ifndef STUDY_M1_DEVICE_CORE_H
#define STUDY_M1_DEVICE_CORE_H

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace study_m1 {

constexpr int kPageWidth = 800;
constexpr int kPageHeight = 480;
constexpr int kPageBytes = kPageWidth * kPageHeight / 8;
constexpr size_t kMaxPendingEvents = 16;
constexpr size_t kMaxEventPayloadBytes = 8 * 1024;

bool IsOpaqueId(std::string_view value);

// True only when `url` is an absolute path on the configured Agent origin.
// A suffix such as "agent.example.evil" or a different scheme is rejected.
bool IsAgentOriginUrl(std::string_view url, std::string_view agent_origin);
bool IsAgentAudioUrl(std::string_view url, std::string_view agent_origin);

enum class PageDisposition {
    kAccept,
    kNotModified,
    kStale,
    kExpired,
    kUnauthorized,
    kUnavailable,
    kInvalid,
};

// Classifies the response headers before the caller pushes a frame to the
// panel. Only kAccept permits copying bytes into the display buffer.
PageDisposition ClassifyPageResponse(int status, int64_t content_length,
                                     std::string_view content_type,
                                     std::string_view content_encoding, std::string_view etag,
                                     bool has_same_cached_page, std::string* error = nullptr);

struct DeviceEvent {
    std::string event_id;
    std::string name;
    std::string payload_json;
    uint32_t seq = 0;
};

// Bounded, in-memory retry queue for device.event. The event id and sequence
// remain stable across WebSocket reconnects for the lifetime of the boot.
// A successful event.ack or a terminal event.error removes the event;
// retryable errors keep the same id at the head of the queue.
class DeviceEventQueue {
public:
    explicit DeviceEventQueue(size_t capacity = kMaxPendingEvents);

    bool Add(std::string_view name, std::string_view payload_json, std::string* event_id = nullptr,
             std::string* error = nullptr);
    bool AddFront(std::string_view name, std::string_view payload_json,
                  std::string* event_id = nullptr, std::string* error = nullptr);
    bool NextForSend(std::string* json, std::string* event_id = nullptr) const;
    bool FrontName(std::string* name) const;
    bool Acknowledge(std::string_view event_id);
    // Retryable errors keep the event at the head of the queue with its
    // original id. Non-retryable protocol errors discard it and expose the
    // next pending event.
    bool Reject(std::string_view event_id, bool retryable);
    bool HasDeliverable() const;
    size_t PendingCount() const;

private:
    bool AddAt(std::string_view name, std::string_view payload_json, std::string* event_id,
               std::string* error, bool front);

    mutable std::mutex mutex_;
    std::vector<DeviceEvent> events_;
    size_t capacity_;
    uint32_t next_seq_ = 0;
    std::string boot_nonce_;
};

}  // namespace study_m1

#endif  // STUDY_M1_DEVICE_CORE_H
