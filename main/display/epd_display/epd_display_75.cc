#include "epd_display_75.h"

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#define TAG "Epaper75"

namespace {

// UC8179 command set as used by the 7.5 inch 800x480 panel.
constexpr uint8_t kCmdPanelSetting = 0x00;
constexpr uint8_t kCmdPowerSetting = 0x01;
constexpr uint8_t kCmdPowerOn = 0x04;
constexpr uint8_t kCmdBoosterSoftStart = 0x06;
constexpr uint8_t kCmdDataStartTransmission1 = 0x10;  // previous frame
constexpr uint8_t kCmdDisplayRefresh = 0x12;
constexpr uint8_t kCmdDataStartTransmission2 = 0x13;  // new frame
constexpr uint8_t kCmdDualSpi = 0x15;
constexpr uint8_t kCmdPartialWindow = 0x90;
constexpr uint8_t kCmdPartialIn = 0x91;
constexpr uint8_t kCmdVcomAndDataInterval = 0x50;
constexpr uint8_t kCmdTconSetting = 0x60;
constexpr uint8_t kCmdResolution = 0x61;
constexpr uint8_t kCmdLutVcom = 0x20;
constexpr uint8_t kCmdLutWw = 0x21;
constexpr uint8_t kCmdLutKw = 0x22;
constexpr uint8_t kCmdLutWk = 0x23;
constexpr uint8_t kCmdLutKk = 0x24;

// Match the known-good Seeed_GFX UC8179 setup. Bulk transfers still bounce
// through scratch_ because SPI DMA cannot read the PSRAM frame buffers.
constexpr int kSpiClockHz = 10 * 1000 * 1000;
constexpr int kBusyTimeoutMs = 20000;
constexpr int kRefreshCoalesceMs = 50;
// A partial refresh leaves faint ghosts behind; force a full one periodically.
constexpr int kMaxPartialsBeforeFull = 6;

// 5x7 glyphs, one byte per column, bit 0 is the top row.
const uint8_t kDigits[10][5] = {
    {0x3E, 0x51, 0x49, 0x45, 0x3E},  // 0
    {0x00, 0x42, 0x7F, 0x40, 0x00},  // 1
    {0x42, 0x61, 0x51, 0x49, 0x46},  // 2
    {0x21, 0x41, 0x45, 0x4B, 0x31},  // 3
    {0x18, 0x14, 0x12, 0x7F, 0x10},  // 4
    {0x27, 0x45, 0x45, 0x45, 0x39},  // 5
    {0x3C, 0x4A, 0x49, 0x49, 0x30},  // 6
    {0x01, 0x71, 0x09, 0x05, 0x03},  // 7
    {0x36, 0x49, 0x49, 0x49, 0x36},  // 8
    {0x06, 0x49, 0x49, 0x29, 0x1E},  // 9
};

const uint8_t kGlyphColon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};
const uint8_t kGlyphDash[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
const uint8_t kGlyphD[5] = {0x7F, 0x41, 0x41, 0x41, 0x3E};
const uint8_t kGlyphE[5] = {0x7F, 0x49, 0x49, 0x49, 0x41};
const uint8_t kGlyphV[5] = {0x1F, 0x20, 0x40, 0x20, 0x1F};
const uint8_t kGlyphP[5] = {0x7F, 0x09, 0x09, 0x09, 0x06};
const uint8_t kGlyphR[5] = {0x7F, 0x09, 0x19, 0x29, 0x46};
const uint8_t kGlyphO[5] = {0x3E, 0x41, 0x41, 0x41, 0x3E};

// UC8179 waveform tables from the Good Display/Seeed_GFX driver that has
// already refreshed this exact panel successfully. A Good Display panel without
// an OTP waveform remains blank even though SPI, RESET and BUSY are all valid.
const uint8_t kGoodDisplayLutVcom[42] = {
    0x26, 0x0F, 0x18, 0x18, 0x14, 0x01, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
const uint8_t kGoodDisplayLutWw[42] = {
    0x55, 0x06, 0x0C, 0x17, 0x02, 0x01, 0x2A, 0x02, 0x1C, 0x02, 0x0D, 0x01, 0x80, 0x02,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
const uint8_t kGoodDisplayLutKw[42] = {
    0x55, 0x06, 0x0C, 0x17, 0x02, 0x01, 0x2A, 0x02, 0x1C, 0x02, 0x0D, 0x01, 0x80, 0x02,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
const uint8_t kGoodDisplayLutWk[42] = {
    0xAA, 0x06, 0x0C, 0x17, 0x02, 0x01, 0x15, 0x02, 0x1C, 0x02, 0x0D, 0x01, 0x40, 0x02,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
const uint8_t kGoodDisplayLutKk[42] = {
    0xAA, 0x06, 0x0C, 0x17, 0x02, 0x01, 0x15, 0x02, 0x1C, 0x02, 0x0D, 0x01, 0x40, 0x02,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

const uint8_t* GlyphFor(char c) {
    if (c >= '0' && c <= '9') {
        return kDigits[c - '0'];
    }
    if (c == ':') {
        return kGlyphColon;
    }
    if (c == '-') {
        return kGlyphDash;
    }
    switch (c) {
        case 'D':
            return kGlyphD;
        case 'E':
            return kGlyphE;
        case 'V':
            return kGlyphV;
        case 'P':
            return kGlyphP;
        case 'R':
            return kGlyphR;
        case 'O':
            return kGlyphO;
        default:
            return nullptr;
    }
}

}  // namespace

Epaper75Display::Epaper75Display(const Pins& pins) : pins_(pins) {
    // width_/height_ belong to Display, so they are assigned here rather than in
    // the member initializer list.
    width_ = kWidth;
    height_ = kHeight;
}

Epaper75Display::~Epaper75Display() {
    if (refresh_task_ != nullptr) {
        vTaskDelete(refresh_task_);
        refresh_task_ = nullptr;
    }
    if (refresh_sem_ != nullptr) {
        vSemaphoreDelete(refresh_sem_);
        refresh_sem_ = nullptr;
    }
    if (spi_ != nullptr) {
        spi_bus_remove_device(spi_);
        spi_ = nullptr;
    }
    heap_caps_free(page_);
    heap_caps_free(frame_);
    heap_caps_free(tx_frame_);
    page_ = frame_ = tx_frame_ = nullptr;
}

void Epaper75Display::Initialize() {
    if (initialized_) {
        return;
    }

    InitGpio();
    InitSpi();

    // Every buffer lives in PSRAM when it is available: 144 KB total.
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    page_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, caps));
    frame_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, caps));
    tx_frame_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, caps));
    if (page_ == nullptr || frame_ == nullptr || tx_frame_ == nullptr) {
        ESP_LOGW(TAG, "PSRAM allocation failed, falling back to internal RAM");
        if (page_ == nullptr) {
            page_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_8BIT));
        }
        if (frame_ == nullptr) {
            frame_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_8BIT));
        }
        if (tx_frame_ == nullptr) {
            tx_frame_ = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_8BIT));
        }
    }
    if (page_ == nullptr || frame_ == nullptr || tx_frame_ == nullptr) {
        ESP_LOGE(TAG, "Not enough memory for the e-paper framebuffers");
        return;
    }

    PanelInit();

    // Start from a clean white page; page_ must not stay uninitialized, because
    // the status strip recomposes from it before the first backend page arrives.
    memset(page_, 0xFF, kFrameBytes);
    FillFrame(0xFF);
    PushFrame(frame_);
    memcpy(tx_frame_, frame_, kFrameBytes);
    page_dirty_ = false;
    have_displayed_frame_ = true;

    refresh_sem_ = xSemaphoreCreateBinary();
    if (refresh_sem_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create the refresh semaphore");
        return;
    }
    if (xTaskCreate(RefreshTaskEntry, "epd75_refresh", 4096, this, 3, &refresh_task_) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the refresh task");
        return;
    }

    initialized_ = true;
    ESP_LOGI(TAG, "E-paper ready: %dx%d, %d bytes per frame", kWidth, kHeight, kFrameBytes);
}

