#include "study_controller.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>

#include <cJSON.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>

#include "application.h"
#include "mcp_server.h"
#include "settings.h"
#if CONFIG_STUDY_M1_CORE
#include "m1_device_config.h"
#endif

#define TAG "Study"

namespace {

constexpr int kQueueLimit = 20;
constexpr int kWorkerStack = 6144;
constexpr int kCommandQueueDepth = 8;
constexpr int kPomodoroTickUs = 1000 * 1000;
constexpr int kPomodoroMaxMinutes = 120;
// A full e-paper refresh flashes for about three seconds, so without partial
// refresh the countdown is only repainted every five minutes.
constexpr int kPomodoroStepSecondsPartial = 60;
constexpr int kPomodoroStepSecondsFull = 300;
constexpr int kRetryDelayUs = 30LL * 1000 * 1000;
// One dictation round takes the backend's daily limit.
constexpr int kDictationMaxItems = 25;
constexpr char kHomePageUrl[] = "/api/eink/dashboard";
constexpr char kVocabPagePrefix[] = "/api/eink/vocab/page";

bool AllowsPartialRefresh(const std::string& url) { return url.rfind(kVocabPagePrefix, 0) == 0; }

#if CONFIG_STUDY_M1_CORE
uint64_t CurrentUnixTimeSeconds() {
    const std::time_t now = std::time(nullptr);
    return now > 0 ? static_cast<uint64_t>(now) : 0;
}
#endif

}  // namespace

StudyController& StudyController::GetInstance() {
    static StudyController instance;
    return instance;
}

