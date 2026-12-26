#include "wifi_board.h"

#include "application.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "display/epd_display/epd_display_75.h"
#include "display/text_scale.h"
#include "settings.h"
#include "study/m1_device_config.h"
#include "study/study_controller.h"

#include <driver/gpio.h>
#include <esp_console.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#define TAG "StudyEpaper75Simplex"

/**
 * 学生学习助手: ESP32-S3 + 7.5 inch UC8179 e-paper on the existing TFT
 * breadboard's audio wiring.
 *
 * This is the same panel and the same study session as
 * study-ai/study-s3-epaper75, with two differences:
 *
 *   - Audio uses two independent I2S buses: microphone SCK=21, WS=47, DIN=1;
 *     amplifier BCLK=15, LRC=16, DIN=7.
 *   - The panel's BUSY line is on GPIO14 for this board identity.
 *
 * It is a separate board identity on purpose: OTA and the backend report
 * `board.type`, and reusing `study-epaper-75` would let a firmware built for
 * the other wiring land on this board.
 */
class StudyEpaper75SimplexBoard : public WifiBoard {
private:
    Button boot_button_;
    Epaper75Display display_;
    bool startup_home_pending_ = true;

#if CONFIG_STUDY_M1_ENV_SWITCH
    static void PrintEnvironmentStatus() {
        const study_m1::DeploymentEnvironment environment = study_m1::CurrentEnvironment();
        std::string origin;
        std::string origin_error;
        const bool origin_ready = study_m1::LoadAgentOrigin(&origin, &origin_error);
        std::string config_error;
        study_m1::DeviceConfig config;
        const bool has_credentials = study_m1::LoadDeviceConfig(&config, &config_error);
        const std::string_view environment_name = study_m1::DeploymentEnvironmentName(environment);
        std::printf("environment=%.*s\r\n", static_cast<int>(environment_name.size()),
                    environment_name.data());
        std::printf("origin=%s\r\n", origin_ready ? origin.c_str() : "<unavailable>");
        std::printf("paired=%s\r\n", has_credentials ? "yes" : "no");
        if (!origin_ready && !origin_error.empty()) {
            std::printf("origin_error=%s\r\n", origin_error.c_str());
        }
    }

    static int EnvironmentConsoleCommand(int argc, char** argv) {
        if (argc == 1 || (argc == 2 && std::strcmp(argv[1], "status") == 0)) {
            PrintEnvironmentStatus();
            return 0;
        }
        if (argc != 2) {
            std::printf("usage: env [status|dev|prod]\r\n");
            return 1;
        }

        study_m1::DeploymentEnvironment target = study_m1::DeploymentEnvironment::kProd;
        if (!study_m1::ParseDeploymentEnvironment(argv[1], &target)) {
            std::printf("invalid environment: %s\r\n", argv[1]);
            std::printf("usage: env [status|dev|prod]\r\n");
            return 1;
        }

        bool changed = false;
        std::string error;
        if (!study_m1::SetDeploymentEnvironment(target, &changed, &error)) {
            std::printf("environment switch failed: %s\r\n",
                        error.empty() ? "unknown error" : error.c_str());
            return 1;
        }
        if (!changed) {
            std::printf("already using %.*s\r\n",
                        static_cast<int>(study_m1::DeploymentEnvironmentName(target).size()),
                        study_m1::DeploymentEnvironmentName(target).data());
            PrintEnvironmentStatus();
            return 0;
        }

        std::printf("switching environment to %.*s; rebooting\r\n",
                    static_cast<int>(study_m1::DeploymentEnvironmentName(target).size()),
                    study_m1::DeploymentEnvironmentName(target).data());
        std::fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
        return 0;
    }

    void InitializeEnvironmentConsole() {
        esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
        repl_config.max_cmdline_length = 64;
        repl_config.prompt = "xiaoan>";

        const esp_console_cmd_t command = {
            .command = "env",
            .help = "Show or switch the active M1 deployment environment",
            .hint = "env [status|dev|prod]",
            .func = &EnvironmentConsoleCommand,
            .argtable = nullptr,
        };
        esp_err_t result = esp_console_cmd_register(&command);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "environment console command registration failed: %s",
                     esp_err_to_name(result));
            return;
        }

        esp_console_repl_t* repl = nullptr;
        esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
        result = esp_console_new_repl_uart(&uart_config, &repl_config, &repl);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "environment console initialization failed: %s", esp_err_to_name(result));
            return;
        }
        result = esp_console_start_repl(repl);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "environment console start failed: %s", esp_err_to_name(result));
            return;
        }
        ESP_LOGI(TAG, "environment console ready: env [status|dev|prod]");
    }
