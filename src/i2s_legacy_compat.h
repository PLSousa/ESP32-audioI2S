/*
 * i2s_legacy_compat.h
 *
 * Patch 10 — compatibility layer: ESP-IDF >= 6 (ESP32 Arduino core >= 4.0.0)
 * removed the legacy I2S driver (<driver/i2s.h>). This file re-implements the
 * subset of the legacy API used by Audio_nopsram.cpp on top of the new
 * <driver/i2s_std.h> driver (and <driver/dac_continuous.h> for the ESP32
 * internal DAC).
 *
 * With a core < 4.0.0 (ESP-IDF 4.x / 5.x), <driver/i2s.h> is simply included.
 */
#pragma once

#include <esp_idf_version.h>

#if ESP_IDF_VERSION_MAJOR < 6

#include <driver/i2s.h>

#else

#include <stdint.h>
#include <stddef.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <driver/i2s_std.h>
#include <soc/io_mux_reg.h>  // PIN_FUNC_SELECT, PIN_CTRL... (previously pulled in by driver/i2s.h)

#ifdef __cplusplus
extern "C" {
#endif

typedef int i2s_port_t;

#ifndef I2S_PIN_NO_CHANGE
#define I2S_PIN_NO_CHANGE (-1)
#endif

typedef enum {
    I2S_MODE_MASTER       = (0x1 << 0),
    I2S_MODE_SLAVE        = (0x1 << 1),
    I2S_MODE_TX           = (0x1 << 2),
    I2S_MODE_RX           = (0x1 << 3),
    I2S_MODE_DAC_BUILT_IN = (0x1 << 4),
    I2S_MODE_ADC_BUILT_IN = (0x1 << 5),
    I2S_MODE_PDM          = (0x1 << 6),
} i2s_mode_t;

typedef enum {
    I2S_BITS_PER_SAMPLE_8BIT  = 8,
    I2S_BITS_PER_SAMPLE_16BIT = 16,
    I2S_BITS_PER_SAMPLE_24BIT = 24,
    I2S_BITS_PER_SAMPLE_32BIT = 32,
} i2s_bits_per_sample_t;

typedef enum {
    I2S_CHANNEL_FMT_RIGHT_LEFT,
    I2S_CHANNEL_FMT_ALL_RIGHT,
    I2S_CHANNEL_FMT_ALL_LEFT,
    I2S_CHANNEL_FMT_ONLY_RIGHT,
    I2S_CHANNEL_FMT_ONLY_LEFT,
} i2s_channel_fmt_t;

typedef enum {
    I2S_COMM_FORMAT_STAND_I2S       = 0x01,
    I2S_COMM_FORMAT_STAND_MSB       = 0x01 | 0x02,
    I2S_COMM_FORMAT_STAND_PCM_SHORT = 0x04,
    I2S_COMM_FORMAT_STAND_PCM_LONG  = 0x0C,
    I2S_COMM_FORMAT_I2S             = 0x01,  // legacy names (deprecated)
    I2S_COMM_FORMAT_I2S_MSB         = 0x01,
    I2S_COMM_FORMAT_I2S_LSB         = 0x02,
} i2s_comm_format_t;

typedef enum {
    I2S_DAC_CHANNEL_DISABLE  = 0,
    I2S_DAC_CHANNEL_RIGHT_EN = 1,  // DAC channel 1 -> GPIO25
    I2S_DAC_CHANNEL_LEFT_EN  = 2,  // DAC channel 2 -> GPIO26
    I2S_DAC_CHANNEL_BOTH_EN  = 3,
    I2S_DAC_CHANNEL_MAX      = 4,
} i2s_dac_mode_t;

typedef struct {
    i2s_mode_t            mode;
    uint32_t              sample_rate;
    i2s_bits_per_sample_t bits_per_sample;
    i2s_channel_fmt_t     channel_format;
    i2s_comm_format_t     communication_format;
    int                   intr_alloc_flags;
    int                   dma_buf_count;
    int                   dma_buf_len;
    bool                  use_apll;
    bool                  tx_desc_auto_clear;
    int                   fixed_mclk;
} i2s_config_t;

typedef struct {
    int mck_io_num;
    int bck_io_num;
    int ws_io_num;
    int data_out_num;
    int data_in_num;
} i2s_pin_config_t;

esp_err_t i2s_driver_install(i2s_port_t i2s_num, const i2s_config_t *i2s_config, int queue_size, void *i2s_queue);
esp_err_t i2s_driver_uninstall(i2s_port_t i2s_num);
esp_err_t i2s_set_pin(i2s_port_t i2s_num, const i2s_pin_config_t *pin);
esp_err_t i2s_set_sample_rates(i2s_port_t i2s_num, uint32_t rate);
esp_err_t i2s_set_dac_mode(i2s_dac_mode_t dac_mode);
esp_err_t i2s_start(i2s_port_t i2s_num);
esp_err_t i2s_stop(i2s_port_t i2s_num);
esp_err_t i2s_zero_dma_buffer(i2s_port_t i2s_num);
esp_err_t i2s_write(i2s_port_t i2s_num, const void *src, size_t size, size_t *bytes_written, TickType_t ticks_to_wait);

#ifdef __cplusplus
}
#endif

#endif // ESP_IDF_VERSION_MAJOR >= 6