void StudyController::Initialize(StudyPageSink* sink) {
    if (sink_ != nullptr) {
        return;
    }
    sink_ = sink;
#if CONFIG_STUDY_M1_CORE
    {
        Settings settings("study_m1", false);
        study_mode_active_.store(settings.GetBool("mode_locked", false));
    }
#endif

    frame_ = static_cast<uint8_t*>(
        heap_caps_malloc(StudyClient::kPageBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (frame_ == nullptr) {
        frame_ = static_cast<uint8_t*>(heap_caps_malloc(StudyClient::kPageBytes, MALLOC_CAP_8BIT));
    }
    if (frame_ == nullptr) {
        ESP_LOGE(TAG, "no memory for the page buffer");
        sink_ = nullptr;
        return;
    }

    commands_ = xQueueCreate(kCommandQueueDepth, sizeof(CommandMessage));
    if (commands_ == nullptr) {
        ESP_LOGE(TAG, "cannot create the study command queue");
        sink_ = nullptr;
        return;
    }

#if CONFIG_STUDY_M1_CORE
    bool cache_environment_current = true;
#if CONFIG_STUDY_M1_ENV_SWITCH
    const study_m1::DeploymentEnvironment active_environment = study_m1::CurrentEnvironment();
    cache_environment_current = study_m1::IsCacheEnvironmentCurrent(active_environment);
    if (!cache_environment_current) {
        ESP_LOGW(TAG, "M1 environment changed; persistent cache must be revoked");
    }
#endif
    std::string credentials_error;
    study_m1::DeviceConfig startup_config;
    const bool startup_credentials_valid =
        study_m1::LoadDeviceConfig(&startup_config, &credentials_error);
    if (!startup_credentials_valid) {
        ESP_LOGW(TAG, "M1 credentials unavailable; persistent cache must be revoked");
    }
    const bool persistent_state_trusted = cache_environment_current && startup_credentials_valid;

    std::string persistence_error;
    m1_store_ =
        study_m1::CreateEspNvsPartitionBlobStore("study_data", "study_m1", &persistence_error);
    if (m1_store_ == nullptr) {
        ESP_LOGW(TAG, "M1 persistent storage unavailable: %s", persistence_error.c_str());
    } else {
        persistence_error.clear();
        if (!m1_events_.AttachStore(m1_store_.get(), &persistence_error)) {
            ESP_LOGW(TAG, "M1 event outbox restore failed: %s", persistence_error.c_str());
        }
        persistence_error.clear();
        if (!m1_page_cache_.AttachStore(m1_store_.get(), &persistence_error)) {
            ESP_LOGW(TAG, "M1 page cache restore failed: %s", persistence_error.c_str());
        }
        uint64_t epoch = 0;
        persistence_error.clear();
        if (!study_m1::LoadPersistedCacheEpoch(m1_store_.get(), &epoch, &persistence_error)) {
            ESP_LOGW(TAG, "M1 cache epoch restore failed: %s", persistence_error.c_str());
        } else {
            m1_cache_epoch_ = epoch;
            m1_cache_trusted_ = epoch > 0 && persistent_state_trusted;
            if (!persistent_state_trusted) {
                m1_cache_epoch_ = 0;
            }
            if (!persistence_error.empty()) {
                ESP_LOGW(TAG, "%s", persistence_error.c_str());
            }
        }
        if (!m1_cache_trusted_) {
            // Fail closed after a corrupt/revoked epoch or an interrupted
            // cleanup: discard any carried-over outbox/cache before the worker
            // can use them, then keep the epoch absent for the next boot.
            bool cleared = true;
            if (!study_m1::ClearPersistedCacheEpoch(m1_store_.get())) {
                ESP_LOGW(TAG, "M1 unusable cache epoch could not be revoked");
                cleared = false;
            }
            if (!m1_events_.Clear()) {
                ESP_LOGW(TAG, "M1 untrusted event outbox could not be cleared");
                cleared = false;
            }
            if (!m1_page_cache_.Clear()) {
                ESP_LOGW(TAG, "M1 untrusted page cache could not be cleared");
                cleared = false;
            }
#if CONFIG_STUDY_M1_ENV_SWITCH
            if (cleared && !cache_environment_current) {
                // Keep the previous marker when cleanup fails so the next boot
                // retries the revocation instead of trusting stale state.
                study_m1::SaveCacheEnvironment(active_environment);
                ESP_LOGI(TAG, "M1 persistent cache reset for environment %.*s",
                         static_cast<int>(
                             study_m1::DeploymentEnvironmentName(active_environment).size()),
                         study_m1::DeploymentEnvironmentName(active_environment).data());
            }
#endif
        }
    }
#endif

    if (xTaskCreate(WorkerEntry, "study", kWorkerStack, this, 3, &worker_) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the study worker");
        sink_ = nullptr;
        return;
    }

    esp_timer_create_args_t timer_args = {};
    timer_args.callback = &PomodoroTickEntry;
    timer_args.arg = this;
    timer_args.name = "pomodoro";
    if (esp_timer_create(&timer_args, &pomodoro_timer_) != ESP_OK) {
        ESP_LOGW(TAG, "cannot create the pomodoro timer");
        pomodoro_timer_ = nullptr;
    }

    timer_args.callback = &RetryTimerEntry;
    timer_args.name = "study_retry";
    if (esp_timer_create(&timer_args, &retry_timer_) != ESP_OK) {
        ESP_LOGW(TAG, "cannot create the retry timer");
        retry_timer_ = nullptr;
    }

    partial_refresh_ = (sink != nullptr) && sink->SupportsPartialRefresh();

#if CONFIG_STUDY_M1_CORE
    ESP_LOGI(TAG, "study controller ready, M1 Agent profile, timer step %ds",
             partial_refresh_ ? kPomodoroStepSecondsPartial : kPomodoroStepSecondsFull);
#else
    ESP_LOGI(TAG, "study controller ready, backend %s, timer step %ds",
             StudyClient::GetInstance().base_url().c_str(),
             partial_refresh_ ? kPomodoroStepSecondsPartial : kPomodoroStepSecondsFull);
#endif
}

void StudyController::EnsureM1Pairing() {
#if CONFIG_STUDY_M1_CORE
    study_m1::DeviceConfig config;
    if (study_m1::LoadDeviceConfig(&config)) {
        return;
    }
    if (m1_pairing_task_ != nullptr) {
        return;
    }
    if (xTaskCreate(M1PairingTaskEntry, "m1_pair", 8192, this, 2, &m1_pairing_task_) != pdPASS) {
        ESP_LOGE(TAG, "cannot start M1 pairing task");
        m1_pairing_task_ = nullptr;
    }
#endif
}

#if CONFIG_STUDY_M1_CORE
void StudyController::M1PairingTaskEntry(void* arg) {
    auto* controller = static_cast<StudyController*>(arg);
    const uint32_t frame_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    uint8_t* frame = static_cast<uint8_t*>(heap_caps_malloc(StudyClient::kPageBytes, frame_caps));
    if (frame == nullptr) {
        frame = static_cast<uint8_t*>(heap_caps_malloc(StudyClient::kPageBytes, MALLOC_CAP_8BIT));
    }
    if (frame == nullptr) {
        ESP_LOGE(TAG, "no memory for pairing page");
        controller->m1_pairing_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    while (true) {
        study_m1::DeviceConfig config;
        std::string error;
        if (study_m1::LoadDeviceConfig(&config)) {
            break;
        }

        M1PairingClaim claim;
        if (!StudyClient::GetInstance().CreateM1PairingClaim(claim, error)) {
            ESP_LOGW(TAG, "M1 pairing claim failed: %s", error.c_str());
            if (controller->sink_ != nullptr) {
                controller->sink_->ShowStatus("pairing retry");
            }
            vTaskDelay(pdMS_TO_TICKS(30 * 1000));
            continue;
        }

        if (StudyClient::GetInstance().FetchM1PairingPage(claim, frame, error) != 1) {
            ESP_LOGW(TAG, "M1 pairing page failed: %s", error.c_str());
            vTaskDelay(pdMS_TO_TICKS(5 * 1000));
            continue;
        }
        if (controller->sink_ != nullptr) {
            controller->sink_->ShowPage(frame, false);
            controller->sink_->ShowStatus("scan to bind");
        }
        ESP_LOGI(TAG, "M1 pairing QR shown; waiting for parent approval");

        bool recreate = false;
        for (int attempt = 0; attempt < 300 && !recreate; ++attempt) {
            std::string device_id;
            std::string device_token;
            const int polled = StudyClient::GetInstance().PollM1PairingClaim(claim, device_id,
                                                                             device_token, error);
            if (polled == 0) {
                vTaskDelay(pdMS_TO_TICKS(2 * 1000));
                continue;
            }
            if (polled == 1) {
                if (!study_m1::SaveCurrentEnvironmentCredentials(device_id, device_token, &error)) {
                    ESP_LOGE(TAG, "M1 pairing credentials could not be saved: %s", error.c_str());
                    if (controller->sink_ != nullptr) {
                        controller->sink_->ShowStatus("pairing save failed");
                    }
                    recreate = true;
                    break;
                }
                ESP_LOGI(TAG, "M1 pairing complete; credentials saved, restarting");
                if (controller->sink_ != nullptr) {
                    controller->sink_->ShowStatus("binding complete");
                }
                heap_caps_free(frame);
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
            ESP_LOGW(TAG, "M1 pairing poll failed: %s", error.c_str());
            recreate = true;
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }

    heap_caps_free(frame);
    controller->m1_pairing_task_ = nullptr;
    vTaskDelete(nullptr);
}
#endif

void StudyController::RegisterMcpTools() {
    auto& server = McpServer::GetInstance();

    server.AddTool(
        "self.screen.set_text_scale",
        "Set the learning-page text size and refresh the current learning page.",
        PropertyList({Property("text_scale", kPropertyTypeString).SetMaxLength(8)}),
        [](const PropertyList& properties) -> ToolResult {
            display_text::TextScale scale;
            if (!display_text::Parse(
                    properties["text_scale"].value<std::string>(), &scale)) {
                return std::unexpected(std::string("invalid text_scale"));
            }
            StudyController::GetInstance().SetTextScaleFromServer(scale);
            return std::string("ok");
        });

#if CONFIG_STUDY_M1_CORE
    server.AddTool("self.study.show_page", "Show the current opaque learning page.",
                   PropertyList({Property("page_id", kPropertyTypeString).SetMaxLength(128),
                                 Property("allow_partial", kPropertyTypeBoolean, false)}),
                   [](const PropertyList& properties) -> ToolResult {
                       const std::string page_id = properties["page_id"].value<std::string>();
                       const bool allow_partial = properties["allow_partial"].value<bool>();
                       if (!study_m1::IsOpaqueId(page_id)) {
                           return std::unexpected(std::string("invalid page_id"));
                       }
                       StudyController::GetInstance().ShowM1Page(page_id, allow_partial);
                       return std::string("ok");
                   });
    server.AddTool(
        "self.study.play_dictation_audio", "Play dictation audio for the current session.",
        PropertyList(
            {Property("audio_id", kPropertyTypeString).SetMaxLength(128),
             Property("rate", kPropertyTypeString, std::string("normal")).SetMaxLength(8)}),
        [](const PropertyList& properties) -> ToolResult {
            const std::string audio_id = properties["audio_id"].value<std::string>();
            const std::string rate = properties["rate"].value<std::string>();
            if (!study_m1::IsOpaqueId(audio_id) || rate != "normal") {
                return std::unexpected(std::string("invalid audio request"));
            }
            StudyController::GetInstance().PlayM1Audio(audio_id);
            return std::string("playing");
        });
    server.AddTool("self.study.status_text", "Show a short status on the panel.",
                   PropertyList({Property("text", kPropertyTypeString).SetMaxLength(32)}),
                   [](const PropertyList& properties) -> ToolResult {
                       StudyController::GetInstance().ShowStatusFromServer(
                           properties["text"].value<std::string>());
                       return std::string("ok");
                   });
    server.AddTool("self.study.set_mode", "Enter or leave the server-owned M1 study session.",
                   PropertyList({Property("active", kPropertyTypeBoolean, true)}),
                   [](const PropertyList& properties) -> ToolResult {
                       StudyController::GetInstance().SetStudyModeFromServer(
                           properties["active"].value<bool>());
                       return std::string("ok");
                   });
    server.AddTool("self.study.status",
                   "Report the current terminal interaction mode and local study state.",
                   PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       return StudyController::GetInstance().DescribeStatus();
                   });
#else
    server.AddTool("self.study.next", "Show the next item on the e-paper display.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().Next();
                       return std::string("ok");
                   });

    server.AddTool("self.study.prev", "Show the previous item on the e-paper display.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().Prev();
                       return std::string("ok");
                   });

    server.AddTool("self.study.toggle_answer",
                   "Flip the current item between its question page and its answer page.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().ToggleAnswer();
                       return std::string("ok");
                   });

    server.AddTool("self.study.play_audio",
                   "Play the pre-generated audio of the current word or item (dictation).",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().PlayCurrentAudio();
                       return std::string("playing");
                   });

    server.AddTool(
        "self.study.set_backend",
        "Point the device at another study backend base URL, for example "
        "http://192.168.1.66:3000. The value is stored in NVS and survives reboots.",
        PropertyList({Property("url", kPropertyTypeString).SetMaxLength(128)}),
        [](const PropertyList& properties) -> ToolResult {
            const std::string url = properties["url"].value<std::string>();
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                return std::unexpected(std::string("url must start with http:// or https://"));
            }
            StudyClient::GetInstance().SetBaseUrl(url);
            StudyController::GetInstance().RequestQueueReload();
            return std::string("ok");
        });

    server.AddTool("self.study.reload", "Reload the study queue from the backend.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().RequestQueueReload();
                       return std::string("reloading");
                   });

    server.AddTool("self.study.status", "Report what the study device is showing right now.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       return StudyController::GetInstance().DescribeStatus();
                   });

    // Legacy server-driven mode retained for non-M1 boards; the deployed
    // gateway is xiaoan-agent and the old xiaozhi-server is retired.
    server.AddTool(
        "self.study.show_page",
        "Fetch a study page URL and show it on the e-paper panel. Used by the "
        "server-owned math session.",
        PropertyList({Property("url", kPropertyTypeString).SetMaxLength(256)}),
        [](const PropertyList& properties) -> ToolResult {
            const std::string url = properties["url"].value<std::string>();
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0 &&
                url.rfind("/api/", 0) != 0) {
                return std::unexpected(std::string("url must be absolute or start with /api/"));
            }
            StudyController::GetInstance().ShowPageFromServer(url);
            return std::string("ok");
        });

    server.AddTool("self.study.status_text",
                   "Show a short status on the panel status bar, for example 'CN 3/25'. "
                   "Pass an empty string to clear it.",
                   PropertyList({Property("text", kPropertyTypeString).SetMaxLength(32)}),
                   [](const PropertyList& properties) -> ToolResult {
                       StudyController::GetInstance().ShowStatusFromServer(
                           properties["text"].value<std::string>());
                       return std::string("ok");
                   });

    server.AddTool("self.study.set_mode",
                   "Enter or leave study mode. While active the device reports its keys to "
                   "the server and shows the study status strip.",
                   PropertyList({Property("active", kPropertyTypeBoolean, true)}),
                   [](const PropertyList& properties) -> ToolResult {
                       StudyController::GetInstance().SetStudyModeFromServer(
                           properties["active"].value<bool>());
                       return std::string("ok");
                   });

    // A real tool for "stop studying". The model answers "结束学习" by calling a
    // tool; when no stop tool exists it says the tool name out loud instead
    // (the reported "self_study_stop{}"). This only clears the device side; the
    // server-owned session state lives in study_mode.py.
    server.AddTool("self.study.stop",
                   "Stop studying: leave study mode and clear the study status strip.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().StopStudyFromServer();
                       return std::string("ok");
                   });

    // Dictation progression belongs to the active gateway/session layer.
