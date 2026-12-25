#include "study/m1_device_core.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

class MemoryBlobStore final : public study_m1::BlobStore {
public:
    study_m1::BlobReadResult Read(std::string_view key, std::string* value) override {
        if (fail_reads) {
            return study_m1::BlobReadResult::kError;
        }
        const auto it = values.find(std::string(key));
        if (it == values.end()) {
            return study_m1::BlobReadResult::kNotFound;
        }
        *value = it->second;
        return study_m1::BlobReadResult::kFound;
    }

    bool Write(std::string_view key, std::string_view value) override {
        if (fail_writes) {
            return false;
        }
        values[std::string(key)] = std::string(value);
        return true;
    }

    bool Erase(std::string_view key) override {
        if (fail_writes || fail_erases) {
            return false;
        }
        values.erase(std::string(key));
        return true;
    }

    std::map<std::string, std::string> values;
    bool fail_reads = false;
    bool fail_writes = false;
    bool fail_erases = false;
};

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(1);
    }
}

void TestOpaqueId() {
    using study_m1::IsOpaqueId;
    using study_m1::IsMediaId;
    Check(IsOpaqueId("page_0001"), "underscore opaque id");
    Check(IsOpaqueId("aud-12345678"), "hyphen opaque id");
    Check(!IsOpaqueId("short"), "too short");
    Check(!IsOpaqueId("page/0000001"), "path separator");
    Check(!IsOpaqueId("page.0000001"), "dot is not opaque id syntax");
    Check(!IsOpaqueId("page_000000 1"), "space");
    Check(!IsOpaqueId(std::string(129, 'a')), "too long");
    Check(IsMediaId("med_0123456789abcdef0123456789abcdef"), "valid shared music id");
    Check(!IsMediaId("med_0123456789ABCDEF0123456789abcdef"), "uppercase hex rejected");
    Check(!IsMediaId("med_0123456789abcdef0123456789abcde"), "short media id rejected");
    Check(!IsMediaId("med_0123456789abcdef0123456789abcdef0"), "long media id rejected");
    Check(!IsMediaId("med_0123456789abcdef0123456789abcde/"), "media id path rejected");
    Check(!IsMediaId("aud_0123456789abcdef0123456789abcdef"), "non-media prefix rejected");
}

void TestAgentUrls() {
    using study_m1::IsAgentAudioUrl;
    using study_m1::IsAgentMediaUrl;
    using study_m1::IsAgentOriginUrl;
    const std::string origin = "http://192.168.1.66:18100";
    const std::string media_id = "med_0123456789abcdef0123456789abcdef";
    Check(IsAgentOriginUrl(origin + "/device/v1/pages/page_0001", origin + "/"),
          "agent page URL with trailing configured slash");
    Check(!IsAgentOriginUrl("http://192.168.1.66:18100.evil/x", origin),
          "hostname suffix confusion");
    Check(!IsAgentOriginUrl("http://192.168.1.66:18101/x", origin), "different port");
    Check(!IsAgentOriginUrl("https://192.168.1.66:18100/x", origin), "different scheme");
    Check(IsAgentAudioUrl(origin + "/device/v1/audio/aud_0001?rate=normal", origin),
          "normal M1 audio URL");
    Check(!IsAgentAudioUrl(origin + "/device/v1/audio/aud_0001?rate=slow", origin),
          "slow audio rejected by M1");
    Check(!IsAgentAudioUrl(origin + "/music/pomodoro/a.ogg", origin), "non-audio route");
    Check(!IsAgentAudioUrl(origin + "/device/v1/audio/../pages/page_0001?rate=normal", origin),
          "path traversal audio id");
    Check(IsAgentMediaUrl(origin + "/device/v1/media/" + media_id, origin + "/"),
          "controlled Agent media URL");
    Check(!IsAgentMediaUrl(origin + "/device/v1/media/" + media_id + "?url=x", origin),
          "media URL query rejected");
    Check(!IsAgentMediaUrl(origin + "/device/v1/media/" + media_id + "/", origin),
          "media URL suffix rejected");
    Check(!IsAgentMediaUrl(origin + "/device/v1/media/../pages/page_0001", origin),
          "media URL traversal rejected");
    Check(!IsAgentMediaUrl("http://192.168.1.66:18100.evil/device/v1/media/" + media_id,
                           origin),
          "media URL origin suffix confusion rejected");
    Check(!IsAgentMediaUrl("http://192.168.1.66:18101/device/v1/media/" + media_id, origin),
          "media URL different port rejected");
    Check(!IsAgentMediaUrl("https://192.168.1.66:18100/device/v1/media/" + media_id, origin),
          "media URL different scheme rejected");
    Check(!IsAgentMediaUrl("http://192.168.1.66:18100/music/pomodoro/" + media_id, origin),
          "non-media Agent route rejected");
}