void Epaper75Display::InitGpio() {
    gpio_config_t out_config = {};
    out_config.intr_type = GPIO_INTR_DISABLE;
    out_config.mode = GPIO_MODE_OUTPUT;
    out_config.pin_bit_mask = (1ULL << pins_.cs) | (1ULL << pins_.dc) | (1ULL << pins_.rst);
    out_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    out_config.pull_up_en = GPIO_PULLUP_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&out_config));

    gpio_config_t in_config = {};
    in_config.intr_type = GPIO_INTR_DISABLE;
    in_config.mode = GPIO_MODE_INPUT;
    in_config.pin_bit_mask = (1ULL << pins_.busy);
    in_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    in_config.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&in_config));

    gpio_set_level(pins_.cs, 1);
    gpio_set_level(pins_.dc, 0);
    gpio_set_level(pins_.rst, 1);
}

void Epaper75Display::InitSpi() {
    spi_bus_config_t bus_config = {};
    bus_config.mosi_io_num = pins_.mosi;
    bus_config.miso_io_num = -1;
    bus_config.sclk_io_num = pins_.sck;
    bus_config.quadwp_io_num = -1;
    bus_config.quadhd_io_num = -1;
    bus_config.max_transfer_sz = sizeof(scratch_);
    ESP_ERROR_CHECK(spi_bus_initialize(pins_.host, &bus_config, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t device_config = {};
    device_config.spics_io_num = -1;  // chip select is driven by hand
    device_config.clock_speed_hz = kSpiClockHz;
    device_config.mode = 0;
    device_config.queue_size = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(pins_.host, &device_config, &spi_));
}

void Epaper75Display::HardReset() {
    gpio_set_level(pins_.rst, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(pins_.rst, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(pins_.rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "reset released, BUSY=%d", gpio_get_level(pins_.busy));
}

void Epaper75Display::PanelInit() {
    HardReset();

    SendCommand(kCmdPowerSetting);  // VGH 20V, VGL -20V, VDH 15V, VDL -15V
    SendData(0x07);
    SendData(0x07);
    SendData(0x3F);
    SendData(0x3F);

    SendCommand(kCmdBoosterSoftStart);
    SendData(0x17);
    SendData(0x17);
    SendData(0x28);
    SendData(0x17);

    SendCommand(kCmdPowerOn);
    vTaskDelay(pdMS_TO_TICKS(100));
    WaitBusy("power on");

    SendCommand(kCmdPanelSetting);
    SendData(0x1F);

    SendCommand(kCmdResolution);  // 800 x 480
    SendData(0x03);
    SendData(0x20);
    SendData(0x01);
    SendData(0xE0);

    SendCommand(kCmdDualSpi);
    SendData(0x00);

    SendCommand(kCmdVcomAndDataInterval);
    SendData(0x10);
    SendData(0x07);

    SendCommand(kCmdTconSetting);
    SendData(0x22);
}

void Epaper75Display::InitGoodDisplayPanel() {
    // This is the known-good Seeed_GFX UC8179 fast-initialization sequence for
    // the Good Display 7.5" panel. Keep every command/value in the same order.
    SendCommand(kCmdPowerSetting);
    SendData(0x07);
    SendData(0x17);
    SendData(0x3F);
    SendData(0x3F);
    SendData(0x09);

    SendCommand(0x30);
    SendData(0x06);
    SendCommand(0x82);
    SendData(0x16);

    SendCommand(kCmdBoosterSoftStart);
    SendData(0x17);
    SendData(0x17);
    SendData(0x28);
    SendData(0x17);

    SendCommand(kCmdPowerOn);
    vTaskDelay(pdMS_TO_TICKS(100));
    WaitBusy("good-display power on");

    SendCommand(kCmdPanelSetting);
    SendData(0x3F);

    SendCommand(kCmdResolution);
    SendData(0x03);
    SendData(0x20);
    SendData(0x01);
    SendData(0xE0);

    SendCommand(kCmdVcomAndDataInterval);
    SendData(0x10);
    SendData(0x07);

    LoadGoodDisplayLut();
    ESP_LOGI(TAG, "Good Display LUT waveform loaded");
}

void Epaper75Display::InitPartialPanel() {
    // Seeed_GFX's UC8179 partial wake-up sequence. The controller retains the
    // slow full-refresh frame in RAM while this faster waveform handles updates.
    SendCommand(kCmdPanelSetting);
    SendData(0x1F);
    SendCommand(kCmdPowerOn);
    vTaskDelay(pdMS_TO_TICKS(100));
    WaitBusy("partial power on");
    SendCommand(0xE0);
    SendData(0x02);
    SendCommand(0xE5);
    SendData(0x6E);
}

void Epaper75Display::LoadGoodDisplayLut() {
    const struct {
        uint8_t command;
        const uint8_t* data;
    } tables[] = {
        {kCmdLutVcom, kGoodDisplayLutVcom}, {kCmdLutWw, kGoodDisplayLutWw},
        {kCmdLutKw, kGoodDisplayLutKw},     {kCmdLutWk, kGoodDisplayLutWk},
        {kCmdLutKk, kGoodDisplayLutKk},
    };
    for (const auto& table : tables) {
        SendCommand(table.command);
        for (size_t i = 0; i < 42; ++i) {
            SendData(table.data[i]);
        }
    }
}

void Epaper75Display::SendCommand(uint8_t command) {
    gpio_set_level(pins_.dc, 0);
    gpio_set_level(pins_.cs, 0);
    spi_transaction_t transaction = {};
    transaction.length = 8;
    transaction.tx_buffer = &command;
    ESP_ERROR_CHECK(spi_device_polling_transmit(spi_, &transaction));
    gpio_set_level(pins_.cs, 1);
}

void Epaper75Display::SendData(uint8_t data) {
    gpio_set_level(pins_.dc, 1);
    gpio_set_level(pins_.cs, 0);
    spi_transaction_t transaction = {};
    transaction.length = 8;
    transaction.tx_buffer = &data;
    ESP_ERROR_CHECK(spi_device_polling_transmit(spi_, &transaction));
    gpio_set_level(pins_.cs, 1);
}

void Epaper75Display::SendBytes(const uint8_t* data, size_t size) {
    gpio_set_level(pins_.dc, 1);
    gpio_set_level(pins_.cs, 0);

    size_t offset = 0;
    while (offset < size) {
        size_t chunk = size - offset;
        if (chunk > sizeof(scratch_)) {
            chunk = sizeof(scratch_);
        }
        // page_/frame_/tx_frame_ live in PSRAM. The SPI DMA engine requires an
        // internal-SRAM source, so stage every burst through scratch_.
        memcpy(scratch_, data + offset, chunk);
        spi_transaction_t transaction = {};
        transaction.length = 8 * chunk;
        transaction.tx_buffer = scratch_;
        ESP_ERROR_CHECK(spi_device_polling_transmit(spi_, &transaction));
        offset += chunk;
    }

    gpio_set_level(pins_.cs, 1);
}

void Epaper75Display::WaitBusy(const char* stage) {
    const int busy_level = pins_.busy_active_low ? 0 : 1;
    int waited_ms = 0;
    while (gpio_get_level(pins_.busy) == busy_level) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited_ms += 10;
        if (waited_ms >= kBusyTimeoutMs) {
            ESP_LOGW(TAG, "%s: BUSY stayed asserted for %d ms, continuing anyway", stage,
                     waited_ms);
            return;
        }
    }
    ESP_LOGI(TAG, "%s: BUSY released after %d ms", stage, waited_ms);
}

void Epaper75Display::PushFrame(const uint8_t* frame) {
    int black_pixels = 0;
    for (int i = 0; i < kFrameBytes; ++i) {
        black_pixels += 8 - __builtin_popcount(static_cast<unsigned>(frame[i]));
    }
    ESP_LOGI(TAG, "full refresh frame: %d black pixels (%.2f%%)", black_pixels,
             100.0f * black_pixels / (kWidth * kHeight));

    // Seeed_GFX's EPaper::update() wakes a sleeping UC8179 with a reset plus
    // fast initialization before every frame. This is required by the Good
    // Display variant even though it uses the same controller family.
    if (pins_.use_good_display_lut) {
        HardReset();
        InitGoodDisplayPanel();
    }

    // Seeed_GFX's UC8179 path programs the physical 800x480 window before
    // every update, even though the controller defaults to the full panel.
    SendCommand(kCmdVcomAndDataInterval);
    SendData(0xA9);
    SendData(0x07);
    SendCommand(kCmdPartialIn);
    SendCommand(kCmdPartialWindow);
    SendData(0x00);
    SendData(0x00);
    SendData(0x03);
    SendData(0x1E);
    SendData(0x00);
    SendData(0x00);
    SendData(0x01);
    SendData(0xDE);
    SendData(0x01);

    // Match the waveform used by the known-good Good Display/Seeed_GFX driver:
    // both RAM windows receive the same 0=black, 1=white frame.
    SendCommand(kCmdDataStartTransmission1);
    SendBytes(frame, kFrameBytes);

    SendCommand(kCmdDataStartTransmission2);
    SendBytes(frame, kFrameBytes);

    SendCommand(kCmdDisplayRefresh);
    vTaskDelay(pdMS_TO_TICKS(100));
    WaitBusy("refresh");
    ESP_LOGI(TAG, "full refresh complete");
}

void Epaper75Display::FillFrame(uint8_t value) { memset(frame_, value, kFrameBytes); }

bool Epaper75Display::ShowPage(const uint8_t* frame) { return ShowPage(frame, false); }

bool Epaper75Display::ShowPage(const uint8_t* frame, bool allow_partial) {
    if (!initialized_ || frame == nullptr) {
        ESP_LOGE(TAG, "ShowPage called before initialize or with a null frame");
        return false;
    }

    {
        std::lock_guard<std::timed_mutex> guard(mutex_);
        memcpy(page_, frame, kFrameBytes);
        ComposeLocked();
        dirty_ = true;
        page_dirty_ =
            !allow_partial || !partial_refresh_enabled_ || !have_displayed_frame_ || page_dirty_;
    }
    RequestRefresh();
    return true;
}

void Epaper75Display::SetBatteryLevel(int percent) {
    if (percent < 0) {
        percent = -1;
    } else if (percent > 100) {
        percent = 100;
    }
    if (battery_percent_ == percent) {
        return;
    }
    {
        std::lock_guard<std::timed_mutex> guard(mutex_);
        battery_percent_ = percent;
        if (initialized_) {
            ComposeLocked();
            dirty_ = true;
        }
    }
    RequestRefresh();
}

void Epaper75Display::SetTimer(int64_t remaining_seconds, bool running) {
    if (remaining_seconds < 0) {
        remaining_seconds = -1;
    }
    if (timer_seconds_ == remaining_seconds && timer_running_ == running) {
        return;
    }
    {
        std::lock_guard<std::timed_mutex> guard(mutex_);
        timer_seconds_ = remaining_seconds;
        timer_running_ = running;
        if (initialized_) {
            ComposeLocked();
            dirty_ = true;
        }
    }
    RequestRefresh();
}

void Epaper75Display::SetEnvironmentLabel(const char* label) {
    std::string next;
    if (label != nullptr && (strcmp(label, "DEV") == 0 || strcmp(label, "PROD") == 0)) {
        next = label;
    }
    {
        std::lock_guard<std::timed_mutex> guard(mutex_);
        if (environment_label_ == next) {
            return;
        }
        environment_label_ = std::move(next);
        if (initialized_) {
            ComposeLocked();
            dirty_ = true;
        }
    }
    RequestRefresh();
}

void Epaper75Display::ComposeLocked() {
    if (page_ != nullptr) {
        memcpy(frame_, page_, kFrameBytes);
    } else {
        memset(frame_, 0xFF, kFrameBytes);
    }
    DrawStatusLocked();
}

void Epaper75Display::DrawStatusLocked() {
    // The backend must keep this strip blank: x 620..792, y 440..476.
    constexpr int kStripY = 444;
    int timer_x = 620;
    int timer_scale = 3;
    int indicator_height = 18;
    if (!environment_label_.empty()) {
        DrawTextLocked(620, kStripY, environment_label_.c_str(), 2);
        timer_x = 620 + static_cast<int>(environment_label_.size()) * 12 + 2;
        timer_scale = 2;
        indicator_height = 14;
    }

    if (timer_seconds_ >= 0) {
        int64_t remaining = timer_seconds_;
        int minutes = static_cast<int>(remaining / 60);
        int seconds = static_cast<int>(remaining % 60);
        if (minutes > 99) {
            minutes = 99;
        }
        // 20 bytes: the compiler cannot prove `minutes` is non-negative here, so
        // it must assume an 11-character int.
        char text[20];
        snprintf(text, sizeof(text), "%02d:%02d", minutes, seconds);

        int x = timer_x;
        if (timer_running_) {
            for (int dx = 0; dx < 10; dx++) {
                for (int dy = 0; dy < indicator_height; dy++) {
                    SetPixelLocked(x + dx, kStripY + dy, true);
                }
            }
        }
        DrawTextLocked(x + 14, kStripY, text, timer_scale);
    }

    if (battery_percent_ >= 0) {
        DrawBatteryLocked(742, kStripY, battery_percent_);
    }
}

void Epaper75Display::DrawTextLocked(int x, int y, const char* text, int scale) {
    int cursor = x;
    for (const char* p = text; *p != '\0'; p++) {
        const uint8_t* glyph = GlyphFor(*p);
        if (glyph != nullptr) {
            for (int column = 0; column < 5; column++) {
                for (int row = 0; row < 7; row++) {
                    if ((glyph[column] >> row) & 0x01) {
                        for (int dy = 0; dy < scale; dy++) {
                            for (int dx = 0; dx < scale; dx++) {
                                SetPixelLocked(cursor + column * scale + dx, y + row * scale + dy,
                                               true);
                            }
                        }
                    }
                }
            }
        }
        cursor += 6 * scale;
    }
}

void Epaper75Display::DrawBatteryLocked(int x, int y, int percent) {
    constexpr int kWidth = 48;
    constexpr int kHeight = 20;

    // Outline plus the small positive terminal.
    for (int dx = 0; dx < kWidth; dx++) {
        SetPixelLocked(x + dx, y, true);
        SetPixelLocked(x + dx, y + kHeight - 1, true);
    }
    for (int dy = 0; dy < kHeight; dy++) {
        SetPixelLocked(x, y + dy, true);
        SetPixelLocked(x + kWidth - 1, y + dy, true);
    }
    for (int dy = 2; dy < kHeight - 2; dy++) {
        SetPixelLocked(x + kWidth, y + dy, true);
        SetPixelLocked(x + kWidth + 1, y + dy, true);
    }

    // Fill is proportional to the charge, inside a 2px border.
    int inner_width = (kWidth - 6) * percent / 100;
    for (int dx = 2; dx < 2 + inner_width; dx++) {
        for (int dy = 2; dy < kHeight - 2; dy++) {
            SetPixelLocked(x + dx, y + dy, true);
        }
    }
}

void Epaper75Display::SetPixelLocked(int x, int y, bool black) {
    if (x < 0 || y < 0 || x >= kWidth || y >= kHeight) {
        return;
    }
    const int index = y * kStride + (x >> 3);
    const uint8_t mask = static_cast<uint8_t>(0x80 >> (x & 0x07));
    if (black) {
        frame_[index] &= static_cast<uint8_t>(~mask);
    } else {
        frame_[index] |= mask;
    }
}

void Epaper75Display::RequestRefresh() {
    if (refresh_sem_ != nullptr) {
        xSemaphoreGive(refresh_sem_);
    }
}

void Epaper75Display::RefreshTaskEntry(void* arg) {
    static_cast<Epaper75Display*>(arg)->RefreshTask();
}

void Epaper75Display::RefreshTask() {
    while (true) {
        if (xSemaphoreTake(refresh_sem_, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        // Collapse bursts of requests into one panel refresh.
        vTaskDelay(pdMS_TO_TICKS(kRefreshCoalesceMs));
        xSemaphoreTake(refresh_sem_, 0);

        bool should_push = false;
        bool full_refresh = true;
        int x1 = 0;
        int y1 = 0;
        int x2 = 0;
        int y2 = 0;
        {
            std::lock_guard<std::timed_mutex> guard(mutex_);
            if (dirty_ && tx_frame_ != nullptr) {
                dirty_ = false;

                full_refresh = page_dirty_ || !partial_refresh_enabled_ || !have_displayed_frame_ ||
                               partials_since_full_ >= kMaxPartialsBeforeFull;
                page_dirty_ = false;

                if (!full_refresh && !FindDirtyRect(frame_, tx_frame_, &x1, &y1, &x2, &y2)) {
                    continue;
                }

                memcpy(tx_frame_, frame_, kFrameBytes);
                if (full_refresh) {
                    partials_since_full_ = 0;
                } else {
                    partials_since_full_++;
                }
                should_push = true;
            }
        }
        if (!should_push) {
            continue;
        }
        if (full_refresh) {
            PushFrame(tx_frame_);
        } else {
            PushPartialRegion(tx_frame_, x1, y1, x2, y2);
        }
    }
}

void Epaper75Display::SetPartialRefreshEnabled(bool enabled) {
    {
        std::lock_guard<std::timed_mutex> guard(mutex_);
        partial_refresh_enabled_ = enabled;
        partials_since_full_ = 0;
    }
    ESP_LOGI(TAG, "partial refresh %s", enabled ? "enabled" : "disabled");
}

bool Epaper75Display::FindDirtyRect(const uint8_t* current, const uint8_t* previous, int* x1,
                                    int* y1, int* x2, int* y2) const {
    int min_byte = kStride;
    int max_byte = -1;
    int min_row = kHeight;
    int max_row = -1;

    for (int y = 0; y < kHeight; ++y) {
        const int row = y * kStride;
        for (int byte = 0; byte < kStride; ++byte) {
            if (current[row + byte] == previous[row + byte]) {
                continue;
            }
            min_byte = std::min(min_byte, byte);
            max_byte = std::max(max_byte, byte);
            min_row = std::min(min_row, y);
            max_row = std::max(max_row, y);
        }
    }

    if (max_row < 0) {
        return false;
    }
    *x1 = min_byte * 8;
    *y1 = min_row;
    *x2 = (max_byte + 1) * 8 - 1;
    *y2 = max_row;
    return true;
}

void Epaper75Display::SetPartialWindow(int x1, int y1, int x2, int y2) {
    SendCommand(kCmdVcomAndDataInterval);
    SendData(0xA9);
    SendData(0x07);

    SendCommand(kCmdPartialIn);  // 0x91: enter partial mode
    SendCommand(kCmdPartialWindow);
    SendData(static_cast<uint8_t>((x1 >> 8) & 0xFF));
    SendData(static_cast<uint8_t>(x1 & 0xFF));
    SendData(static_cast<uint8_t>(((x2 - 1) >> 8) & 0xFF));
    SendData(static_cast<uint8_t>((x2 - 1) & 0xFF));
    SendData(static_cast<uint8_t>((y1 >> 8) & 0xFF));
    SendData(static_cast<uint8_t>(y1 & 0xFF));
    SendData(static_cast<uint8_t>(((y2 - 1) >> 8) & 0xFF));
    SendData(static_cast<uint8_t>((y2 - 1) & 0xFF));
    SendData(0x01);
}

void Epaper75Display::PushPartialRegion(const uint8_t* frame, int x1, int y1, int x2, int y2) {
    x1 = std::max(0, x1) & ~7;
    y1 = std::max(0, y1);
    x2 = std::min(kWidth, x2 + 1);
    y2 = std::min(kHeight, y2 + 1);
    if (x2 <= x1 || y2 <= y1) {
        return;
    }

    HardReset();
    WaitBusy("partial reset");
    InitPartialPanel();
    SetPartialWindow(x1, y1, x2 - 1, y2 - 1);

    // The panel keeps the previous full frame in its old RAM window; 0x13 is
    // the new image. Frames use 1 = white, 0 = black, so no bit inversion.
    SendCommand(kCmdDataStartTransmission2);
    const int start_byte = x1 >> 3;
    const int row_bytes = (x2 - x1) >> 3;
    for (int y = y1; y < y2; ++y) {
        memcpy(scratch_, frame + y * kStride + start_byte, row_bytes);
        // scratch_ is internal SRAM, so bulk DMA here is safe and reuses the
        // same high-speed path as a full refresh.
        SendBytes(scratch_, row_bytes);
    }

    SendCommand(kCmdDisplayRefresh);
    vTaskDelay(pdMS_TO_TICKS(1));
    WaitBusy("partial");
    ESP_LOGI(TAG, "partial refresh complete: x=%d..%d y=%d..%d", x1, x2 - 1, y1, y2 - 1);
}

void Epaper75Display::SetStatus(const char* status) {
    ESP_LOGI(TAG, "status: %s", status != nullptr ? status : "");
}

void Epaper75Display::ShowNotification(const char* notification, int duration_ms) {
    ESP_LOGI(TAG, "notification: %s", notification != nullptr ? notification : "");
    (void)duration_ms;
}

bool Epaper75Display::SetEmotion(const char* emotion) {
    ESP_LOGI(TAG, "emotion: %s", emotion != nullptr ? emotion : "");
    return false;
}

void Epaper75Display::SetChatMessage(const char* role, const char* content) {
    ESP_LOGI(TAG, "chat [%s]: %s", role != nullptr ? role : "", content != nullptr ? content : "");
}

void Epaper75Display::ClearChatMessages() {}

bool Epaper75Display::Lock(int timeout_ms) {
    if (timeout_ms <= 0) {
        return mutex_.try_lock();
    }
    return mutex_.try_lock_for(std::chrono::milliseconds(timeout_ms));
}

void Epaper75Display::Unlock() { mutex_.unlock(); }