#endif

#if CONFIG_STUDY_M1_CORE
    server.AddTool("self.pomodoro.start", "Start a focus timer.",
                   PropertyList({Property("minutes", kPropertyTypeInteger, 15, 1,
                                          kPomodoroMaxMinutes)}),
                   [](const PropertyList& properties) -> ToolResult {
                       if (StudyController::GetInstance().IsStudyModeActive()) {
                           return std::unexpected(std::string("study mode is active"));
                       }
                       const int minutes = properties["minutes"].value<int>();
                       StudyController::GetInstance().StartPomodoro(minutes);
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("started");
                   });
#else
    server.AddTool(
        "self.pomodoro.start",
        "Start a focus timer. The backend may select a looping Ogg background track.",
        PropertyList(
            {Property("minutes", kPropertyTypeInteger, 25, 1, kPomodoroMaxMinutes),
             Property("music_url", kPropertyTypeString, std::string{}).SetMaxLength(512),
             Property("music_title", kPropertyTypeString, std::string{}).SetMaxLength(64)}),
        [](const PropertyList& properties) -> ToolResult {
            if (StudyController::GetInstance().IsStudyModeActive()) {
                return std::unexpected(std::string("study mode is active"));
            }
            const int minutes = properties["minutes"].value<int>();
            const std::string music_url = properties["music_url"].value<std::string>();
            const std::string music_title = properties["music_title"].value<std::string>();
            StudyController::GetInstance().StartPomodoro(minutes, music_url, music_title);
            Application::GetInstance().FinishVoiceCommand();
            return std::string("started");
        });
#endif

    server.AddTool("self.pomodoro.pause",
                   "Pause the focus timer while preserving its remaining local time.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().PausePomodoro();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("paused");
                   });

    server.AddTool("self.pomodoro.resume", "Resume a paused focus timer.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       if (StudyController::GetInstance().IsStudyModeActive()) {
                           return std::unexpected(std::string("study mode is active"));
                       }
                       StudyController::GetInstance().ResumePomodoro();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("resumed");
                   });

    server.AddTool("self.pomodoro.stop", "Stop the focus timer and background music.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       StudyController::GetInstance().StopPomodoro();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("stopped");
                   });

#if CONFIG_STUDY_M1_CORE
    server.AddTool(
        "self.music.next", "Play a server-selected opaque OGG/Opus media id.",
        PropertyList({Property("media_id", kPropertyTypeString).SetMaxLength(36),
                      Property("title", kPropertyTypeString, std::string{}).SetMaxLength(64)}),
        [](const PropertyList& properties) -> ToolResult {
            if (StudyController::GetInstance().IsStudyModeActive()) {
                return std::unexpected(std::string("study mode is active"));
            }
            const std::string media_id = properties["media_id"].value<std::string>();
            const std::string title = properties["title"].value<std::string>();
            if (!study_m1::IsMediaId(media_id)) {
                return std::unexpected(std::string("invalid media_id"));
            }
            if (!Application::GetInstance().PlayControlledBackgroundMusic(media_id, title)) {
                return std::unexpected(std::string("shared music unavailable"));
            }
            Application::GetInstance().FinishVoiceCommand();
            return std::string("playing");
        });
#else
    server.AddTool(
        "self.music.next", "Switch the pomodoro background loop to the backend-selected Ogg URL.",
        PropertyList({Property("url", kPropertyTypeString).SetMaxLength(512),
                      Property("title", kPropertyTypeString, std::string{}).SetMaxLength(64)}),
        [](const PropertyList& properties) -> ToolResult {
            if (StudyController::GetInstance().IsStudyModeActive()) {
                return std::unexpected(std::string("study mode is active"));
            }
            const std::string url = properties["url"].value<std::string>();
            const std::string title = properties["title"].value<std::string>();
            if (!Application::GetInstance().PlayBackgroundMusic(url, title)) {
                return std::unexpected(std::string("invalid music url"));
            }
            Application::GetInstance().FinishVoiceCommand();
            return std::string("playing");
        });
#endif

    server.AddTool("self.music.stop",
                   "Stop background music while keeping the timer running.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       Application::GetInstance().StopBackgroundMusic();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("stopped");
                   });

    server.AddTool("self.music.pause", "Pause background music.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       Application::GetInstance().PauseBackgroundMusic();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("paused");
                   });

    server.AddTool("self.music.resume", "Resume paused background music.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       if (StudyController::GetInstance().IsStudyModeActive()) {
                           return std::unexpected(std::string("study mode is active"));
                       }
                       Application::GetInstance().ResumeBackgroundMusic();
                       Application::GetInstance().FinishVoiceCommand();
                       return std::string("resumed");
                   });

    server.AddTool("self.music.status", "Report current background music state.", PropertyList(),
                   [](const PropertyList&) -> ToolResult {
                       const std::string status =
                           Application::GetInstance().DescribeBackgroundMusic();
                       Application::GetInstance().FinishVoiceCommand();
                       return status;
                   });
}

void StudyController::RequestQueueReload() { Enqueue(Command::kReloadQueue); }

void StudyController::Next() { Enqueue(Command::kNext); }

void StudyController::Prev() { Enqueue(Command::kPrev); }

void StudyController::ToggleAnswer() { Enqueue(Command::kToggleAnswer); }

void StudyController::PlayCurrentAudio() { Enqueue(Command::kPlayAudio); }

void StudyController::StartPomodoro(int minutes, std::string music_url, std::string music_title) {
    if (IsStudyModeActive()) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(mutex_);
        pending_music_url_ = std::move(music_url);
        pending_music_title_ = std::move(music_title);
    }
    Enqueue(Command::kStartPomodoro, minutes);
}

void StudyController::PausePomodoro() { Enqueue(Command::kPausePomodoro); }

void StudyController::ResumePomodoro() {
    if (IsStudyModeActive()) {
        return;
    }
    Enqueue(Command::kResumePomodoro);
}

void StudyController::StopPomodoro() { Enqueue(Command::kStopPomodoro); }

void StudyController::SetTextScaleFromServer(display_text::TextScale scale) {
    Enqueue(Command::kApplyTextScale, static_cast<int>(scale));
}

void StudyController::StartDictation(const std::string& subject, const std::string& scope) {
    {
        std::lock_guard<std::mutex> guard(mutex_);
        pending_subject_ = subject;
        pending_scope_ = scope.empty() ? "new" : scope;
    }
    Enqueue(Command::kDictationStart);
}

void StudyController::NextDictation() { Enqueue(Command::kDictationNext); }

void StudyController::RepeatDictation() { Enqueue(Command::kDictationRepeat); }

void StudyController::StopDictation() { Enqueue(Command::kDictationStop); }

void StudyController::ShowHome() {
#if CONFIG_STUDY_M1_CORE
    // M1 still obtains the legacy server-rendered dashboard, but through the
    // Agent's device-authenticated /device/v1/home proxy.
    Enqueue(Command::kM1ShowHome);
#else
    EnqueueText(Command::kStudyShowPage, kHomePageUrl);
#endif
}

void StudyController::ShowPageFromServer(const std::string& url) {
    EnqueueText(Command::kStudyShowPage, url);
}

#if CONFIG_STUDY_M1_CORE
void StudyController::ShowM1Page(const std::string& page_id, bool allow_partial) {
    m1_connection_attached_.store(true);
    if (!m1_key_enabled_.load()) {
        m1_key_phase_.store(M1KeyPhase::kAwaitingResponse);
        m1_key_enabled_.store(true);
    }
    EnqueueText(Command::kM1ShowPage, page_id, allow_partial ? 1 : 0);
}

