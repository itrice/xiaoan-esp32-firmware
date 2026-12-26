#include "study_client.h"

#if CONFIG_STUDY_M1_CORE
#include "m1_device_config.h"
#include "m1_device_core.h"
#endif
#include "settings.h"

#include <esp_http_client.h>
#include <esp_log.h>

#include <cJSON.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#define TAG "StudyClient"

namespace {

// Learning backend. PROD serves every endpoint the device needs (queue, page,
// dictation, OGG audio); the k3s dev NodePort does not. The .home.arpa hostname
// only resolves through a Windows hosts entry, so the device cannot use it.
constexpr char kDefaultBaseUrl[] = "http://192.168.1.66:3000";
constexpr char kNamespace[] = "study";
constexpr char kBaseUrlKey[] = "base_url";
constexpr int kHttpTimeoutMs = 10000;
constexpr size_t kMaxQueueBytes = 256 * 1024;

std::string JsonString(const cJSON* object, const char* key) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        return item->valuestring;
    }
    return {};
}

int JsonInt(const cJSON* object, const char* key, int fallback) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (cJSON_IsNumber(item)) {
        return static_cast<int>(item->valuedouble);
    }
    return fallback;
}

std::string HttpHeader(esp_http_client_handle_t client, const char* name) {
    char* value = nullptr;
    if (esp_http_client_get_response_header(client, name, &value) == ESP_OK && value != nullptr) {
        return value;
    }
    return {};
}

std::string TrimHeader(std::string_view value) {
    const size_t begin = value.find_first_not_of(" \t");
    if (begin == std::string_view::npos) {
        return {};
    }
    const size_t end = value.find_last_not_of(" \t");
    return std::string(value.substr(begin, end - begin + 1));
}

bool IsSafeMetadataToken(std::string_view value, size_t max_length) {
    if (value.empty() || value.size() > max_length) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        const unsigned char value = static_cast<unsigned char>(character);
        return value >= 0x21 && value <= 0x7e;
    });
}

bool ParsePositiveDecimal(std::string_view value, uint64_t* result) {
    if (value.empty() || result == nullptr) {
        return false;
    }
    uint64_t parsed = 0;
    for (char character : value) {
        if (character < '0' || character > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(character - '0');
        if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
            return false;
        }
        parsed = parsed * 10 + digit;
    }
    if (parsed == 0) {
        return false;
    }
    *result = parsed;
    return true;
}

