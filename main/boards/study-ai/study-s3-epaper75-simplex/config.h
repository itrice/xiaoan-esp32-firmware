#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// ---------------------------------------------------------------------------
// Audio: INMP441 microphone + MAX98357A amplifier on two independent I2S buses.
//
// The microphone has been moved to the other side of the ESP32-S3 header. The
// amplifier keeps the original simplex pins.
//
//   INMP441  : WS=47 SCK=21 SD=1   (L/R tied to GND for the left channel)
//   MAX98357A: BCLK=15 LRC=16 DIN=7 (SD left unconnected = amplifier on)
//              BCLK/LRC/DIN are the ESP32's output side, so the mic and the
//              amplifier can share one bus; this board keeps the two-bus
//              simplex split because that is how the breadboard is wired.
//
// GPIO19/20 are the native USB D-/D+ pins and are reserved by the enabled
// USB Serial/JTAG console, so microphone DIN uses GPIO1 instead of GPIO20.
// ---------------------------------------------------------------------------
#define AUDIO_INPUT_SAMPLE_RATE 16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

#define AUDIO_I2S_MIC_GPIO_WS GPIO_NUM_47
#define AUDIO_I2S_MIC_GPIO_SCK GPIO_NUM_21
#define AUDIO_I2S_MIC_GPIO_DIN GPIO_NUM_1

#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_7
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_15
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_16

// ---------------------------------------------------------------------------
// Display: 7.5 inch 800x480 monochrome e-paper, UC8179, 8-wire FPC breakout
// (3V3, GND, SDI, SCK, CS, D/C, RES, BUSY — no MISO, the panel is write only).
//
// Pins match study-ai/study-s3-epaper75 except BUSY: that board can use GPIO7
// because its microphone and amplifier share one I2S bus, but here GPIO7 is the
// amplifier's data output. BUSY moved to GPIO14, which nothing else on this
// breadboard uses (GPIO26..37 belong to flash/PSRAM, GPIO19/20 are USB,
// GPIO43/44 are the console UART).
// ---------------------------------------------------------------------------
#define EPD_SPI_HOST SPI2_HOST
#define EPD_SPI_SCK_PIN GPIO_NUM_12
#define EPD_SPI_MOSI_PIN GPIO_NUM_11
#define EPD_SPI_CS_PIN GPIO_NUM_10
#define EPD_DC_PIN GPIO_NUM_9
#define EPD_RST_PIN GPIO_NUM_8
#define EPD_BUSY_PIN GPIO_NUM_14
// The 7.5 inch UC8179 drives BUSY low while refreshing. If this batch is the
// opposite way round the first refresh will time out after 20 s and log
// "BUSY stayed asserted"; set this to 0 then.
#define EPD_BUSY_ACTIVE_LOW 1
// Fast waveform only for consecutive Chinese/English vocabulary pages and
// small status-strip updates. Dashboard and math pages always force a full
// refresh; the display driver also schedules a full cleanup every 15 partials.
#define EPD_ENABLE_PARTIAL_REFRESH 1

// ---------------------------------------------------------------------------
// Buttons: only the on-board BOOT key is wired. Page turning and the pomodoro
// are driven by voice through the MCP tools. In a server-owned study session
// BOOT reports "下一个" instead of opening chat, same as the TFT variant.
// ---------------------------------------------------------------------------
#define BOOT_BUTTON_GPIO GPIO_NUM_0

#endif  // _BOARD_CONFIG_H_