void StudyController::PlayM1Audio(const std::string& audio_id) {
    m1_connection_attached_.store(true);
    if (!m1_key_enabled_.load()) {
        m1_key_phase_.store(M1KeyPhase::kAwaitingResponse);
        m1_key_enabled_.store(true);
    }
    m1_key_dictation_.store(true);
    EnqueueText(Command::kM1PlayAudio, audio_id);
}
#endif

void StudyController::ShowStatusFromServer(const std::string& text) {
#if CONFIG_STUDY_M1_CORE
    SetM1KeyStateFromStatus(text);
#endif
    EnqueueText(Command::kStudyStatusText, text);
}

void StudyController::SetStudyModeFromServer(bool active) {
    const bool changed = study_mode_active_.exchange(active) != active;
    if (changed) {
        PersistStudyModeLock(active);
    }
    if (active) {
        // Entering study is a hard boundary: stop both entertainment paths
        // immediately, even if a preceding MCP stop call was lost or delayed.
        Application::GetInstance().StopBackgroundMusic();
        StopPomodoro();
    }
#if CONFIG_STUDY_M1_CORE
    if (!active) {
        m1_key_enabled_.store(false);
        m1_key_dictation_.store(false);
        m1_key_phase_.store(M1KeyPhase::kIdle);
        m1_connection_attached_.store(false);
        std::lock_guard<std::mutex> guard(mutex_);
        m1_backend_session_id_.clear();
    } else if (!m1_key_enabled_.load()) {
        m1_key_phase_.store(M1KeyPhase::kAwaitingResponse);
        m1_key_enabled_.store(true);
    }
#endif
    ESP_LOGI(TAG, "study mode %s", active ? "on" : "off");
}

void StudyController::StopStudyFromServer() {
    SetStudyModeFromServer(false);
    EnqueueText(Command::kStudyStatusText, "");
}

#if CONFIG_STUDY_M1_CORE
void StudyController::SetM1KeyStateFromStatus(const std::string& status) {
    // status_text is sent before every MCP page/audio presentation. Reset the
    // per-presentation dictation hint here; PlayM1Audio raises it again for
    // dictation while math pages leave it false.
    m1_key_dictation_.store(false);
    if (status == "paused") {
        if (!study_mode_active_.load()) {
            SetStudyModeFromServer(true);
        }
        m1_key_phase_.store(M1KeyPhase::kPaused);
        m1_key_enabled_.store(true);
        m1_connection_attached_.store(true);
    } else if (status == "awaiting_response" || status == "active") {
        if (!study_mode_active_.load()) {
            SetStudyModeFromServer(true);
        }
        m1_key_phase_.store(M1KeyPhase::kAwaitingResponse);
        m1_key_enabled_.store(true);
        m1_connection_attached_.store(true);
    } else if (status == "completed" || status == "abandoned" || status == "expired" ||
               status.empty()) {
        // Terminal session status only detaches the current M1 presentation.
        // The interaction-mode lock survives completion, expiry, abort, and
        // reconnect until the server sends an explicit set_mode(false).
        study_mode_active_.store(
            study_m1::ShouldKeepStudyModeLock(study_mode_active_.load(), status));
        m1_key_phase_.store(M1KeyPhase::kIdle);
        m1_key_enabled_.store(false);
        m1_connection_attached_.store(false);
        std::lock_guard<std::mutex> guard(mutex_);
        m1_backend_session_id_.clear();
    }
}

void StudyController::SendNextM1Event() {
    std::string event_json;
    if (m1_events_.NextForSend(&event_json)) {
        Application::GetInstance().SendProtocolJson(event_json);
    }
}

void StudyController::EnsureM1ResumeQueued() {
    std::string session_id;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        session_id = m1_backend_session_id_;
    }
    if (session_id.empty() || !study_m1::IsOpaqueId(session_id)) {
        return;
    }
    std::string front_name;
    if (m1_events_.FrontName(&front_name) && front_name == "resume_session") {
        return;
    }
    const std::string payload = "{\"source\":\"reconnect\",\"session_id\":\"" + session_id + "\"}";
    std::string error;
    if (!m1_events_.AddFront("resume_session", payload, nullptr, &error)) {
        ESP_LOGW(TAG, "M1 resume event rejected: %s", error.c_str());
    }
}

bool StudyController::LoadM1CachedPage(const std::string& page_id,
                                       M1PageResponseMetadata* metadata) {
    if (!m1_cache_trusted_ || m1_cache_epoch_ == 0 || frame_ == nullptr) {
        return false;
    }
    study_m1::PageCacheMetadata cached;
    std::string error;
    const auto result =
        m1_page_cache_.Load(page_id, study_m1::kLearningPageLayoutVersion, m1_cache_epoch_,
                            CurrentUnixTimeSeconds(), frame_, &cached, &error);
    if (result != study_m1::PageCacheLoadResult::kHit) {
        if (result != study_m1::PageCacheLoadResult::kMiss) {
            ESP_LOGW(TAG, "M1 page cache rejected: %s", error.c_str());
        }
        return false;
    }
    if (metadata != nullptr) {
        metadata->etag = cached.etag;
        metadata->layout_version = cached.layout_version;
        metadata->page_type = cached.page_type;
        metadata->expires_at = cached.expires_at;
        metadata->cache_epoch = cached.cache_epoch;
    }
    return true;
}

bool StudyController::EstablishM1CacheEpoch(uint64_t cache_epoch) {
    if (cache_epoch == m1_cache_epoch_ && m1_cache_epoch_ != 0 && m1_cache_trusted_) {
        return true;
    }
    // Revoke trust before touching the payloads. If any later operation fails,
    // a reboot must not reload the previous epoch and start trusting leftovers.
    m1_cache_trusted_ = false;
    m1_cache_epoch_ = 0;
    bool ok = true;
    if (m1_store_ != nullptr && !study_m1::ClearPersistedCacheEpoch(m1_store_.get())) {
        ESP_LOGW(TAG, "M1 cache epoch could not be revoked");
        ok = false;
    }
    if (!m1_page_cache_.Clear()) {
        ESP_LOGW(TAG, "M1 page cache could not be cleared for cache epoch");
        ok = false;
    }
    if (!m1_events_.Clear()) {
        ESP_LOGW(TAG, "M1 event outbox could not be cleared for cache epoch");
        ok = false;
    }
    if (cache_epoch == 0) {
        return ok;
    }
    if (!ok) {
        return false;
    }
    if (m1_store_ != nullptr) {
        std::string epoch_error;
        if (!study_m1::SavePersistedCacheEpoch(m1_store_.get(), cache_epoch, &epoch_error)) {
            ESP_LOGW(TAG, "M1 cache epoch could not be saved: %s", epoch_error.c_str());
            return false;
        }
    }
    m1_cache_epoch_ = cache_epoch;
    m1_cache_trusted_ = true;
    return true;
}

void StudyController::ResetM1Authorization() {
    study_m1::ClearCurrentEnvironmentCredentials();
    m1_cache_trusted_ = false;
    m1_cache_epoch_ = 0;
    if (!study_m1::ClearPersistedCacheEpoch(m1_store_.get())) {
        ESP_LOGW(TAG, "M1 cache epoch could not be cleared");
    }
    if (!m1_events_.Clear()) {
        ESP_LOGW(TAG, "M1 event outbox could not be cleared");
    }
    if (!m1_page_cache_.Clear()) {
        ESP_LOGW(TAG, "M1 page cache could not be cleared");
    }
    m1_key_enabled_.store(false);
    m1_key_dictation_.store(false);
    m1_key_phase_.store(M1KeyPhase::kIdle);
    m1_connection_attached_.store(false);
    study_mode_active_.store(false);
    PersistStudyModeLock(false);
    {
        std::lock_guard<std::mutex> guard(mutex_);
        m1_backend_session_id_.clear();
    }
    m1_home_etag_.clear();
    ClearM1Page(false);
}

void StudyController::ClearM1Authorization() {
    ResetM1Authorization();
    EnsureM1Pairing();
}