int PublicJsonRequest(const char* method, const std::string& url, const std::string& body,
                      const std::vector<std::pair<const char*, std::string>>& headers,
                      std::string& response_body, std::string& error) {
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return -1;
    }
    esp_http_client_set_method(
        client, std::strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    for (const auto& header : headers) {
        esp_http_client_set_header(client, header.first, header.second.c_str());
    }
    const bool has_body = std::strcmp(method, "POST") == 0;
    int status = -1;
    bool ok = false;
    if (esp_http_client_open(client, has_body ? static_cast<int>(body.size()) : 0) != ESP_OK) {
        error = "cannot connect to agent";
    } else {
        if (has_body && !body.empty()) {
            const int written =
                esp_http_client_write(client, body.data(), static_cast<int>(body.size()));
            if (written != static_cast<int>(body.size())) {
                error = "request body write failed";
            }
        }
        if (error.empty()) {
            esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            char chunk[512];
            while (true) {
                const int read = esp_http_client_read(client, chunk, sizeof(chunk));
                if (read < 0) {
                    error = "response read failed";
                    break;
                }
                if (read == 0) {
                    ok = true;
                    break;
                }
                response_body.append(chunk, static_cast<size_t>(read));
                if (response_body.size() > 8192) {
                    error = "response too large";
                    break;
                }
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ok ? status : -1;
}

}  // namespace

std::string StudyItem::UrlFor(const std::string& mode) const {
    const std::string& configured = (mode == "answer") ? answer_url : question_url;
    if (!configured.empty()) {
        return configured;
    }
    return "/api/eink/page?id=" + id + "&mode=" + mode;
}

StudyClient& StudyClient::GetInstance() {
    static StudyClient instance;
    return instance;
}

std::string StudyClient::LoadBaseUrl() const {
    Settings settings(kNamespace);
    std::string url = settings.GetString(kBaseUrlKey, kDefaultBaseUrl);
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

std::string StudyClient::base_url() const {
    if (base_url_.empty()) {
        base_url_ = LoadBaseUrl();
    }
    return base_url_;
}

void StudyClient::SetBaseUrl(const std::string& base_url) {
    std::string url = base_url;
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    base_url_ = url;
    Settings settings(kNamespace, true);
    settings.SetString(kBaseUrlKey, url);
    ESP_LOGI(TAG, "study base url: %s", url.c_str());
}

std::string StudyClient::Resolve(const std::string& path) const {
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
        return path;
    }
    return base_url() + path;
}

bool StudyClient::FetchQueue(int limit, StudyQueue& out, std::string& error) {
    out.items.clear();
    out.updated_at.clear();

    const std::string url = Resolve("/api/eink/queue?limit=" + std::to_string(limit));

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 2048;
    config.buffer_size_tx = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return false;
    }

    std::string body;
    bool ok = false;
    if (esp_http_client_open(client, 0) != ESP_OK) {
        error = "cannot connect to " + url;
    } else {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status != 200) {
            error = "queue http " + std::to_string(status);
        } else {
            char chunk[256];
            while (true) {
                const int read = esp_http_client_read(client, chunk, sizeof(chunk));
                if (read < 0) {
                    error = "queue read failed";
                    break;
                }
                if (read == 0) {
                    ok = true;
                    break;
                }
                body.append(chunk, static_cast<size_t>(read));
                if (body.size() > kMaxQueueBytes) {
                    error = "queue response too large";
                    break;
                }
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);

    if (!ok) {
        return false;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "queue is not valid json";
        return false;
    }

    const cJSON* items = cJSON_GetObjectItem(root, "items");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        error = "queue has no items[]";
        return false;
    }

    const cJSON* updated = cJSON_GetObjectItem(root, "updatedAt");
    if (cJSON_IsString(updated) && updated->valuestring != nullptr) {
        out.updated_at = updated->valuestring;
    }

    int index = 0;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach (item, items) {
        if (static_cast<int>(out.items.size()) >= limit) {
            break;
        }
        index++;

        StudyItem entry;
        const cJSON* id = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsString(id) && id->valuestring != nullptr) {
            entry.id = id->valuestring;
        } else if (cJSON_IsNumber(id)) {
            entry.id = std::to_string(static_cast<long long>(id->valuedouble));
        }
        if (entry.id.empty()) {
            continue;
        }

        entry.seq = JsonInt(item, "seq", JsonInt(item, "index", index));
        entry.etag = JsonString(item, "etag");
        entry.subject = JsonString(item, "subject");
        entry.title = JsonString(item, "title");
        if (entry.title.empty()) {
            entry.title = JsonString(item, "kp");
        }
        entry.has_photo = cJSON_IsTrue(cJSON_GetObjectItem(item, "hasPhoto"));
        entry.part_count = JsonInt(item, "partCount", 1);
        if (entry.part_count < 1) {
            entry.part_count = 1;
        }
        entry.question_url = JsonString(item, "questionUrl");
        if (entry.question_url.empty()) {
            entry.question_url = JsonString(item, "question_url");
        }
        entry.answer_url = JsonString(item, "answerUrl");
        if (entry.answer_url.empty()) {
            entry.answer_url = JsonString(item, "answer_url");
        }

        out.items.push_back(std::move(entry));
    }

    cJSON_Delete(root);
    return true;
}