void TestStudyModeLock() {
    using study_m1::ShouldKeepStudyModeLock;
    Check(ShouldKeepStudyModeLock(false, "active"), "active status enters study lock");
    Check(ShouldKeepStudyModeLock(false, "paused"), "paused status enters study lock");
    Check(ShouldKeepStudyModeLock(false, "awaiting_response"),
          "awaiting response enters study lock");
    Check(ShouldKeepStudyModeLock(true, "completed"), "completion keeps study lock");
    Check(ShouldKeepStudyModeLock(true, "abandoned"), "abort keeps study lock");
    Check(ShouldKeepStudyModeLock(true, "expired"), "expiry keeps study lock");
    Check(ShouldKeepStudyModeLock(true, ""), "empty status keeps study lock");
    Check(ShouldKeepStudyModeLock(true, "unknown"), "unknown status keeps study lock");
    Check(!ShouldKeepStudyModeLock(false, "completed"), "terminal status cannot create lock");
}

void TestDeploymentEnvironments() {
    using study_m1::DeploymentEnvironment;

    DeploymentEnvironment environment = DeploymentEnvironment::kProd;
    Check(study_m1::ParseDeploymentEnvironment("dev", &environment) &&
              environment == DeploymentEnvironment::kDev,
          "dev environment parses");
    Check(study_m1::ParseDeploymentEnvironment("prod", &environment) &&
              environment == DeploymentEnvironment::kProd,
          "prod environment parses");
    Check(!study_m1::ParseDeploymentEnvironment("DEV", &environment),
          "environment names are canonical and case-sensitive");
    Check(!study_m1::ParseDeploymentEnvironment("staging", &environment),
          "unknown environment is rejected");
    Check(!study_m1::ParseDeploymentEnvironment("dev", nullptr),
          "null environment output is rejected");
    Check(study_m1::DeploymentEnvironmentName(DeploymentEnvironment::kDev) == "dev" &&
              study_m1::DeploymentEnvironmentName(DeploymentEnvironment::kProd) == "prod",
          "environment names are canonical");
    Check(study_m1::DeploymentEnvironmentLabel(DeploymentEnvironment::kDev) == "DEV" &&
              study_m1::DeploymentEnvironmentLabel(DeploymentEnvironment::kProd) == "PROD",
          "environment labels are canonical");
    Check(study_m1::CacheEnvironmentMatches("dev", DeploymentEnvironment::kDev) &&
              !study_m1::CacheEnvironmentMatches("prod", DeploymentEnvironment::kDev),
          "cache environment must match the active environment");
    Check(!study_m1::CacheEnvironmentMatches("", DeploymentEnvironment::kProd) &&
              !study_m1::CacheEnvironmentMatches("unknown", DeploymentEnvironment::kProd),
          "missing or invalid cache environment fails closed");
}

