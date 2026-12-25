#ifndef STUDY_CONTROLLER_H
#define STUDY_CONTROLLER_H

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "display/text_scale.h"
#include "study_client.h"
#include "study_page_sink.h"

struct cJSON;
#if CONFIG_STUDY_M1_CORE
#include "m1_device_core.h"
#endif

/**
 * Study session state: which item is on screen, whether the answer page is
 * shown, and the pomodoro timer.
 *
 * Every public method only enqueues a command, so callers on the main task, the
 * protocol task or an MCP handler never block on the network. A single worker
 * task owns the HTTP traffic and the panel refreshes.
 */
class StudyController {
public:
    static StudyController& GetInstance();

    // Called once from the board constructor, after the panel is initialized.
    void Initialize(StudyPageSink* sink);
    void RegisterMcpTools();

    void RequestQueueReload();
    void Next();
    void Prev();
    void ToggleAnswer();
    void PlayCurrentAudio();
    void StartPomodoro(int minutes, std::string music_url = "", std::string music_title = "");
    void PausePomodoro();
    void ResumePomodoro();
    void StopPomodoro();
    void SetTextScaleFromServer(display_text::TextScale scale);

    // Dictation session (firmware side): fetch the queue, play each word's
    // pre-generated OGG, advance on command.
    void StartDictation(const std::string& subject, const std::string& scope);
    void NextDictation();
    void RepeatDictation();
    void StopDictation();

    // Legacy non-M1 server-driven flow. Production deployment uses
    // xiaoan-agent's deterministic M1 gateway; the device remains a thin
    // page/status sink. All methods are safe from the MCP/websocket task.
    void ShowHome();
    void ShowPageFromServer(const std::string& url);
    void ShowStatusFromServer(const std::string& text);
    void SetStudyModeFromServer(bool active);
    // End a server-owned session on the device side: clear the mode flag and the
    // status strip. Exposed as `self.study.stop` so the model always has a real
    // tool to call when the child asks to stop studying; without it the model
    // tends to speak the tool name instead ("self_study_stop{}").
    void StopStudyFromServer();
    bool IsStudyModeActive() const { return study_mode_active_.load(); }
    void ReportStudyKey(const std::string& command);
    // Coordinates the single hardware key with the server-driven M1 session.
    // Returns true when the press was consumed as a learning intent (or safely
    // ignored while a non-dictation task is active).
    bool HandleM1Key();
#if CONFIG_STUDY_M1_CORE
    void ApplyM1CacheEpoch(uint64_t cache_epoch);
    void ShowM1Page(const std::string& page_id, bool allow_partial);
    void PlayM1Audio(const std::string& audio_id);
#endif
    void OnM1ChannelOpened();
    void OnM1ProtocolJson(const cJSON* root);
    // Starts the device-initiated QR pairing flow when no device token is
    // provisioned. Safe to call after each network connection.
    void EnsureM1Pairing();

    // Human readable state for the MCP tools; never blocks on the network.
    std::string DescribeStatus();

private:
    enum class Command : uint8_t {
        kReloadQueue,
        kNext,
        kPrev,
        kToggleAnswer,
        kPlayAudio,
        kStartPomodoro,
        kPausePomodoro,
        kResumePomodoro,
        kStopPomodoro,
        kPomodoroTick,
        kDictationStart,
        kDictationNext,
        kDictationRepeat,
        kDictationStop,
        kStudyShowPage,
        kStudyStatusText,
        kApplyTextScale,
#if CONFIG_STUDY_M1_CORE
        kM1ShowPage,
        kM1ShowHome,
        kM1PlayAudio,
        kM1StatusText,
        kM1ApplyCacheEpoch,
#endif
    };

    struct CommandMessage {
        Command command = Command::kReloadQueue;
        int value = 0;
        uint64_t value64 = 0;
        // FreeRTOS queues copy this struct byte for byte, so the payload must be
        // inline storage: an std::string member would leave the queue holding a
        // pointer into the sender's local temporary. 257 bytes covers an
        // absolute page URL (256) plus the terminator.
        char text[257] = {};
    };