void StudyController::ClearM1Page(bool clear_cache) {
    if (clear_cache && !m1_page_cache_.Clear()) {
        ESP_LOGW(TAG, "M1 page cache could not be cleared");
        m1_cache_trusted_ = false;
    }
    m1_page_id_.clear();
    m1_page_etag_.clear();
    if (frame_ != nullptr) {
        memset(frame_, 0xFF, StudyClient::kPageBytes);
    }
    if (sink_ != nullptr && frame_ != nullptr) {
        sink_->ShowPage(frame_, false);
    }
}
#endif

bool StudyController::HandleM1Key() {
#if CONFIG_STUDY_M1_CORE
    if (!study_mode_active_.load() && !m1_key_enabled_.load()) {
        return false;
    }
    if (m1_key_enabled_.load()) {
        const M1KeyPhase phase = m1_key_phase_.load();
        if (phase == M1KeyPhase::kPaused) {
            ReportStudyKey("resume_session");
        } else if (phase == M1KeyPhase::kAwaitingResponse && m1_key_dictation_.load()) {
            ReportStudyKey("request_audio_replay");
        }
    }
    // An active math task has no single-key action in the M1 contract. Consume
    // the click while locked instead of accidentally opening a generic chat
    // channel. A completed/expired session still stays in this lock state.
    return true;
#else
    return false;
#endif
}

void StudyController::ReportStudyKey(const std::string& command) {
    if (command.empty()) {
        return;
    }
#if CONFIG_STUDY_M1_CORE
    if (command != "request_audio_replay" && command != "resume_session") {
        ESP_LOGW(TAG, "unsupported M1 key action");
        return;
    }
    std::string payload = "{\"source\":\"key\"}";
    if (command != "resume_session" && !m1_connection_attached_.load()) {
        EnsureM1ResumeQueued();
    }
    if (command == "resume_session") {
        std::string session_id;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            session_id = m1_backend_session_id_;
        }
        if (!session_id.empty() && study_m1::IsOpaqueId(session_id)) {
            payload = "{\"source\":\"key\",\"session_id\":\"" + session_id + "\"}";
        }
    }
    std::string event_id;
    std::string error;
    if (!m1_events_.Add(command, payload, &event_id, &error)) {
        ESP_LOGW(TAG, "M1 key event rejected: %s", error.c_str());
        return;
    }
    SendNextM1Event();
    return;
#endif
    // Sent as a synthetic spoken command so the server treats a key press exactly
    // like speech: it goes through the same ASR-text gate (study_mode.py) and is
    // rejected the same way when study mode is not active.
    Application::GetInstance().SendProtocolJson(
        "{\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + command + "\"}");
}

void StudyController::OnM1ChannelOpened() {
#if CONFIG_STUDY_M1_CORE
    m1_connection_attached_.store(false);
    EnsureM1ResumeQueued();
    SendNextM1Event();
#endif
}

