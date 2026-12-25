#include "wifi_board.h"

#include "application.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "display/epd_display/epd_display_75.h"
#include "study/study_controller.h"

#include <esp_log.h>

#define TAG "StudyEpaper75"

/**
 * 学生学习助手: ESP32-S3 + 7.5 inch UC8179 e-paper + breadboard audio.
 *
 * The panel only shows pages rendered by the study backend; this board wires the
 * hardware and maps the physical keys to the generic assistant actions.
 */
class StudyEpaper75Board : public WifiBoard {
private:
    Button boot_button_;
    Button prev_button_;
    Button next_button_;
    Button action_button_;
    Epaper75Display display_;
    bool startup_home_pending_ = true;

    void InitializeDisplay() {
        display_.Initialize();
        display_.SetPartialRefreshEnabled(EPD_ENABLE_PARTIAL_REFRESH != 0);
        display_.SetStatus("starting");
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (StudyController::GetInstance().IsStudyModeActive()) {
                StudyController::GetInstance().ReportStudyKey("下一个");
                return;
            }
            app.ToggleChatState();
        });

        next_button_.OnClick([this]() {
            StudyController::GetInstance().Next();
            ESP_LOGI(TAG, "next item");
        });
        next_button_.OnLongPress([this]() {
            auto codec = GetAudioCodec();
            int volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            ESP_LOGI(TAG, "volume up: %d", volume);
        });

        prev_button_.OnClick([this]() {
            StudyController::GetInstance().Prev();
            ESP_LOGI(TAG, "previous item");
        });
        prev_button_.OnLongPress([this]() {
            auto codec = GetAudioCodec();
            int volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            ESP_LOGI(TAG, "volume down: %d", volume);
        });

        action_button_.OnClick([this]() {
            StudyController::GetInstance().ToggleAnswer();
            ESP_LOGI(TAG, "toggle answer");
        });
        action_button_.OnLongPress([this]() {
            StudyController::GetInstance().PlayCurrentAudio();
            ESP_LOGI(TAG, "play dictation audio");
        });
    }

public:
    StudyEpaper75Board()
        : boot_button_(BOOT_BUTTON_GPIO),
          prev_button_(BUTTON_PREV_GPIO),
          next_button_(BUTTON_NEXT_GPIO),
          action_button_(BUTTON_ACTION_GPIO),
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
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                              AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                                              AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return &display_; }

    void OnNetworkConnected() override {
        if (!startup_home_pending_) {
            return;
        }
        startup_home_pending_ = false;
        StudyController::GetInstance().ShowHome();
    }
};

DECLARE_BOARD(StudyEpaper75Board);