int StudyClient::FetchPage(const std::string& path_or_url, const std::string& etag, uint8_t* frame,
                           std::string& response_etag, std::string& error) {
    if (frame == nullptr) {
        error = "null page buffer";
        return -1;
    }
    response_etag.clear();

    const std::string url = Resolve(path_or_url);

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return -1;
    }
    // Vocab pages have a browser-facing route at the same path. The backend
    // selects the 800x480 1bpp body only when the client explicitly asks for
    // binary data; without this header it returns the frontend HTML shell.
    esp_http_client_set_header(client, "Accept", "application/octet-stream");
    if (!etag.empty()) {
        esp_http_client_set_header(client, "If-None-Match", etag.c_str());
    }

    int result = -1;
    if (esp_http_client_open(client, 0) != ESP_OK) {
        error = "cannot connect to " + url;
    } else {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        const int64_t content_length = esp_http_client_get_content_length(client);

        if (status == 304) {
            result = 0;
        } else if (status != 200) {
            error = "page http " + std::to_string(status);
        } else if (content_length > 0 && content_length != kPageBytes) {
            error = "page is " + std::to_string(content_length) + " bytes, expected " +
                    std::to_string(kPageBytes);
        } else {
            int total = 0;
            while (total < kPageBytes) {
                const int read = esp_http_client_read(
                    client, reinterpret_cast<char*>(frame) + total, kPageBytes - total);
                if (read <= 0) {
                    break;
                }
                total += read;
            }
            if (total == kPageBytes) {
                result = 1;
                // The live backend answers with a quoted ETag; keep it verbatim and
                // send it back unchanged in If-None-Match.
                char* etag_value = nullptr;
                if (esp_http_client_get_response_header(client, "ETag", &etag_value) == ESP_OK &&
                    etag_value != nullptr) {
                    response_etag = etag_value;
                }
            } else {
                error = "short page: " + std::to_string(total) + " of " +
                        std::to_string(kPageBytes) + " bytes";
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return result;
}

std::string StudyClient::AudioUrl(const std::string& id, const std::string& subject) const {
    // Sits next to queue/page under the same /api/eink prefix. The live backend
    // answers 404 here today, so dictation playback is expected to fail until the
    // audio endpoint is implemented server side.
    std::string path = "/api/eink/audio?id=" + id;
    if (!subject.empty()) {
        path += "&subject=" + subject;
    }
    return Resolve(path);
}

bool StudyClient::FetchDictation(const std::string& subject, const std::string& scope, int limit,
                                 std::vector<DictationItem>& out, std::string& error) {
    out.clear();

    std::string path = "/api/vocab/dictation?subject=" + subject;
    if (!scope.empty()) {
        path += "&scope=" + scope;
    }
    const std::string url = Resolve(path);

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 2048;
    config.buffer_size_tx = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return false;
    }

    std::string body;
    bool ok = false;
    if (esp_http_client_open(client, 0) != ESP_OK) {
        error = "cannot connect to " + url;
    } else {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status != 200) {
            error = "dictation http " + std::to_string(status);
        } else {
            char chunk[256];
            while (true) {
                const int read = esp_http_client_read(client, chunk, sizeof(chunk));
                if (read < 0) {
                    error = "dictation read failed";
                    break;
                }
                if (read == 0) {
                    ok = true;
                    break;
                }
                body.append(chunk, static_cast<size_t>(read));
                if (body.size() > kMaxQueueBytes) {
                    error = "dictation response too large";
                    break;
                }
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);

    if (!ok) {
        return false;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "dictation is not valid json";
        return false;
    }
    const cJSON* items = cJSON_GetObjectItem(root, "items");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        error = "dictation has no items[]";
        return false;
    }

    const cJSON* item = nullptr;
    cJSON_ArrayForEach (item, items) {
        if (static_cast<int>(out.size()) >= limit) {
            break;
        }
        DictationItem entry;
        entry.item_id = JsonInt(item, "itemId", 0);
        if (entry.item_id <= 0) {
            continue;
        }
        entry.subject = JsonString(item, "subject");
        if (entry.subject.empty()) {
            entry.subject = subject;
        }
        entry.prompt = JsonString(item, "prompt");
        entry.list_type = JsonString(item, "listType");
        out.push_back(std::move(entry));
    }

    cJSON_Delete(root);
    if (out.empty()) {
        error = "dictation queue is empty";
        return false;
    }
    return true;
}

std::string StudyClient::DictationAudioUrl(const std::string& subject, int item_id) const {
    return Resolve("/api/eink/audio?subject=" + subject + "&id=" + std::to_string(item_id));
}

#if CONFIG_STUDY_M1_CORE
int StudyClient::FetchM1Page(const std::string& page_id, const std::string& etag, uint8_t* frame,
                             M1PageResponseMetadata& response_metadata, std::string& error,
                             const std::string& text_scale) {
    if (!study_m1::IsOpaqueId(page_id)) {
        error = "invalid page id";
        return -1;
    }
    if (text_scale != "xsmall" && text_scale != "small" && text_scale != "default" &&
        text_scale != "large" && text_scale != "xlarge") {
        error = "invalid text scale";
        return -1;
    }
    return FetchM1Frame("/device/v1/pages/" + page_id + "?text_scale=" + text_scale, etag, frame,
                        nullptr, &response_metadata, true, error);
}

int StudyClient::FetchM1Home(const std::string& etag, uint8_t* frame, std::string& response_etag,
                             std::string& error) {
    return FetchM1Frame("/device/v1/home", etag, frame, &response_etag, nullptr, false, error);
}

int StudyClient::FetchM1Frame(const std::string& resource_path, const std::string& etag,
                              uint8_t* frame, std::string* response_etag,
                              M1PageResponseMetadata* response_metadata, bool require_page_metadata,
                              std::string& error) {
    error.clear();
    if (response_etag != nullptr) {
        response_etag->clear();
    }
    if (response_metadata != nullptr) {
        *response_metadata = {};
    }
    if (frame == nullptr) {
        error = "null page buffer";
        return -1;
    }
    study_m1::DeviceConfig config_values;
    if (!study_m1::LoadDeviceConfig(&config_values, &error)) {
        return -4;
    }
    const std::string url = config_values.agent_origin + resource_path;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return -1;
    }
    const std::string authorization = "Bearer " + config_values.device_token;
    esp_http_client_set_header(client, "Accept", "application/octet-stream");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "Authorization", authorization.c_str());
    esp_http_client_set_header(client, "Device-Id", config_values.device_id.c_str());
    if (!etag.empty()) {
        esp_http_client_set_header(client, "If-None-Match", etag.c_str());
    }
    int result = -5;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        // fetch_headers returns the Content-Length (0 for chunked responses),
        // not an esp_err_t. Only negative values indicate an error.
        if (esp_http_client_fetch_headers(client) < 0) {
            error = "cannot read page response headers";
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return -5;
        }
        const int status = esp_http_client_get_status_code(client);
        const bool chunked = esp_http_client_is_chunked_response(client);
        const int64_t content_length = chunked ? -1 : esp_http_client_get_content_length(client);
        std::string etag_value = TrimHeader(HttpHeader(client, "ETag"));
        if (etag_value.empty()) {
            etag_value = TrimHeader(HttpHeader(client, "X-Etag"));
        }
        M1PageResponseMetadata page_metadata;
        page_metadata.etag = etag_value;
        bool metadata_valid = true;
        if (require_page_metadata && (status == 200 || status == 304)) {
            page_metadata.layout_version = TrimHeader(HttpHeader(client, "X-Layout-Version"));
            page_metadata.page_type = TrimHeader(HttpHeader(client, "X-Page-Type"));
            std::string expires_at = TrimHeader(HttpHeader(client, "X-Page-Expires-At"));
            std::string cache_epoch = TrimHeader(HttpHeader(client, "X-Cache-Epoch"));
            metadata_valid = IsSafeMetadataToken(etag_value, 256) &&
                             page_metadata.layout_version == study_m1::kLearningPageLayoutVersion &&
                             study_m1::IsKnownPageType(page_metadata.page_type) &&
                             study_m1::ParseUtcIso8601(expires_at, &page_metadata.expires_at) &&
                             ParsePositiveDecimal(cache_epoch, &page_metadata.cache_epoch);
            if (!metadata_valid) {
                error = "invalid M1 page metadata";
            }
        }
        const auto disposition =
            metadata_valid
                ? study_m1::ClassifyPageResponse(
                      status, content_length, HttpHeader(client, "Content-Type"),
                      HttpHeader(client, "Content-Encoding"), etag_value, !etag.empty(), &error)
                : study_m1::PageDisposition::kInvalid;
        if (disposition == study_m1::PageDisposition::kAccept && status == 200) {
            int total = 0;
            bool read_failed = false;
            while (total < kPageBytes) {
                const int read = esp_http_client_read(
                    client, reinterpret_cast<char*>(frame) + total, kPageBytes - total);
                if (read < 0) {
                    read_failed = true;
                    break;
                }
                if (read == 0) {
                    break;
                }
                total += read;
            }
            if (read_failed) {
                error = "page read failed";
                result = -5;
            } else if (total != kPageBytes) {
                error = total < kPageBytes ? "short page" : "oversized page";
                result = total < kPageBytes ? -5 : -1;
            } else if (chunked) {
                char extra = 0;
                const int extra_read = esp_http_client_read(client, &extra, 1);
                if (extra_read < 0) {
                    error = "page read failed";
                    result = -5;
                } else if (extra_read != 0) {
                    error = extra_read > 0 ? "oversized page" : "page read failed";
                    result = extra_read > 0 ? -1 : -5;
                } else {
                    if (response_etag != nullptr) {
                        *response_etag = etag_value;
                    }
                    if (response_metadata != nullptr) {
                        *response_metadata = page_metadata;
                    }
                    result = 1;
                }
            } else {
                if (response_etag != nullptr) {
                    *response_etag = etag_value;
                }
                if (response_metadata != nullptr) {
                    *response_metadata = page_metadata;
                }
                result = 1;
            }
        } else if (disposition == study_m1::PageDisposition::kAccept) {
            error = "unexpected page status";
            result = -1;
        } else if (disposition == study_m1::PageDisposition::kNotModified) {
            if (response_metadata != nullptr) {
                *response_metadata = page_metadata;
            }
            result = 0;
        } else if (disposition == study_m1::PageDisposition::kStale) {
            result = -2;
        } else if (disposition == study_m1::PageDisposition::kExpired) {
            result = -3;
        } else if (disposition == study_m1::PageDisposition::kUnauthorized) {
            result = -4;
        } else if (disposition == study_m1::PageDisposition::kUnavailable) {
            result = -5;
        } else if (disposition == study_m1::PageDisposition::kInvalid) {
            if (error.empty()) {
                error = "invalid page response";
            }
            result = -1;
        } else if (error.empty()) {
            error = "page http " + std::to_string(status);
            result = -1;
        }
        esp_http_client_close(client);
    } else {
        error = "cannot connect to agent";
        result = -5;
    }
    esp_http_client_cleanup(client);
    return result;
}