void StudyController::Enqueue(Command command, int value) {
    if (commands_ == nullptr) {
        return;
    }
    CommandMessage message;
    message.command = command;
    message.value = value;
    if (xQueueSend(commands_, &message, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropping %d", static_cast<int>(command));
    }
}

void StudyController::EnqueueText(Command command, const std::string& text, int value) {
    if (commands_ == nullptr) {
        return;
    }
    CommandMessage message;
    message.command = command;
    message.value = value;
    if (!text.empty()) {
        const size_t length = std::min(text.size(), sizeof(message.text) - 1);
        memcpy(message.text, text.data(), length);
        message.text[length] = '\0';
    }
    if (xQueueSend(commands_, &message, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropping %d", static_cast<int>(command));
    }
}

#if CONFIG_STUDY_M1_CORE
void StudyController::ApplyM1CacheEpoch(uint64_t cache_epoch) {
    if (commands_ == nullptr) {
        return;
    }
    CommandMessage message;
    message.command = Command::kM1ApplyCacheEpoch;
    message.value64 = cache_epoch;
    if (xQueueSend(commands_, &message, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropping %d",
                 static_cast<int>(Command::kM1ApplyCacheEpoch));
    }
}
#endif

void StudyController::WorkerEntry(void* arg) { static_cast<StudyController*>(arg)->WorkerLoop(); }

void StudyController::WorkerLoop() {
    // One message reused across iterations; the text buffer is plain storage, so
    // nothing here allocates per command.
    CommandMessage message;
    while (true) {
        if (xQueueReceive(commands_, &message, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        Handle(message);
    }
}

void StudyController::PomodoroTickEntry(void* arg) {
    auto* self = static_cast<StudyController*>(arg);
    if (self->IsStudyModeActive()) {
        // Retry the stop command even if the MCP task's command was dropped by
        // a full queue, so a timer cannot keep firing without decrementing.
        self->Enqueue(Command::kStopPomodoro);
        return;
    }
    bool enqueue = false;
    {
        std::lock_guard<std::mutex> guard(self->mutex_);
        if (!self->pomodoro_running_ || self->pomodoro_paused_) {
            return;
        }
        if (self->pomodoro_remaining_s_ > 0) {
            self->pomodoro_remaining_s_--;
        }
        const int step =
            self->partial_refresh_ ? kPomodoroStepSecondsPartial : kPomodoroStepSecondsFull;
        if (self->pomodoro_remaining_s_ == 0 || self->pomodoro_remaining_s_ % step == 0) {
            enqueue = true;
        }
    }
    if (enqueue) {
        self->Enqueue(Command::kPomodoroTick);
    }
}

void StudyController::RetryTimerEntry(void* arg) {
    auto* self = static_cast<StudyController*>(arg);
    self->Enqueue(Command::kReloadQueue);
}

void StudyController::ScheduleRetry() {
    if (retry_timer_ == nullptr) {
        return;
    }
    retry_count_++;
    esp_timer_stop(retry_timer_);
    esp_timer_start_once(retry_timer_, static_cast<uint64_t>(kRetryDelayUs));
    ESP_LOGW(TAG, "study backend unreachable, retrying in %d s (attempt %d)", 30, retry_count_);
}

void StudyController::CancelRetry() {
    if (retry_timer_ != nullptr) {
        esp_timer_stop(retry_timer_);
    }
    retry_count_ = 0;
}

void StudyController::PersistStudyModeLock(bool active) {
#if CONFIG_STUDY_M1_CORE
    Settings settings("study_m1", true);
    settings.SetBool("mode_locked", active);
#else
    (void)active;
#endif
}

const StudyItem* StudyController::CurrentItemLocked() const {
    if (index_ < 0 || index_ >= static_cast<int>(queue_.items.size())) {
        return nullptr;
    }
    return &queue_.items[static_cast<size_t>(index_)];
}

void StudyController::Handle(CommandMessage& message) {
    const Command command = message.command;
    const int value = message.value;
    switch (command) {
        case Command::kReloadQueue: {
            StudyQueue queue;
            std::string error;
            if (!StudyClient::GetInstance().FetchQueue(kQueueLimit, queue, error)) {
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    last_error_ = error;
                }
                ESP_LOGE(TAG, "queue failed: %s", error.c_str());
                ScheduleRetry();
                return;
            }
            CancelRetry();
            {
                std::lock_guard<std::mutex> guard(mutex_);
                queue_ = std::move(queue);
                index_ = queue_.items.empty() ? -1 : 0;
                showing_answer_ = false;
                last_loaded_index_ = -1;
                last_loaded_answer_ = false;
                last_etag_.clear();
                last_error_.clear();
            }
            ESP_LOGI(TAG, "queue loaded");
            LoadCurrentPage();
            break;
        }

        case Command::kNext:
        case Command::kPrev: {
            bool has_items = false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (!queue_.items.empty()) {
                    has_items = true;
                    const int count = static_cast<int>(queue_.items.size());
                    if (command == Command::kNext) {
                        index_ = (index_ + 1) % count;
                    } else {
                        index_ = (index_ - 1 + count) % count;
                    }
                    showing_answer_ = false;
                }
            }
            if (!has_items) {
                message.command = Command::kReloadQueue;
                message.value = 0;
                Handle(message);
                return;
            }
            LoadCurrentPage();
            break;
        }

        case Command::kToggleAnswer: {
            {
                std::lock_guard<std::mutex> guard(mutex_);
                showing_answer_ = !showing_answer_;
            }
            LoadCurrentPage();
            break;
        }

        case Command::kPlayAudio: {
            StudyItem item;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                const StudyItem* current = CurrentItemLocked();
                if (current == nullptr) {
                    return;
                }
                item = *current;
            }
            const std::string url = StudyClient::GetInstance().AudioUrl(item.id, item.subject);
            ESP_LOGI(TAG, "dictation audio: %s", url.c_str());
            Application::GetInstance().PlayNotificationUrl(url);
            break;
        }

        case Command::kStartPomodoro: {
            if (IsStudyModeActive()) {
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    pending_music_url_.clear();
                    pending_music_title_.clear();
                    pomodoro_running_ = false;
                    pomodoro_paused_ = false;
                    pomodoro_remaining_s_ = 0;
                }
                if (pomodoro_timer_ != nullptr) {
                    esp_timer_stop(pomodoro_timer_);
                }
                Application::GetInstance().StopBackgroundMusic();
                if (sink_ != nullptr) {
                    sink_->SetTimer(-1, false);
                }
                ESP_LOGW(TAG, "pomodoro start ignored in study mode");
                break;
            }
            int minutes = value;
            std::string music_url;
            std::string music_title;
            if (minutes < 1) {
                minutes = 1;
            }
            if (minutes > kPomodoroMaxMinutes) {
                minutes = kPomodoroMaxMinutes;
            }
            {
                std::lock_guard<std::mutex> guard(mutex_);
                pomodoro_remaining_s_ = minutes * 60;
                pomodoro_running_ = true;
                pomodoro_paused_ = false;
                music_url = pending_music_url_;
                music_title = pending_music_title_;
                pending_music_url_.clear();
                pending_music_title_.clear();
            }
            if (!music_url.empty()) {
                Application::GetInstance().PlayBackgroundMusic(music_url, music_title);
            }
            if (pomodoro_timer_ != nullptr) {
                esp_timer_stop(pomodoro_timer_);
                esp_timer_start_periodic(pomodoro_timer_, kPomodoroTickUs);
            }
            if (sink_ != nullptr) {
                sink_->SetTimer(minutes * 60, true);
            }
            ESP_LOGI(TAG, "pomodoro started: %d minutes", minutes);
            break;
        }

        case Command::kPausePomodoro: {
            int remaining = 0;
            bool paused = false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (pomodoro_running_ && pomodoro_remaining_s_ > 0) {
                    pomodoro_running_ = false;
                    pomodoro_paused_ = true;
                    remaining = pomodoro_remaining_s_;
                    paused = true;
                }
            }
            if (!paused) {
                break;
            }
            if (pomodoro_timer_ != nullptr) {
                esp_timer_stop(pomodoro_timer_);
            }
            if (sink_ != nullptr) {
                sink_->SetTimer(remaining, false);
            }
            ESP_LOGI(TAG, "pomodoro paused");
            break;
        }

        case Command::kResumePomodoro: {
            int remaining = 0;
            bool resumed = false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (!IsStudyModeActive() && pomodoro_paused_ && pomodoro_remaining_s_ > 0) {
                    pomodoro_paused_ = false;
                    pomodoro_running_ = true;
                    remaining = pomodoro_remaining_s_;
                    resumed = true;
                }
            }
            if (!resumed) {
                break;
            }
            if (pomodoro_timer_ != nullptr) {
                esp_timer_stop(pomodoro_timer_);
                esp_timer_start_periodic(pomodoro_timer_, kPomodoroTickUs);
            }
            if (sink_ != nullptr) {
                sink_->SetTimer(remaining, true);
            }
            ESP_LOGI(TAG, "pomodoro resumed");
            break;
        }

        case Command::kStopPomodoro: {
            {
                std::lock_guard<std::mutex> guard(mutex_);
                pomodoro_running_ = false;
                pomodoro_paused_ = false;
                pomodoro_remaining_s_ = 0;
            }
            if (pomodoro_timer_ != nullptr) {
                esp_timer_stop(pomodoro_timer_);
            }
            Application::GetInstance().StopBackgroundMusic();
            if (sink_ != nullptr) {
                sink_->SetTimer(-1, false);
            }
            ESP_LOGI(TAG, "pomodoro stopped");
            break;
        }

        case Command::kPomodoroTick: {
            if (IsStudyModeActive()) {
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    pomodoro_running_ = false;
                    pomodoro_paused_ = false;
                    pomodoro_remaining_s_ = 0;
                }
                if (pomodoro_timer_ != nullptr) {
                    esp_timer_stop(pomodoro_timer_);
                }
                Application::GetInstance().StopBackgroundMusic();
                if (sink_ != nullptr) {
                    sink_->SetTimer(-1, false);
                }
                ESP_LOGW(TAG, "pomodoro tick stopped in study mode");
                break;
            }
            int remaining = 0;
            bool paused = false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                remaining = pomodoro_remaining_s_;
                paused = pomodoro_paused_;
                if (remaining == 0) {
                    pomodoro_running_ = false;
                    pomodoro_paused_ = false;
                }
            }
            if (paused) {
                break;
            }
            if (remaining == 0) {
                if (pomodoro_timer_ != nullptr) {
                    esp_timer_stop(pomodoro_timer_);
                }
                Application::GetInstance().StopBackgroundMusic();
                ESP_LOGI(TAG, "pomodoro finished");
            }
            if (sink_ != nullptr) {
                sink_->SetTimer(remaining, remaining > 0);
            }
            break;
        }

        case Command::kDictationStart: {
            std::string subject;
            std::string scope;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                subject = pending_subject_;
                scope = pending_scope_;
            }
            if (subject != "chinese" && subject != "english") {
                ESP_LOGW(TAG, "dictation: unsupported subject '%s'", subject.c_str());
                if (sink_ != nullptr) {
                    sink_->ShowStatus("bad subject");
                }
                return;
            }

            std::vector<DictationItem> items;
            std::string error;
            if (!StudyClient::GetInstance().FetchDictation(subject, scope, kDictationMaxItems,
                                                           items, error)) {
                ESP_LOGE(TAG, "dictation fetch failed: %s", error.c_str());
                if (sink_ != nullptr) {
                    sink_->ShowStatus("no words");
                }
                return;
            }
            ESP_LOGI(TAG, "dictation start: %s/%s, %u words", subject.c_str(), scope.c_str(),
                     static_cast<unsigned>(items.size()));
            {
                std::lock_guard<std::mutex> guard(mutex_);
                dictation_ = std::move(items);
                dictation_index_ = 0;
                dictation_subject_ = subject;
            }
            PlayDictationItemLocked();
            break;
        }

        case Command::kDictationNext: {
            bool finished = false;
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (dictation_.empty()) {
                    return;
                }
                if (dictation_index_ + 1 >= dictation_.size()) {
                    finished = true;
                } else {
                    dictation_index_++;
                }
            }
            if (finished) {
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    dictation_.clear();
                    dictation_index_ = 0;
                }
                if (sink_ != nullptr) {
                    sink_->ShowStatus("dictation done");
                }
                ESP_LOGI(TAG, "dictation finished");
            } else {
                PlayDictationItemLocked();
            }
            break;
        }

        case Command::kDictationRepeat: {
            PlayDictationItemLocked();
            break;
        }

        case Command::kDictationStop: {
            {
                std::lock_guard<std::mutex> guard(mutex_);
                dictation_.clear();
                dictation_index_ = 0;
            }
            if (sink_ != nullptr) {
                sink_->ShowStatus("dictation stopped");
            }
            ESP_LOGI(TAG, "dictation stopped");
            break;
        }

        case Command::kStudyShowPage: {
            // The server decided what belongs on the panel; fetch it and push.
            // A 409 (page unfit) keeps the previous content, so only log.
            const std::string url(message.text);
            if (url.empty()) {
                break;
            }
            std::string error;
            std::string response_etag;
            const bool same_page = (url == server_page_url_);
            int result = StudyClient::GetInstance().FetchPage(
                url, same_page ? server_page_etag_ : "", frame_, response_etag, error);
            if (result == 0 && !same_page) {
                // The cached ETag belonged to another page; fetch unconditionally.
                result =
                    StudyClient::GetInstance().FetchPage(url, "", frame_, response_etag, error);
            }
            if (result <= 0) {
                ESP_LOGE(TAG, "server page %s failed: %s", url.c_str(),
                         result < 0 ? error.c_str() : "304 without local copy");
                if (sink_ != nullptr) {
                    sink_->ShowStatus("page error");
                }
                break;
            }
            server_page_url_ = url;
            server_page_etag_ = response_etag;
            if (sink_ != nullptr) {
                if (!sink_->ShowPage(frame_, AllowsPartialRefresh(url))) {
                    ESP_LOGE(TAG, "server page %s could not be queued for display", url.c_str());
                    break;
                }
            }
            ESP_LOGI(TAG, "server page shown: %s", url.c_str());
            break;
        }

        case Command::kStudyStatusText: {
            if (sink_ != nullptr) {
                sink_->ShowStatus(std::string(message.text));
            }
            break;
        }

        case Command::kApplyTextScale: {
            const auto scale = static_cast<display_text::TextScale>(value);
            const bool scale_changed = display_text::Load() != scale;
            if (scale_changed) {
#if CONFIG_STUDY_M1_CORE
                // The persistent page cache stores pixels, not the text scale.
                // Drop it before persisting the new scale so an offline reboot
                // cannot present an old-size frame as the newly selected size.
                if (!m1_page_cache_.Clear()) {
                    m1_cache_trusted_ = false;
                    ESP_LOGW(TAG, "text scale changed but page cache could not be cleared");
                    break;
                }
#endif
                display_text::Store(scale);
            }
            bool refresh_queued = false;
#if CONFIG_STUDY_M1_CORE
            if (!m1_page_id_.empty()) {
                m1_page_etag_.clear();
                EnqueueText(Command::kM1ShowPage, m1_page_id_);
                refresh_queued = true;
            }
#endif
            if (!refresh_queued && !server_page_url_.empty()) {
                server_page_etag_.clear();
                EnqueueText(Command::kStudyShowPage, server_page_url_);
                refresh_queued = true;
            }
            ESP_LOGI(TAG, "text scale set to %s%s", display_text::Name(scale),
                     refresh_queued ? ", current page refresh queued" : "");
            break;
        }