void TestSha256() {
    Check(study_m1::Sha256Hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "empty SHA-256");
    Check(study_m1::Sha256Hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "abc SHA-256");
    uint64_t timestamp = 0;
    Check(
        study_m1::ParseUtcIso8601("2026-12-18T00:00:00Z", &timestamp) && timestamp == 1797552000ULL,
        "UTC timestamp without milliseconds");
    Check(study_m1::ParseUtcIso8601("2026-12-18T00:00:00.000Z", &timestamp) &&
              timestamp == 1797552000ULL,
          "UTC timestamp with milliseconds");
    Check(!study_m1::ParseUtcIso8601("2026-02-30T00:00:00Z", &timestamp),
          "invalid calendar date rejected");
    Check(!study_m1::ParseUtcIso8601("2026-12-18T00:00:00+08:00", &timestamp),
          "non-UTC timestamp rejected");
}

void TestPageClassification() {
    using study_m1::ClassifyPageResponse;
    using study_m1::PageDisposition;
    constexpr int64_t kBytes = study_m1::kPageBytes;

    std::string error;
    Check(ClassifyPageResponse(200, kBytes, "application/octet-stream", "", "\"v1\"", false,
                               &error) == PageDisposition::kAccept,
          "valid page");
    Check(error.empty(), "valid page clears error");
    Check(ClassifyPageResponse(200, kBytes, "application/octet-stream", "identity", "\"v1\"", false,
                               &error) == PageDisposition::kAccept,
          "identity encoding");
    Check(ClassifyPageResponse(200, kBytes, "application/octet-stream; charset=binary", "",
                               "\"v1\"", false, &error) == PageDisposition::kAccept,
          "content type with parameter");
    Check(ClassifyPageResponse(200, kBytes - 1, "application/octet-stream", "", "\"v1\"", false,
                               &error) == PageDisposition::kInvalid,
          "short page");
    Check(ClassifyPageResponse(200, kBytes, "application/json", "", "\"v1\"", false, &error) ==
              PageDisposition::kInvalid,
          "JSON cannot be painted");
    Check(ClassifyPageResponse(200, kBytes, "application/octet-stream", "gzip", "\"v1\"", false,
                               &error) == PageDisposition::kInvalid,
          "compressed page");
    Check(ClassifyPageResponse(200, kBytes, "application/octet-stream", "", "", false, &error) ==
              PageDisposition::kInvalid,
          "missing ETag");
    Check(ClassifyPageResponse(304, 0, "", "", "\"v1\"", true, &error) ==
              PageDisposition::kNotModified,
          "304 with same cached page");
    Check(
        ClassifyPageResponse(304, 0, "", "", "\"v1\"", false, &error) == PageDisposition::kInvalid,
        "304 without cached page");
    Check(ClassifyPageResponse(409, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kStale,
          "stale page");
    Check(ClassifyPageResponse(410, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kExpired,
          "expired page");
    Check(ClassifyPageResponse(401, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kUnauthorized,
          "unauthorized page");
    Check(ClassifyPageResponse(403, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kUnauthorized,
          "forbidden page");
    Check(ClassifyPageResponse(429, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kUnavailable,
          "rate limited page");
    Check(ClassifyPageResponse(503, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kUnavailable,
          "unavailable page");
    Check(ClassifyPageResponse(404, -1, "application/json", "", "", false, &error) ==
              PageDisposition::kInvalid,
          "unknown page");
}

void TestEventQueue() {
    study_m1::DeviceEventQueue queue(2);
    std::string first_id;
    std::string error;
    Check(queue.Add("request_audio_replay", "{\"source\":\"key\"}", &first_id, &error),
          "add replay event");
    Check(first_id.size() >= 8 && first_id.rfind("evt_", 0) == 0, "event id format");

    std::string payload;
    std::string sent_id;
    Check(queue.NextForSend(&payload, &sent_id), "first event deliverable");
    Check(sent_id == first_id, "event id stable before ACK");
    Check(payload.find("\"type\":\"device.event\"") != std::string::npos, "event type");
    Check(payload.find("\"name\":\"request_audio_replay\"") != std::string::npos, "event action");
    Check(payload.find("\"seq\":1") != std::string::npos, "event sequence");
    Check(queue.NextForSend(&payload, &sent_id) && sent_id == first_id,
          "same event retried with same id");

    Check(queue.Reject(first_id, true), "retryable rejection accepted");
    Check(queue.HasDeliverable() && queue.PendingCount() == 1, "retryable event retained");

    std::string second_id;
    Check(queue.Add("resume_session", "{\"source\":\"key\"}", &second_id, &error),
          "add second event");
    Check(queue.NextForSend(&payload, &sent_id) && sent_id == first_id,
          "head event remains oldest");
    Check(!queue.Add("request_audio_replay", "{\"source\":\"key\"}", nullptr, &error),
          "capacity bounded");

    Check(queue.Acknowledge(first_id), "ACK first event");
    Check(queue.PendingCount() == 1, "ACK removes event");
    Check(queue.NextForSend(&payload, &sent_id) && sent_id == second_id, "next event after ACK");
    Check(queue.Acknowledge(first_id) == false, "duplicate ACK is harmless");
    Check(queue.Reject(second_id, false), "terminal rejection accepted");
    Check(queue.PendingCount() == 0 && !queue.HasDeliverable(),
          "non-retryable error removes impossible event");

    std::string replay_id;
    std::string resume_id;
    Check(queue.Add("request_audio_replay", "{\"source\":\"key\"}", &replay_id, &error),
          "queue replay after empty");
    Check(queue.AddFront("resume_session", "{\"source\":\"reconnect\",\"session_id\":\"ses_0001\"}",
                         &resume_id, &error),
          "prepend resume before pending replay");
    Check(queue.NextForSend(&payload, &sent_id) && sent_id == resume_id,
          "prepended resume is sent first");
    Check(queue.Acknowledge(resume_id), "ACK prepended resume");
    Check(queue.NextForSend(&payload, &sent_id) && sent_id == replay_id,
          "original pending event follows resume");
    Check(queue.Acknowledge(replay_id), "ACK pending replay");
    std::string front_name;
    Check(!queue.FrontName(&front_name), "front name empty after drain");

    Check(!queue.Add("Bad Name", "{\"source\":\"key\"}", nullptr, &error), "invalid event name");
    Check(!queue.Add("request_audio_replay", "[]", nullptr, &error), "payload must be object");
    Check(!queue.Add("request_audio_replay", std::string(study_m1::kMaxEventPayloadBytes + 1, ' '),
                     nullptr, &error),
          "payload size bounded");
}

void TestPersistentEventQueue() {
    MemoryBlobStore store;
    std::string first_id;
    std::string second_id;
    std::string error;
    {
        study_m1::DeviceEventQueue queue(2);
        Check(queue.AttachStore(&store, &error), "attach persistent event store");
        Check(queue.Add("request_audio_replay", "{\"source\":\"key\"}", &first_id, &error),
              "persist first event");
        Check(queue.Add("resume_session", "{\"source\":\"reconnect\",\"session_id\":\"ses_0001\"}",
                        &second_id, &error),
              "persist second event");
        Check(store.values.count("events") == 1, "single bounded outbox record");
        Check(queue.Reject(first_id, true), "retryable reject keeps head");
    }
    {
        study_m1::DeviceEventQueue restored(2);
        Check(restored.AttachStore(&store, &error), "restore event queue");
        Check(error.empty(), "restored queue record is valid");
        std::string json;
        std::string sent_id;
        Check(restored.PendingCount() == 2, "restart restores pending count");
        Check(restored.NextForSend(&json, &sent_id), "restored queue has deliverable event");
        Check(sent_id == first_id, "restart preserves pending event id");
        Check(json.find("\"seq\":1") != std::string::npos,
              "restart preserves pending event sequence");
        Check(restored.Acknowledge(first_id), "ack persisted event");
        Check(restored.PendingCount() == 1, "ack leaves second event");
        Check(restored.Reject(second_id, false), "terminal reject removes event");
        Check(store.values.count("events") == 0, "empty queue removes outbox record");
    }
    {
        study_m1::DeviceEventQueue after_ack(2);
        Check(after_ack.AttachStore(&store, &error) && after_ack.PendingCount() == 0,
              "acked events do not return after restart");
    }

    store.values["events"] = "M1EQ-corrupt";
    {
        study_m1::DeviceEventQueue recovered(2);
        error.clear();
        Check(recovered.AttachStore(&store, &error), "corrupt record still permits startup");
        Check(recovered.PendingCount() == 0 && !error.empty(), "corrupt record discarded");
        std::string replay_id;
        Check(recovered.Add("request_audio_replay", "{\"source\":\"key\"}", &replay_id, &error),
              "queue usable after corrupt record recovery");
        Check(store.values.count("events") == 1, "replacement record persisted");
    }

    store.values.erase("events");
    store.fail_writes = true;
    {
        study_m1::DeviceEventQueue queue(1);
        Check(queue.AttachStore(&store, &error), "attach store while writes fail");
        error.clear();
        Check(!queue.Add("request_audio_replay", "{\"source\":\"key\"}", nullptr, &error),
              "failed persistence rejects new event");
        Check(queue.PendingCount() == 0 && error == "persistent event store unavailable",
              "failed persistence rolls back memory");
    }

    store.fail_writes = false;
    store.values.erase("events");
    {
        study_m1::DeviceEventQueue queue(1);
        Check(queue.AttachStore(&store, &error), "attach store for ack rollback");
        std::string id;
        Check(queue.Add("request_audio_replay", "{\"source\":\"key\"}", &id, &error),
              "persist event before ack");
        store.fail_writes = true;
        Check(!queue.Acknowledge(id), "failed ack persistence is reported");
        Check(queue.PendingCount() == 1, "failed ack keeps event in memory");
        Check(!queue.Reject(id, false), "failed terminal reject persistence is reported");
        Check(queue.PendingCount() == 1, "failed terminal reject keeps event in memory");
        store.fail_writes = false;
    }
}

void TestPersistentPageCache() {
    using study_m1::PageCacheLoadResult;
    MemoryBlobStore store;
    study_m1::DevicePageCache cache;
    std::string error;
    Check(cache.AttachStore(&store, &error), "attach page cache");
    std::vector<uint8_t> frame(study_m1::kPageBytes, 0x5a);
    frame[17] = 0xa5;
    Check(cache.Store("page_0001", "math_question", "\"v1\"", "eink-learning-v3", frame.data(),
                      frame.size(), 1797638400ULL, 7, &error),
          "persist reviewed question page");
    Check(!cache.Store("page_0001", "dictation_complete", "\"v1\"", "eink-learning-v3",
                       frame.data(), frame.size(), 1797638400ULL, 7, &error),
          "reject answer page cache");
    Check(!cache.Store("page_0001", "math_retry", "\"v1\"", "eink-learning-v3", frame.data(),
                       frame.size(), 1797638400ULL, 7, &error),
          "reject revealed answer page cache");
    Check(!cache.Store("page_0001", "math_question", "\"v1\"", "eink-learning-v4", frame.data(),
                       frame.size(), 1797638400ULL, 7, &error),
          "reject unsupported layout on store");

    std::vector<uint8_t> loaded(study_m1::kPageBytes, 0);
    study_m1::PageCacheMetadata metadata;
    Check(cache.Load("page_0001", "eink-learning-v3", 7, 1797552000ULL, loaded.data(), &metadata,
                     &error) == PageCacheLoadResult::kHit,
          "load verified page cache");
    Check(loaded == frame && metadata.page_id == "page_0001" && metadata.cache_epoch == 7 &&
              metadata.sha256.size() == 64,
          "cache restores exact frame and metadata");
    Check(cache.Load("page_0002", "eink-learning-v3", 7, 1797552000ULL, loaded.data(), nullptr,
                     &error) == PageCacheLoadResult::kMiss,
          "different page never reuses cached frame");
    Check(store.values.count("page") == 1, "page-specific miss preserves cached page");

    Check(cache.Load("page_0001", "eink-learning-v3", 7, 1797638400ULL, loaded.data(), nullptr,
                     &error) == PageCacheLoadResult::kExpired,
          "expired page is rejected");
    Check(store.values.count("page") == 0, "expired page is deleted");
    Check(cache.Store("page_0001", "dictation_prompt", "\"v1\"", "eink-learning-v3", frame.data(),
                      frame.size(), 1797638400ULL, 7, &error),
          "persist prompt page again");
    Check(cache.Load("page_0001", "eink-learning-v3", 8, 1797552000ULL, loaded.data(), nullptr,
                     &error) == PageCacheLoadResult::kEpochChanged,
          "cache epoch change invalidates page");
    Check(store.values.count("page") == 0, "epoch change deletes page");

    Check(cache.Store("page_0001", "math_hint", "\"v2\"", "eink-learning-v3", frame.data(),
                      frame.size(), 1797638400ULL, 8, &error),
          "persist hint page");
    Check(cache.Load("page_0001", "eink-learning-v4", 8, 1797552000ULL, loaded.data(), nullptr,
                     &error) == PageCacheLoadResult::kLayoutUnsupported,
          "unknown layout is rejected");

    Check(cache.Store("page_0001", "math_question", "\"v3\"", "eink-learning-v3", frame.data(),
                      frame.size(), 1797638400ULL, 8, &error),
          "persist page for corruption check");
    std::string damaged = store.values["page"];
    damaged[damaged.size() - 20] ^= 0x01;
    store.values["page"] = damaged;
    Check(cache.Load("page_0001", "eink-learning-v3", 8, 1797552000ULL, loaded.data(), nullptr,
                     &error) == PageCacheLoadResult::kCorrupt,
          "frame corruption is detected");
    Check(store.values.count("page") == 0, "corrupt cache is deleted");

    Check(cache.Store("page_0001", "math_question", "\"v4\"", "eink-learning-v3", frame.data(),
                      frame.size(), 1797638400ULL, 8, &error),
          "persist page for untrusted clock check");
    Check(cache.Load("page_0001", "eink-learning-v3", 8, 100, loaded.data(), nullptr, &error) ==
              PageCacheLoadResult::kExpired,
          "untrusted device clock cannot unlock offline cache");

    uint64_t epoch = 0;
    Check(study_m1::SavePersistedCacheEpoch(&store, 12, &error) &&
              study_m1::LoadPersistedCacheEpoch(&store, &epoch, &error) && epoch == 12,
          "cache epoch persists independently");
    Check(study_m1::ClearPersistedCacheEpoch(&store), "cache epoch clears");
    Check(study_m1::LoadPersistedCacheEpoch(&store, &epoch, &error) && epoch == 0,
          "cleared cache epoch resets to unknown");

    error.clear();
    Check(study_m1::SavePersistedCacheEpoch(&store, 13, &error),
          "cache epoch saves before revocation fallback");
    store.fail_erases = true;
    Check(study_m1::ClearPersistedCacheEpoch(&store),
          "revocation falls back to a checksummed tombstone");
    Check(store.values.count("epoch") == 1, "revocation tombstone is durable");
    error.clear();
    Check(study_m1::LoadPersistedCacheEpoch(&store, &epoch, &error) && epoch == 0 && error.empty(),
          "tombstone keeps cache epoch untrusted without a parse error");
    store.fail_erases = false;
    Check(study_m1::SavePersistedCacheEpoch(&store, 14, &error) &&
              study_m1::LoadPersistedCacheEpoch(&store, &epoch, &error) && epoch == 14,
          "new epoch replaces a revocation tombstone");
    store.fail_writes = true;
    Check(!study_m1::ClearPersistedCacheEpoch(&store),
          "failed erase and tombstone write are reported");
}

}  // namespace

int main() {
    TestOpaqueId();
    TestAgentUrls();
    TestStudyModeLock();
    TestDeploymentEnvironments();
    TestSha256();
    TestPageClassification();
    TestEventQueue();
    TestPersistentEventQueue();
    TestPersistentPageCache();
    std::cout << "m1_device_core host tests passed\n";
    return 0;
}