std::string StudyClient::M1AudioUrl(const std::string& audio_id, const std::string& rate) const {
    if (rate != "normal" || !study_m1::IsOpaqueId(audio_id)) {
        return {};
    }
    study_m1::DeviceConfig config;
    std::string error;
    if (!study_m1::LoadDeviceConfig(&config, &error)) {
        return {};
    }
    return config.agent_origin + "/device/v1/audio/" + audio_id + "?rate=" + rate;
}

std::string StudyClient::M1MediaUrl(const std::string& media_id) const {
    if (!study_m1::IsMediaId(media_id)) {
        return {};
    }
    study_m1::DeviceConfig config;
    std::string error;
    if (!study_m1::LoadDeviceConfig(&config, &error)) {
        return {};
    }
    return config.agent_origin + "/device/v1/media/" + media_id;
}

bool StudyClient::CreateM1PairingClaim(M1PairingClaim& out, std::string& error) {
    error.clear();
    out = {};
    std::string origin;
    if (!study_m1::LoadAgentOrigin(&origin, &error)) {
        return false;
    }
    std::string body;
    const int status = PublicJsonRequest(
        "POST", origin + "/device/v1/pairing/claims", R"({"name":"小安学习终端","kind":"eink"})",
        {{"Accept", "application/json"}, {"Content-Type", "application/json"}}, body, error);
    if (status != 201) {
        if (error.empty()) {
            error = "pairing create http " + std::to_string(status);
        }
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "pairing response is not valid json";
        return false;
    }
    out.claim_id = JsonString(root, "claimId");
    out.poll_secret = JsonString(root, "pollSecret");
    out.expires_at = JsonString(root, "expiresAt");
    cJSON_Delete(root);
    if (out.claim_id.empty() || out.poll_secret.empty()) {
        error = "pairing response missing credentials";
        return false;
    }
    return true;
}

