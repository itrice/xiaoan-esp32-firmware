#ifndef _EPD_DISPLAY_75_H_
#define _EPD_DISPLAY_75_H_

#include "display.h"
#include "study/study_page_sink.h"

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

/**
 * 7.5 inch 800x480 monochrome e-paper panel driven by UC8179.
 *
 * The study backend renders every page into a 1bpp frame, so this class does not
 * typeset content: it composites a small local status strip (environment,
 * timer, battery) on top of the downloaded page and pushes the panel from a
 * dedicated task, because one full refresh blocks for roughly three seconds.
 *
 * Frame layout, matching the backend contract:
 *   - 800x480 pixels, 100 bytes per row, 480 rows, row major.
 *   - MSB first inside a byte.
 *   - 0 = black (ink), 1 = white.
 */
class Epaper75Display : public Display, public StudyPageSink {
public:
    static constexpr int kWidth = 800;
    static constexpr int kHeight = 480;
    static constexpr int kStride = kWidth / 8;
    static constexpr int kFrameBytes = kStride * kHeight;  // 48000

    struct Pins {
        spi_host_device_t host;
        gpio_num_t sck;
        gpio_num_t mosi;
        gpio_num_t cs;
        gpio_num_t dc;
        gpio_num_t rst;
        gpio_num_t busy;
        // The 7.5 inch UC8179 panel drives BUSY low while it is refreshing.
        bool busy_active_low = true;
        // The generic Good Display 7.5" panel needs the waveform tables loaded
        // explicitly after reset. Seeed's reTerminal panel uses its internal
        // OTP waveform and keeps this false.
        bool use_good_display_lut = false;
    };

    explicit Epaper75Display(const Pins& pins);
    ~Epaper75Display() override;

    // Bus, pin and panel bring-up. Call once, after construction.
    void Initialize();

    // Push one full page. `frame` must be kFrameBytes long and is copied before
    // the call returns. Returns false when the frame is unusable.
    bool ShowPage(const uint8_t* frame) override;
    bool ShowPage(const uint8_t* frame, bool allow_partial) override;

    // Local status strip values; pass a negative value to hide an item.
    void SetBatteryLevel(int percent);
    void SetTimer(int64_t remaining_seconds, bool running) override;
    // Test firmware only: shows the active deployment in the reserved strip.
    void SetEnvironmentLabel(const char* label);

    // Enables region/status-strip partial refresh. A full refresh is forced for
    // every 15 partial updates so residual ink does not accumulate.
    void SetPartialRefreshEnabled(bool enabled);
    bool SupportsPartialRefresh() const override { return partial_refresh_enabled_; }

    // Display interface. The panel cannot typeset chat text locally, so these
    // keep the last value for debugging and never block the caller on a refresh.
    void SetStatus(const char* status) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;

protected:
    bool Lock(int timeout_ms) override;
    void Unlock() override;

private:
    static void RefreshTaskEntry(void* arg);
    void RefreshTask();

    void InitGpio();
    void InitSpi();
    void HardReset();
    void PanelInit();
    void InitGoodDisplayPanel();
    void InitPartialPanel();
    void LoadGoodDisplayLut();

    void SendCommand(uint8_t command);
    void SendData(uint8_t data);
    void SendBytes(const uint8_t* data, size_t size);
    void WaitBusy(const char* stage);

    void PushFrame(const uint8_t* frame);
    bool FindDirtyRect(const uint8_t* current, const uint8_t* previous, int* x1, int* y1, int* x2,
                       int* y2) const;
    void PushPartialRegion(const uint8_t* frame, int x1, int y1, int x2, int y2);
    void SetPartialWindow(int x1, int y1, int x2, int y2);
    void FillFrame(uint8_t value);
    void ComposeLocked();
    void DrawStatusLocked();
    void RequestRefresh();

    void DrawTextLocked(int x, int y, const char* text, int scale);
    void DrawBatteryLocked(int x, int y, int percent);
    void SetPixelLocked(int x, int y, bool black);

    Pins pins_;
    spi_device_handle_t spi_ = nullptr;

    // Guarded by mutex_. page_ is what the backend sent, frame_ is page_ plus
    // the local status strip, and tx_frame_ is the snapshot being pushed.
    std::timed_mutex mutex_;
    uint8_t* page_ = nullptr;
    uint8_t* frame_ = nullptr;
    uint8_t* tx_frame_ = nullptr;
    uint8_t scratch_[4096] = {};

    int battery_percent_ = -1;
    int64_t timer_seconds_ = -1;
    bool timer_running_ = false;
    std::string environment_label_;

    bool initialized_ = false;
    bool have_displayed_frame_ = false;
    bool dirty_ = false;
    // True when page_ changed, so the next refresh must cover the whole panel.
    bool page_dirty_ = true;
    bool partial_refresh_enabled_ = false;
    int partials_since_full_ = 0;
    SemaphoreHandle_t refresh_sem_ = nullptr;
    TaskHandle_t refresh_task_ = nullptr;
};

#endif  // _EPD_DISPLAY_75_H_