#endif

    void InitializeDisplay() {
        display_.Initialize();
        display_.SetPartialRefreshEnabled(EPD_ENABLE_PARTIAL_REFRESH != 0);
        display_.SetStatus("starting");
#if CONFIG_STUDY_M1_ENV_SWITCH
        const std::string label(
            study_m1::DeploymentEnvironmentLabel(study_m1::CurrentEnvironment()));
        display_.SetEnvironmentLabel(label.c_str());
        ESP_LOGI(TAG, "M1 environment: %s", label.c_str());
#endif
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
#if CONFIG_STUDY_M1_CORE
            // M1 has one physical key. During a dictation it is the required
            // replay key; while paused it resumes the session. Both become
            // idempotent device.event intents through StudyController.
            if (StudyController::GetInstance().HandleM1Key()) {
                return;
            }
#else
            // In a server-owned study session the key is the hands-free fallback
            // for "下一个": report it as a spoken command instead of opening chat.
            if (StudyController::GetInstance().IsStudyModeActive()) {
                StudyController::GetInstance().ReportStudyKey("下一个");
                return;
            }
#endif
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
#if CONFIG_STUDY_M1_CORE
        boot_button_.OnLongPress([this]() {
            // Keep the Agent origin and Wi-Fi provisioning. Clearing only the
            // active environment identity makes the next boot fail closed,
            // clear local M1 state, and return to QR pairing without touching
            // the other environment.
            study_m1::ClearCurrentEnvironmentCredentials();
            // The learning lock belongs to the previous binding and must not
            // carry over to the next child paired on this device.
            Settings settings("study_m1", true);
            settings.EraseKey("mode_locked");
            display_.ShowStatus("pairing reset");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        });
#endif
    }

public:
    StudyEpaper75SimplexBoard()
        : boot_button_(BOOT_BUTTON_GPIO),
          display_(Epaper75Display::Pins{EPD_SPI_HOST, EPD_SPI_SCK_PIN, EPD_SPI_MOSI_PIN,
                                         EPD_SPI_CS_PIN, EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN,
                                         EPD_BUSY_ACTIVE_LOW != 0, true}) {
#if CONFIG_STUDY_M1_ENV_SWITCH
        study_m1::InitializeDeviceProfiles();
#endif
        InitializeDisplay();
        InitializeButtons();

        StudyController::GetInstance().Initialize(&display_);
        StudyController::GetInstance().RegisterMcpTools();
#if CONFIG_STUDY_M1_ENV_SWITCH
        InitializeEnvironmentConsole();
#endif
        ESP_LOGI(TAG, "board initialized");
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                               AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                                               AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_SPK_SLOT_MASK,
                                               AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS,
                                               AUDIO_I2S_MIC_GPIO_DIN, I2S_STD_SLOT_LEFT);
        if (audio_codec.input_gain() <= 0.0f) {
            audio_codec.SetInputGain(AUDIO_MIC_GAIN);
        }
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return &display_; }

protected:
    void AddDisplayStatus(cJSON* screen) override {
        cJSON_AddStringToObject(
            screen,
            "text_scale",
            display_text::Name(display_text::Load())
        );
    }

public:
    void OnNetworkConnected() override {
        if (!startup_home_pending_) {
            return;
        }
        startup_home_pending_ = false;
#if CONFIG_STUDY_M1_CORE
        StudyController::GetInstance().EnsureM1Pairing();
        study_m1::DeviceConfig config;
        if (study_m1::LoadDeviceConfig(&config)) {
            ESP_LOGI(TAG, "requesting authenticated home dashboard");
            StudyController::GetInstance().ShowHome();
        }
#else
        StudyController::GetInstance().ShowHome();
#endif
    }
};

DECLARE_BOARD(StudyEpaper75SimplexBoard);