int StudyClient::FetchM1PairingPage(const M1PairingClaim& claim, uint8_t* frame,
                                    std::string& error) {
    error.clear();
    if (frame == nullptr || claim.claim_id.empty() || claim.poll_secret.empty()) {
        error = "invalid pairing page request";
        return -1;
    }
    std::string origin;
    if (!study_m1::LoadAgentOrigin(&origin, &error)) {
        return -1;
    }
    const std::string url = origin + "/device/v1/pairing/claims/" + claim.claim_id + "/page";
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "http client init failed";
        return -1;
    }
    esp_http_client_set_header(client, "Accept", "application/octet-stream");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "X-Pairing-Claim-Secret", claim.poll_secret.c_str());
    int result = -1;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            int total = 0;
            while (total < kPageBytes) {
                const int read = esp_http_client_read(
                    client, reinterpret_cast<char*>(frame) + total, kPageBytes - total);
                if (read <= 0) {
                    break;
                }
                total += read;
            }
            if (total == kPageBytes) {
                result = 1;
            } else {
                error = "short pairing page";
            }
        } else {
            error = "pairing page http " + std::to_string(status);
        }
        esp_http_client_close(client);
    } else {
        error = "cannot connect to agent";
    }
    esp_http_client_cleanup(client);
    return result;
}