    StudyController() = default;

    static void WorkerEntry(void* arg);
    static void PomodoroTickEntry(void* arg);
    static void RetryTimerEntry(void* arg);
#if CONFIG_STUDY_M1_CORE
    static void M1PairingTaskEntry(void* arg);
#endif

    void WorkerLoop();
    void Handle(Command command, int value);
    void Handle(CommandMessage& message);
    void LoadCurrentPage();
    const StudyItem* CurrentItemLocked() const;
    void Enqueue(Command command, int value = 0);
    void EnqueueText(Command command, const std::string& text, int value = 0);
    void ScheduleRetry();
    void CancelRetry();
    void PersistStudyModeLock(bool active);
#if CONFIG_STUDY_M1_CORE
    enum class M1KeyPhase : uint8_t {
        kIdle,
        kAwaitingResponse,
        kPaused,
    };
    void SetM1KeyStateFromStatus(const std::string& status);
    void SendNextM1Event();
    void EnsureM1ResumeQueued();
    bool LoadM1CachedPage(const std::string& page_id, M1PageResponseMetadata* metadata);
    bool EstablishM1CacheEpoch(uint64_t cache_epoch);
    void ResetM1Authorization();
    void ClearM1Authorization();
    void ClearM1Page(bool clear_cache);
#endif

    StudyPageSink* sink_ = nullptr;
    QueueHandle_t commands_ = nullptr;
    TaskHandle_t worker_ = nullptr;
    esp_timer_handle_t pomodoro_timer_ = nullptr;
    esp_timer_handle_t retry_timer_ = nullptr;
    bool partial_refresh_ = false;
    int retry_count_ = 0;

    std::mutex mutex_;
    StudyQueue queue_;
    int index_ = -1;
    bool showing_answer_ = false;
    int last_loaded_index_ = -1;
    bool last_loaded_answer_ = false;
    std::string last_etag_;
    std::string last_error_;

    uint8_t* frame_ = nullptr;

    // Last page requested by the server, kept so a repeated request can be
    // conditional (If-None-Match) and a different page never reuses the ETag.
    std::string server_page_url_;
    std::string server_page_etag_;
    std::string m1_page_id_;
    std::string m1_page_etag_;
    std::string m1_home_etag_;
#if CONFIG_STUDY_M1_CORE
    std::unique_ptr<study_m1::BlobStore> m1_store_;
    study_m1::DeviceEventQueue m1_events_;
    study_m1::DevicePageCache m1_page_cache_;
    uint64_t m1_cache_epoch_ = 0;
    bool m1_cache_trusted_ = false;
    std::atomic<bool> m1_key_enabled_{false};
    std::atomic<bool> m1_key_dictation_{false};
    std::atomic<M1KeyPhase> m1_key_phase_{M1KeyPhase::kIdle};
    std::atomic<bool> m1_connection_attached_{false};
    std::string m1_backend_session_id_;
    TaskHandle_t m1_pairing_task_ = nullptr;
#endif

    // True from the moment study mode is entered until an explicit
    // self.study.set_mode(false) / legacy stop command unlocks it. Completion,
    // expiry, abort, reconnect, and terminal status text never clear this.
    // Written from the MCP task and read from the button/worker tasks.
    std::atomic<bool> study_mode_active_{false};

    int pomodoro_remaining_s_ = 0;
    bool pomodoro_running_ = false;
    bool pomodoro_paused_ = false;
    std::string pending_music_url_;
    std::string pending_music_title_;

    // Dictation session state.
    std::vector<DictationItem> dictation_;
    size_t dictation_index_ = 0;
    std::string dictation_subject_;
    std::string pending_subject_;
    std::string pending_scope_;
    void PlayDictationItemLocked();
};

#endif  // STUDY_CONTROLLER_H