#if CONFIG_STUDY_M1_CORE
        case Command::kM1ApplyCacheEpoch: {
            const uint64_t previous_epoch = m1_cache_epoch_;
            const bool was_trusted = m1_cache_trusted_;
            if (!EstablishM1CacheEpoch(message.value64)) {
                ClearM1Page(false);
                if (sink_ != nullptr) {
                    sink_->ShowStatus("storage error");
                }
                break;
            }
            // Revoking an unavailable cache epoch must clear persistent
            // offline data, but must not erase an ephemeral page such as the
            // home dashboard that may have arrived before OTA activation.
            const bool epoch_changed =
                was_trusted &&
                (message.value64 == 0 || previous_epoch != message.value64);
            if (epoch_changed && !m1_page_id_.empty()) {
                ClearM1Page(false);
            }
            break;
        }

        case Command::kM1ShowHome: {
            std::string response_etag;
            std::string error;
            const int result =
                StudyClient::GetInstance().FetchM1Home(m1_home_etag_, frame_, response_etag, error);
            if (result == 1) {
                if (sink_ != nullptr) {
                    sink_->ShowPage(frame_, false);
                }
                m1_home_etag_ = response_etag;
                m1_page_id_.clear();
                m1_page_etag_.clear();
                if (!m1_page_cache_.Clear()) {
                    ESP_LOGW(TAG, "M1 page cache could not be cleared");
                    m1_cache_trusted_ = false;
                }
                ESP_LOGI(TAG, "M1 home dashboard shown");
            } else if (result == 0) {
                ESP_LOGI(TAG, "M1 home dashboard unchanged");
            } else if (result == -4) {
                ClearM1Authorization();
                if (sink_ != nullptr) {
                    sink_->ShowStatus("device auth error");
                }
            } else {
                ESP_LOGW(TAG, "M1 home dashboard unavailable: %s", error.c_str());
            }
            break;
        }

        case Command::kM1ShowPage: {
            const std::string page_id(message.text);
            const bool same_ram_page = page_id == m1_page_id_ && !m1_page_etag_.empty();
            M1PageResponseMetadata local_metadata;
            const bool cached_before = LoadM1CachedPage(page_id, &local_metadata);
            bool have_local_frame = cached_before;
            if (!have_local_frame && same_ram_page) {
                local_metadata.etag = m1_page_etag_;
                have_local_frame = true;
            }
            const std::string conditional_etag =
                have_local_frame ? local_metadata.etag : std::string();
            M1PageResponseMetadata response_metadata;
            std::string error;
            const int result = StudyClient::GetInstance().FetchM1Page(
                page_id, conditional_etag, frame_, response_metadata, error,
                display_text::Name(display_text::Load()));
            if (result == 1) {
                const uint64_t now = CurrentUnixTimeSeconds();
                const bool expiration_invalid =
                    response_metadata.expires_at < study_m1::kMinimumTrustedUnixTime ||
                    (now >= study_m1::kMinimumTrustedUnixTime &&
                     now >= response_metadata.expires_at);
                if (expiration_invalid) {
                    ESP_LOGW(TAG, "M1 page metadata expired");
                    ClearM1Page(true);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("page expired");
                    }
                    break;
                }

                if (!EstablishM1CacheEpoch(response_metadata.cache_epoch)) {
                    ClearM1Page(false);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("storage error");
                    }
                    break;
                }

                bool persist_ok = false;
                if (study_m1::IsCacheablePageType(response_metadata.page_type)) {
                    if (now >= study_m1::kMinimumTrustedUnixTime &&
                        response_metadata.expires_at > now) {
                        std::string cache_error;
                        persist_ok = m1_page_cache_.Store(
                            page_id, response_metadata.page_type, response_metadata.etag,
                            response_metadata.layout_version, frame_, StudyClient::kPageBytes,
                            response_metadata.expires_at, response_metadata.cache_epoch,
                            &cache_error);
                        if (!persist_ok) {
                            ESP_LOGW(TAG, "M1 page cache could not be saved: %s",
                                     cache_error.c_str());
                        }
                    }
                    if (!persist_ok && !m1_page_cache_.Clear()) {
                        ESP_LOGW(TAG, "M1 stale page cache could not be cleared");
                        m1_cache_trusted_ = false;
                    }
                } else if (!m1_page_cache_.Clear()) {
                    ESP_LOGW(TAG, "M1 answer page cache could not be cleared");
                    m1_cache_trusted_ = false;
                }

                bool displayed = true;
                if (sink_ != nullptr) {
                    displayed = sink_->ShowPage(frame_, message.value != 0);
                }
                if (!displayed) {
                    ESP_LOGE(TAG, "M1 page could not be queued for display");
                } else {
                    m1_page_id_ = page_id;
                    m1_page_etag_ = response_metadata.etag;
                    m1_home_etag_.clear();
                    ESP_LOGI(TAG, "M1 page shown: %s", page_id.c_str());
                }
            } else if (result == 0) {
                if (!m1_cache_trusted_ || response_metadata.cache_epoch != m1_cache_epoch_) {
                    ESP_LOGW(TAG, "M1 304 cache epoch changed");
                    ClearM1Page(true);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("cache changed");
                    }
                    break;
                }
                const uint64_t now = CurrentUnixTimeSeconds();
                if (response_metadata.expires_at < study_m1::kMinimumTrustedUnixTime ||
                    (now >= study_m1::kMinimumTrustedUnixTime &&
                     now >= response_metadata.expires_at)) {
                    ESP_LOGW(TAG, "M1 cached page metadata expired");
                    ClearM1Page(true);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("page expired");
                    }
                    break;
                }
                const bool metadata_matches =
                    have_local_frame && response_metadata.etag == local_metadata.etag &&
                    (!cached_before ||
                     (response_metadata.page_type == local_metadata.page_type &&
                      response_metadata.layout_version == local_metadata.layout_version &&
                      response_metadata.expires_at == local_metadata.expires_at &&
                      response_metadata.cache_epoch == local_metadata.cache_epoch));
                if (!metadata_matches) {
                    ESP_LOGW(TAG, "M1 304 metadata did not match the verified local page");
                    ClearM1Page(true);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("page error");
                    }
                    break;
                }
                if (sink_ != nullptr && !sink_->ShowPage(frame_, message.value != 0)) {
                    ESP_LOGE(TAG, "M1 cached page could not be queued for display");
                } else {
                    m1_page_id_ = page_id;
                    m1_page_etag_ = response_metadata.etag;
                    m1_home_etag_.clear();
                    ESP_LOGI(TAG, "M1 page restored from verified cache: %s", page_id.c_str());
                }
            } else if (result == -2 || result == -3) {
                // Stale or expired content must never remain on the panel: it
                // may already show the previous task or an answer snapshot.
                ClearM1Page(true);
                if (sink_ != nullptr) {
                    sink_->ShowStatus(result == -2 ? "page stale" : "page expired");
                }
            } else if (result == -4) {
                ClearM1Authorization();
                if (sink_ != nullptr) {
                    sink_->ShowStatus("device auth error");
                }
            } else if (result == -5) {
                M1PageResponseMetadata offline_metadata;
                if (LoadM1CachedPage(page_id, &offline_metadata)) {
                    bool displayed = true;
                    if (sink_ != nullptr) {
                        displayed = sink_->ShowPage(frame_, message.value != 0);
                    }
                    if (displayed) {
                        m1_page_id_ = page_id;
                        m1_page_etag_ = offline_metadata.etag;
                        m1_home_etag_.clear();
                        if (sink_ != nullptr) {
                            sink_->ShowStatus("offline");
                        }
                        ESP_LOGI(TAG, "M1 page served from offline cache: %s", page_id.c_str());
                    } else {
                        ESP_LOGE(TAG, "M1 offline cached page could not be queued");
                    }
                } else {
                    ClearM1Page(false);
                    if (sink_ != nullptr) {
                        sink_->ShowStatus("page unavailable");
                    }
                    ESP_LOGW(TAG, "M1 page service unavailable without verified cache");
                }
            } else {
                ESP_LOGE(TAG, "M1 page failed: %s", error.c_str());
                ClearM1Page(true);
                if (sink_ != nullptr) {
                    sink_->ShowStatus("page error");
                }
            }
            break;
        }

        case Command::kM1PlayAudio: {
            const std::string audio_id(message.text);
            const std::string url = StudyClient::GetInstance().M1AudioUrl(audio_id, "normal");
            if (url.empty()) {
                ESP_LOGE(TAG, "M1 audio unavailable: missing credentials");
                if (sink_ != nullptr) {
                    sink_->ShowStatus("audio unavailable");
                }
                break;
            }
            Application::GetInstance().PlayNotificationUrl(url);
            break;
        }

        case Command::kM1StatusText:
            if (sink_ != nullptr) {
                sink_->ShowStatus(std::string(message.text));
            }
            break;
