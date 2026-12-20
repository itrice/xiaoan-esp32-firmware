#include "study/m1_device_core.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(1);
    }
}

void TestOpaqueId() {
    using study_m1::IsOpaqueId;
    Check(IsOpaqueId("page_0001"), "underscore opaque id");
    Check(IsOpaqueId("aud-12345678"), "hyphen opaque id");
    Check(!IsOpaqueId("short"), "too short");
    Check(!IsOpaqueId("page/0000001"), "path separator");
    Check(!IsOpaqueId("page.0000001"), "dot is not opaque id syntax");
    Check(!IsOpaqueId("page_000000 1"), "space");
    Check(!IsOpaqueId(std::string(129, 'a')), "too long");
}

void TestAgentUrls() {
    using study_m1::IsAgentAudioUrl;
    using study_m1::IsAgentOriginUrl;
    const std::string origin = "http://192.168.1.66:18100";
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

}  // namespace

int main() {
    TestOpaqueId();
    TestAgentUrls();
    TestPageClassification();
    TestEventQueue();
    std::cout << "m1_device_core host tests passed\n";
    return 0;
}
