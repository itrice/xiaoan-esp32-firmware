"""Exercise M1 startup greeting selection and protocol request building on the host."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

from test_startup_wake_word_hint import definition


ROOT = Path(__file__).resolve().parents[2]


class StartupGreetingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++17 compiler")

        application_source = (ROOT / "main/application.cc").read_text()
        protocol_source = (ROOT / "main/protocols/protocol.cc").read_text()
        application_methods = "\n".join(
            definition(application_source, signature)
            for signature in (
                "void Application::HandleNetworkConnectedEvent()",
                "void Application::PlayStartupGreetingUnbound()",
                "void Application::PlayStartupGreetingOffline()",
                "void Application::PlayStartupGreetingUnboundNow()",
                "void Application::PlayStartupGreetingOfflineNow()",
                "void Application::PlayStartupGreetingLocal(",
                "void Application::PlayStartupGreetingCompatibilityNow()",
                "void Application::StartStartupGreetingChannel()",
                "void Application::HandleStartupGreetingTimeout()",
            )
        )
        request_method = definition(
            protocol_source,
            "bool Protocol::SendStartupGreetingRequest()",
        )

        source = textwrap.dedent(
            r'''
                #include <atomic>
                #include <cassert>
                #include <cstdint>
                #include <functional>
                #include <memory>
                #include <string>
                #include <string_view>
                #include <vector>

                #define CONFIG_STUDY_M1_CORE 1
                #define CONFIG_LANGUAGE_ZH_CN 1
                #define TAG "HostApplication"
                #define ESP_LOGI(...) ((void)0)
                #define ESP_LOGW(...) ((void)0)

                using esp_err_t = int;
                constexpr esp_err_t ESP_OK = 0;
                constexpr const char* esp_err_to_name(esp_err_t) { return "ERR"; }
                using esp_timer_handle_t = int*;
                int* last_timer_started = nullptr;
                uint64_t last_timer_delay = 0;
                esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t delay) {
                    last_timer_started = timer;
                    last_timer_delay = delay;
                    return ESP_OK;
                }
                int esp_timer_stop(esp_timer_handle_t) { return ESP_OK; }

                enum DeviceState {
                    kDeviceStateStarting,
                    kDeviceStateWifiConfiguring,
                    kDeviceStateActivating,
                    kDeviceStateConnecting,
                    kDeviceStateIdle,
                };

                enum class StartupGreetingStage : uint8_t {
                    kPending,
                    kConnecting,
                    kAwaitingServer,
                    kComplete,
                };

                namespace study_m1 {
                struct DeviceConfig {};
                bool bound = false;
                bool LoadDeviceConfig(DeviceConfig*, std::string* = nullptr) {
                    return bound;
                }
                }

                namespace Lang::Sounds {
                inline constexpr std::string_view OGG_WELCOME = "OGG_WELCOME";
                inline constexpr std::string_view OGG_WELCOME_OFFLINE = "OGG_WELCOME_OFFLINE";
                inline constexpr std::string_view OGG_WELCOME_UNBOUND = "OGG_WELCOME_UNBOUND";
                }

                class Display {
                public:
                    void UpdateStatusBar(bool) {}
                };

                class Board {
                public:
                    Display display_;
                    bool network_connected = false;
                    static Board& GetInstance() { static Board board; return board; }
                    Display* GetDisplay() { return &display_; }
                    void OnNetworkConnected() { network_connected = true; }
                };

                class AudioService {
                public:
                    std::vector<std::string> played;
                    void PlaySound(const std::string_view& sound) {
                        played.emplace_back(sound);
                    }
                };

                class Protocol {
                public:
                    bool can_open = true;
                    bool opened = false;
                    bool send_result = true;
                    int open_calls = 0;
                    int close_calls = 0;
                    std::string session_id_;
                    std::string sent;

                    bool OpenAudioChannel() {
                        ++open_calls;
                        opened = can_open;
                        return can_open;
                    }
                    void CloseAudioChannel(bool = true) {
                        ++close_calls;
                        opened = false;
                    }
                    bool IsAudioChannelOpened() const { return opened; }
                    bool SendText(const std::string& text) {
                        sent = text;
                        return send_result;
                    }
                    bool SendStartupGreetingRequest();
                };

                int task_create_calls = 0;
                int xTaskCreate(void (*)(void*), const char*, unsigned, void*, int, void**) {
                    ++task_create_calls;
                    return 1;
                }
                void vTaskDelete(void*) {}

                class Application {
                public:
                    AudioService audio_service_;
                    std::vector<std::string> scheduled_sounds;
                    Protocol* protocol_ = nullptr;
                    DeviceState state = kDeviceStateStarting;
                    StartupGreetingStage startup_greeting_stage_ = StartupGreetingStage::kPending;
                    std::atomic<bool> startup_greeting_fallback_active_{false};
                    std::atomic<bool> startup_greeting_response_received_{false};
                    std::string last_error_message_;
                    esp_timer_handle_t startup_greeting_timer_ = nullptr;
                    void* activation_task_handle_ = nullptr;

                    bool SetDeviceState(DeviceState next) {
                        state = next;
                        return true;
                    }
                    DeviceState GetDeviceState() const { return state; }
                    template <class T>
                    void Schedule(T callback) {
                        callback();
                    }
                    void HandleNetworkConnectedEvent();
                    void ActivationTask() {}
                    void PlayStartupGreetingUnbound();
                    void PlayStartupGreetingOffline();
                    void PlayStartupGreetingUnboundNow();
                    void PlayStartupGreetingOfflineNow();
                    void PlayStartupGreetingLocal(
                        const std::string_view& sound,
                        bool allow_fallback);
                    void PlayStartupGreetingCompatibilityNow();
                    void StartStartupGreetingChannel();
                    void HandleStartupGreetingTimeout();
                };
            '''
        )
        checks = textwrap.dedent(
            r'''
                int main() {
                    {
                        study_m1::bound = false;
                        Board::GetInstance().network_connected = false;
                        task_create_calls = 0;
                        Protocol protocol;
                        Application app;
                        app.protocol_ = &protocol;
                        app.state = kDeviceStateStarting;

                        app.HandleNetworkConnectedEvent();

                        assert(app.state == kDeviceStateActivating);
                        assert(Board::GetInstance().network_connected);
                        assert(task_create_calls == 0);
                        assert(protocol.open_calls == 0);
                        assert(app.startup_greeting_stage_ == StartupGreetingStage::kComplete);
                        assert(app.audio_service_.played ==
                               std::vector<std::string>{"OGG_WELCOME_UNBOUND"});
                        app.PlayStartupGreetingOffline();
                        assert(app.audio_service_.played.size() == 1);
                    }
                    {
                        Protocol protocol;
                        protocol.can_open = false;
                        Application app;
                        app.protocol_ = &protocol;
                        app.state = kDeviceStateIdle;

                        app.StartStartupGreetingChannel();

                        assert(app.startup_greeting_stage_ == StartupGreetingStage::kComplete);
                        assert(app.state == kDeviceStateIdle);
                        assert(protocol.open_calls == 1);
                        assert(protocol.close_calls == 1);
                        assert(app.audio_service_.played ==
                               std::vector<std::string>{"OGG_WELCOME_OFFLINE"});
                        app.PlayStartupGreetingOffline();
                        assert(app.audio_service_.played.size() == 1);
                    }
                    {
                        int timer = 0;
                        Protocol protocol;
                        Application app;
                        app.protocol_ = &protocol;
                        app.startup_greeting_timer_ = &timer;
                        app.state = kDeviceStateIdle;

                        app.StartStartupGreetingChannel();

                        assert(app.startup_greeting_stage_ ==
                               StartupGreetingStage::kAwaitingServer);
                        assert(app.startup_greeting_fallback_active_.load());
                        assert(app.state == kDeviceStateIdle);
                        assert(protocol.open_calls == 1);
                        assert(protocol.sent ==
                               R"({"type":"startup","state":"request"})");
                        assert(last_timer_started == &timer);
                        assert(last_timer_delay == 15ULL * 1000 * 1000);

                        app.StartStartupGreetingChannel();
                        assert(protocol.open_calls == 1);

                        // A tts/start response closes the timeout race even
                        // if its event was already queued.
                        app.startup_greeting_response_received_.store(true);
                        app.HandleStartupGreetingTimeout();
                        assert(protocol.close_calls == 0);
                        assert(app.audio_service_.played.empty());
                    }
                    {
                        Protocol protocol;
                        Application app;
                        app.protocol_ = &protocol;
                        app.protocol_->opened = true;
                        app.startup_greeting_stage_ = StartupGreetingStage::kAwaitingServer;
                        app.startup_greeting_fallback_active_.store(true);
                        app.state = kDeviceStateIdle;

                        app.HandleStartupGreetingTimeout();

                        assert(app.startup_greeting_stage_ ==
                               StartupGreetingStage::kComplete);
                        assert(!app.startup_greeting_fallback_active_.load());
                        assert(protocol.close_calls == 1);
                        assert(app.audio_service_.played ==
                               std::vector<std::string>{"OGG_WELCOME"});
                        app.PlayStartupGreetingOffline();
                        assert(app.audio_service_.played.size() == 1);
                    }
                    {
                        Application app;
                        app.startup_greeting_stage_ = StartupGreetingStage::kAwaitingServer;
                        app.startup_greeting_fallback_active_.store(true);

                        app.PlayStartupGreetingCompatibilityNow();
                        app.PlayStartupGreetingCompatibilityNow();

                        assert(app.startup_greeting_stage_ ==
                               StartupGreetingStage::kComplete);
                        assert(!app.startup_greeting_fallback_active_.load());
                        assert(app.audio_service_.played ==
                               std::vector<std::string>{"OGG_WELCOME"});
                    }
                    {
                        Protocol protocol;
                        protocol.session_id_ = "session-001";
                        Application app;
                        app.protocol_ = &protocol;
                        app.state = kDeviceStateIdle;

                        app.StartStartupGreetingChannel();

                        assert(protocol.sent ==
                               R"({"session_id":"session-001","type":"startup","state":"request"})");
                    }
                    return 0;
                }
            '''
        )

        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        path = Path(cls.directory.name)
        generated = path / "startup_greeting.cc"
        generated.write_text(source + "\n" + application_methods + "\n" + request_method + "\n" + checks)
        cls.executable = path / "startup_greeting"
        compiled = subprocess.run(
            compiler + ["-std=c++17", str(generated), "-o", str(cls.executable)],
            capture_output=True,
            text=True,
        )
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def test_startup_greeting_states_and_protocol_request(self) -> None:
        result = subprocess.run(
            [str(self.executable)],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
