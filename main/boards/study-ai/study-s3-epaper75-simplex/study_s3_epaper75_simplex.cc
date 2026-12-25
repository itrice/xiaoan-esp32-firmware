#include "wifi_board.h"

#include "application.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "display/epd_display/epd_display_75.h"
#include "display/text_scale.h"
#include "study/m1_device_config.h"
#include "study/study_controller.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_system.h>

#include "settings.h"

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

    void InitializeDisplay() {
        display_.Initialize();
        display_.SetPartialRefreshEnabled(EPD_ENABLE_PARTIAL_REFRESH != 0);
        display_.SetStatus("starting");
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
            // device identity makes a revoked terminal return to QR pairing.
            Settings settings("study_m1", true);
            settings.EraseKey("device_id");
            settings.EraseKey("device_token");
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
        InitializeDisplay();
        InitializeButtons();

        StudyController::GetInstance().Initialize(&display_);
        StudyController::GetInstance().RegisterMcpTools();
        ESP_LOGI(TAG, "board initialized");
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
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
