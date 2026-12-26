#ifndef STUDY_M1_DEVICE_CORE_H
#define STUDY_M1_DEVICE_CORE_H

#include <cstddef>
#include <cstdint>
#include <memory>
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
constexpr uint64_t kMinimumTrustedUnixTime = 1577836800ULL;
constexpr std::string_view kLearningPageLayoutVersion = "eink-learning-v3";

enum class DeploymentEnvironment : uint8_t {
    kDev,
    kProd,
};

bool ParseDeploymentEnvironment(std::string_view value, DeploymentEnvironment* environment);
std::string_view DeploymentEnvironmentName(DeploymentEnvironment environment);
std::string_view DeploymentEnvironmentLabel(DeploymentEnvironment environment);
bool CacheEnvironmentMatches(std::string_view cached_environment,
                             DeploymentEnvironment active_environment);

bool IsOpaqueId(std::string_view value);
bool IsMediaId(std::string_view value);
std::string Sha256Hex(std::string_view data);
bool ParseUtcIso8601(std::string_view value, uint64_t* unix_seconds);

// True only when `url` is an absolute path on the configured Agent origin.
// A suffix such as "agent.example.evil" or a different scheme is rejected.
bool IsAgentOriginUrl(std::string_view url, std::string_view agent_origin);
bool IsAgentAudioUrl(std::string_view url, std::string_view agent_origin);
bool IsAgentMediaUrl(std::string_view url, std::string_view agent_origin);

// Active, paused, and awaiting-response statuses establish the local study
// lock. Terminal and empty statuses never clear an existing lock: only the
// explicit self.study.set_mode(false) / legacy stop command may unlock it.
bool ShouldKeepStudyModeLock(bool current_locked, std::string_view status);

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

enum class BlobReadResult {
    kFound,
    kNotFound,
    kError,
};

// Small persistent key-value port. The ESP implementation uses a dedicated NVS
// partition; host tests use a deterministic in-memory implementation.
class BlobStore {
public:
    virtual ~BlobStore() = default;
    virtual BlobReadResult Read(std::string_view key, std::string* value) = 0;
    virtual bool Write(std::string_view key, std::string_view value) = 0;
    virtual bool Erase(std::string_view key) = 0;
};

#ifdef ESP_PLATFORM
std::unique_ptr<BlobStore> CreateEspNvsPartitionBlobStore(const char* partition_label,
                                                          const char* namespace_name,
                                                          std::string* error = nullptr);
#endif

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
    // When a store is attached, mutations are persisted as one bounded record.
    // Corrupt records are discarded so an interrupted flash update cannot
    // prevent startup.
    bool AttachStore(BlobStore* store, std::string* error = nullptr);
    bool Clear();

private:
    bool AddAt(std::string_view name, std::string_view payload_json, std::string* event_id,
               std::string* error, bool front);
    bool LoadPersisted(std::string* error);
    bool PersistLocked() const;

    mutable std::mutex mutex_;
    std::vector<DeviceEvent> events_;
    size_t capacity_;
    uint32_t next_seq_ = 0;
    std::string boot_nonce_;
    BlobStore* store_ = nullptr;
};

bool IsCacheablePageType(std::string_view page_type);
bool IsKnownPageType(std::string_view page_type);

struct PageCacheMetadata {
    std::string page_id;
    std::string etag;
    std::string layout_version;
    std::string page_type;
    std::string sha256;
    uint64_t expires_at = 0;
    uint64_t cache_epoch = 0;
};

enum class PageCacheLoadResult {
    kHit,
    kMiss,
    kExpired,
    kEpochChanged,
    kLayoutUnsupported,
    kCorrupt,
    kUnavailable,
};

// Persists at most one reviewed question/prompt page. Answer pages, result
// pages, hints with answers and child data are rejected by type, and every
// loaded frame is verified against its SHA-256 before it can reach the panel.
class DevicePageCache {
public:
    explicit DevicePageCache(size_t capacity = kPageBytes);

    bool AttachStore(BlobStore* store, std::string* error = nullptr);
    bool Store(std::string_view page_id, std::string_view page_type, std::string_view etag,
               std::string_view layout_version, const uint8_t* frame, size_t frame_size,
               uint64_t expires_at, uint64_t cache_epoch, std::string* error = nullptr);
    PageCacheLoadResult Load(std::string_view page_id, std::string_view expected_layout,
                             uint64_t expected_cache_epoch, uint64_t now_seconds, uint8_t* frame,
                             PageCacheMetadata* metadata = nullptr, std::string* error = nullptr);
    bool Clear();

private:
    size_t capacity_;
    BlobStore* store_ = nullptr;
};

bool LoadPersistedCacheEpoch(BlobStore* store, uint64_t* epoch, std::string* error = nullptr);
bool SavePersistedCacheEpoch(BlobStore* store, uint64_t epoch, std::string* error = nullptr);
bool ClearPersistedCacheEpoch(BlobStore* store);

}  // namespace study_m1

#endif  // STUDY_M1_DEVICE_CORE_H
