#include "study_client.h"

#include <esp_http_client.h>
#include <esp_log.h>

#include <cJSON.h>

#include <cstring>
#include <utility>

#include "settings.h"

#define TAG "StudyClient"

namespace {

// Learning backend. PROD serves every endpoint the device needs (queue, page,
// dictation, OGG audio); the k3s dev NodePort does not. The .home.arpa hostname
// only resolves through a Windows hosts entry, so the device cannot use it.
constexpr char kDefaultBaseUrl[] = "http://192.168.1.66:3000";
constexpr char kNamespace[] = "study";
constexpr char kBaseUrlKey[] = "base_url";
constexpr char kM1Namespace[] = "study_m1";
constexpr char kM1AgentOriginKey[] = "agent_origin";
constexpr char kM1DeviceIdKey[] = "device_id";
constexpr char kM1DeviceTokenKey[] = "device_token";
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
                if (esp_http_client_get_header(client, "ETag", &etag_value) == ESP_OK &&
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

bool StudyClient::LoadM1Config(M1DeviceConfig& out, std::string& error) const {
    Settings settings(kM1Namespace);
    out.agent_origin = settings.GetString(kM1AgentOriginKey, "");
    out.device_id = settings.GetString(kM1DeviceIdKey, "");
    out.device_token = settings.GetString(kM1DeviceTokenKey, "");
    while (!out.agent_origin.empty() && out.agent_origin.back() == '/') {
        out.agent_origin.pop_back();
    }
    if (out.agent_origin.rfind("http://", 0) != 0 &&
        out.agent_origin.rfind("https://", 0) != 0) {
        error = "invalid agent origin";
        return false;
    }
    if (out.device_id.empty() || out.device_token.empty()) {
        error = "missing device credentials";
        return false;
    }
    return true;
}

int StudyClient::FetchM1Page(const std::string& page_id, const std::string& etag, uint8_t* frame,
                             std::string& response_etag, std::string& error) {
    if (frame == nullptr) {
        error = "null page buffer";
        return -1;
    }
    M1DeviceConfig config_values;
    if (!LoadM1Config(config_values, error)) {
        return -4;
    }
    response_etag.clear();
    const std::string url = config_values.agent_origin + "/device/v1/pages/" + page_id;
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
    esp_http_client_set_header(client, "Authorization", authorization.c_str());
    esp_http_client_set_header(client, "Device-Id", config_values.device_id.c_str());
    if (!etag.empty()) {
        esp_http_client_set_header(client, "If-None-Match", etag.c_str());
    }
    int result = -1;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status == 304) {
            result = 0;
        } else if (status == 409 || status == 410 || status == 401 || status == 403) {
            result = status == 409 ? -2 : (status == 410 ? -3 : -4);
            error = "page http " + std::to_string(status);
        } else if (status != 200) {
            error = "page http " + std::to_string(status);
        } else if (!esp_http_client_is_chunked_response(client) &&
                   esp_http_client_get_content_length(client) != kPageBytes) {
            error = "invalid page content length";
        } else {
            char* content_encoding = nullptr;
            if (esp_http_client_get_header(client, "Content-Encoding", &content_encoding) == ESP_OK &&
                content_encoding != nullptr && content_encoding[0] != '\0' &&
                strcmp(content_encoding, "identity") != 0) {
                error = "compressed learning page is not supported";
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return -1;
            }
            int total = 0;
            while (total < kPageBytes) {
                const int read = esp_http_client_read(
                    client, reinterpret_cast<char*>(frame) + total, kPageBytes - total);
                if (read <= 0) {
                    break;
                }
                total += read;
            }
            char* etag_value = nullptr;
            if (total == kPageBytes && esp_http_client_get_header(client, "ETag", &etag_value) == ESP_OK &&
                etag_value != nullptr && etag_value[0] != '\0') {
                response_etag = etag_value;
                result = 1;
            } else {
                error = total == kPageBytes ? "missing page ETag" : "short page";
            }
        }
        esp_http_client_close(client);
    } else {
        error = "cannot connect to agent";
    }
    esp_http_client_cleanup(client);
    return result;
}

std::string StudyClient::M1AudioUrl(const std::string& audio_id, const std::string& rate) const {
    M1DeviceConfig config;
    std::string error;
    if (!LoadM1Config(config, error)) {
        return {};
    }
    return config.agent_origin + "/device/v1/audio/" + audio_id + "?rate=normal";
}