#endif
    }
}

void StudyController::OnM1ProtocolJson(const cJSON* root) {
#if CONFIG_STUDY_M1_CORE
    const cJSON* type = cJSON_GetObjectItem(root, "type");
    const cJSON* event_id = cJSON_GetObjectItem(root, "event_id");
    if (!cJSON_IsString(type) || !cJSON_IsString(event_id)) {
        return;
    }
    if (strcmp(type->valuestring, "event.ack") == 0) {
        if (m1_key_enabled_.load()) {
            const cJSON* session_id = cJSON_GetObjectItem(root, "session_id");
            if (cJSON_IsString(session_id) && study_m1::IsOpaqueId(session_id->valuestring)) {
                std::lock_guard<std::mutex> guard(mutex_);
                m1_backend_session_id_ = session_id->valuestring;
            }
            m1_connection_attached_.store(true);
        }
        if (m1_events_.Acknowledge(event_id->valuestring)) {
            SendNextM1Event();
        }
    } else if (strcmp(type->valuestring, "event.error") == 0) {
        const cJSON* retryable = cJSON_GetObjectItem(root, "retryable");
        const bool keep_for_retry = cJSON_IsTrue(retryable);
        if (m1_events_.Reject(event_id->valuestring, keep_for_retry) && !keep_for_retry) {
            SendNextM1Event();
        }
    }
#endif
}

void StudyController::PlayDictationItemLocked() {
    std::string url;
    std::string subject;
    std::string prompt;
    size_t position = 0;
    size_t total = 0;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (dictation_.empty() || dictation_index_ >= dictation_.size()) {
            return;
        }
        const DictationItem& item = dictation_[dictation_index_];
        subject = item.subject.empty() ? dictation_subject_ : item.subject;
        url = StudyClient::GetInstance().DictationAudioUrl(subject, item.item_id);
        prompt = item.prompt;
        position = dictation_index_ + 1;
        total = dictation_.size();
    }

    ESP_LOGI(TAG, "dictation %u/%u prompt=%s", static_cast<unsigned>(position),
             static_cast<unsigned>(total), prompt.c_str());
    Application::GetInstance().PlayNotificationUrl(url);

    if (sink_ != nullptr) {
        char status[32];
        snprintf(status, sizeof(status), "%s %u/%u", subject == "chinese" ? "CN" : "EN",
                 static_cast<unsigned>(position), static_cast<unsigned>(total));
        sink_->ShowStatus(status);
    }
}

void StudyController::LoadCurrentPage() {
    StudyItem item;
    bool same_page = false;
    std::string etag;
    std::string mode;
    int position = 0;
    int total = 0;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        const StudyItem* current = CurrentItemLocked();
        if (current == nullptr) {
            return;
        }
        item = *current;
        mode = showing_answer_ ? "answer" : "question";
        same_page = (last_loaded_index_ == index_ && last_loaded_answer_ == showing_answer_);
        etag = same_page ? last_etag_ : item.etag;
        position = index_ + 1;
        total = static_cast<int>(queue_.items.size());
    }

    std::string error;
    std::string response_etag;
    const std::string page_url = item.UrlFor(mode);
    int result = StudyClient::GetInstance().FetchPage(page_url, etag, frame_, response_etag, error);

    // A 304 only helps when the frame on the panel is still the same page.
    if (result == 0 && !same_page) {
        result = StudyClient::GetInstance().FetchPage(page_url, "", frame_, response_etag, error);
    }

    if (result < 0) {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            last_error_ = error;
            last_loaded_index_ = -1;
        }
        ESP_LOGE(TAG, "page %s failed: %s", item.id.c_str(), error.c_str());
        if (sink_ != nullptr) {
            sink_->ShowStatus("net error");
        }
        return;
    }

    {
        std::lock_guard<std::mutex> guard(mutex_);
        last_loaded_index_ = index_;
        last_loaded_answer_ = showing_answer_;
        // Prefer the ETag the backend just sent; the queue does not carry one.
        last_etag_ = response_etag.empty() ? item.etag : response_etag;
        last_error_.clear();
    }

    if (sink_ != nullptr) {
        sink_->ShowPage(frame_, AllowsPartialRefresh(page_url));
        char status[24];
        snprintf(status, sizeof(status), "%d/%d %s", position, total, mode == "answer" ? "A" : "Q");
        sink_->ShowStatus(status);
    }
    ESP_LOGI(TAG, "page shown: item %s (%s) %d/%d", item.id.c_str(), mode.c_str(), position, total);
}

std::string StudyController::DescribeStatus() {
    std::lock_guard<std::mutex> guard(mutex_);

    std::string text;
#if CONFIG_STUDY_M1_CORE
    text = study_mode_active_.load() ? "学习模式锁定中" : "聊天模式";
#endif
    if (queue_.items.empty()) {
        if (!text.empty()) {
            text += "；";
        }
        text += "学习内容还没有加载";
    } else {
        if (!text.empty()) {
            text += "；";
        }
        text += "当前第 " + std::to_string(index_ + 1) + "/" +
                std::to_string(queue_.items.size()) + " 项";
        const StudyItem* item = CurrentItemLocked();
        if (item != nullptr) {
            if (!item->subject.empty()) {
                text += "，学科：" + item->subject;
            }
            if (!item->title.empty()) {
                text += "，内容：" + item->title;
            }
        }
        text += showing_answer_ ? "，正在显示答案" : "，正在显示题目";
    }

    if (pomodoro_running_) {
        text += "，番茄钟剩余 " + std::to_string(pomodoro_remaining_s_ / 60) + " 分 " +
                std::to_string(pomodoro_remaining_s_ % 60) + " 秒";
    } else if (pomodoro_paused_) {
        text += "，番茄钟已暂停，剩余 " + std::to_string(pomodoro_remaining_s_ / 60) + " 分 " +
                std::to_string(pomodoro_remaining_s_ % 60) + " 秒";
    }

    if (!last_error_.empty()) {
        text += "（最近一次错误：" + last_error_ + "）";
    }
    return text;
}