int StudyClient::PollM1PairingClaim(const M1PairingClaim& claim, std::string& device_id,
                                    std::string& device_token, std::string& error) {
    error.clear();
    device_id.clear();
    device_token.clear();
    std::string origin;
    if (!study_m1::LoadAgentOrigin(&origin, &error)) {
        return -1;
    }
    const std::string body_json = "{\"pollSecret\":\"" + claim.poll_secret + "\"}";
    std::string body;
    const int status = PublicJsonRequest(
        "POST", origin + "/device/v1/pairing/claims/" + claim.claim_id + "/claim", body_json,
        {{"Accept", "application/json"}, {"Content-Type", "application/json"}}, body, error);
    if (status == 202) {
        return 0;
    }
    if (status != 201) {
        if (error.empty()) {
            error = "pairing poll http " + std::to_string(status);
        }
        return -3;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "pairing poll invalid json";
        return -2;
    }
    device_token = JsonString(root, "token");
    const cJSON* device = cJSON_GetObjectItem(root, "device");
    if (cJSON_IsObject(device)) {
        device_id = JsonString(device, "publicId");
    }
    cJSON_Delete(root);
    if (!study_m1::IsOpaqueId(device_id) || device_token.empty() || device_token.size() > 1024 ||
        !study_m1::IsSafeHeaderValue(device_token)) {
        error = "pairing response invalid credentials";
        device_id.clear();
        device_token.clear();
        return -2;
    }
    return 1;
}
#else
int StudyClient::FetchM1Page(const std::string&, const std::string&, uint8_t*,
                             M1PageResponseMetadata&, std::string& error,
                             const std::string&) {
    error = "M1 core is not enabled for this board";
    return -1;
}

std::string StudyClient::M1AudioUrl(const std::string&, const std::string&) const { return {}; }
std::string StudyClient::M1MediaUrl(const std::string&) const { return {}; }
bool StudyClient::CreateM1PairingClaim(M1PairingClaim&, std::string& error) {
    error = "M1 core is not enabled for this board";
    return false;
}
int StudyClient::FetchM1PairingPage(const M1PairingClaim&, uint8_t*, std::string& error) {
    error = "M1 core is not enabled for this board";
    return -1;
}
int StudyClient::PollM1PairingClaim(const M1PairingClaim&, std::string&, std::string&,
                                    std::string& error) {
    error = "M1 core is not enabled for this board";
    return -1;
}
#endif
