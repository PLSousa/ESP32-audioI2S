/*
 * i2s_legacy_compat.cpp
 *
 * Patch 10 — implementation of the legacy I2S API (driver/i2s.h, removed in
 * ESP-IDF 6) on top of the new i2s_std driver and, for the ESP32 internal DAC,
 * on top of dac_continuous. Compiled only with ESP-IDF >= 6
 * (ESP32 Arduino core >= 4.0.0). See i2s_legacy_compat.h.
 */
#include "i2s_legacy_compat.h"

#if ESP_IDF_VERSION_MAJOR >= 6

#include <string.h>
#include <esp_log.h>
#include <esp_intr_alloc.h>
#include "soc/soc_caps.h"
#if SOC_DAC_SUPPORTED
#include <driver/dac_continuous.h>
#endif

static const char *TAG = "i2s_compat";

#define COMPAT_I2S_PORTS   3
#define COMPAT_DAC_ACC     512   // bytes accumulated before sending to the DAC

typedef struct {
    bool              installed;
    bool              is_dac;
    i2s_config_t      cfg;
    i2s_pin_config_t  pins;
    i2s_chan_handle_t tx;
    bool              enabled;
#if SOC_DAC_SUPPORTED
    dac_continuous_handle_t dac;
    uint8_t           dac_buf[COMPAT_DAC_ACC];
    size_t            dac_fill;
#endif
} compat_port_t;

static compat_port_t  s_port[COMPAT_I2S_PORTS];
static i2s_dac_mode_t s_dac_mode = I2S_DAC_CHANNEL_BOTH_EN;
static bool           s_pins_init = false;

static compat_port_t *get_port(i2s_port_t n) {
    if(!s_pins_init) {
        for(int i = 0; i < COMPAT_I2S_PORTS; i++) {
            s_port[i].pins.mck_io_num   = I2S_PIN_NO_CHANGE;
            s_port[i].pins.bck_io_num   = I2S_PIN_NO_CHANGE;
            s_port[i].pins.ws_io_num    = I2S_PIN_NO_CHANGE;
            s_port[i].pins.data_out_num = I2S_PIN_NO_CHANGE;
            s_port[i].pins.data_in_num  = I2S_PIN_NO_CHANGE;
        }
        s_pins_init = true;
    }
    if(n < 0 || n >= COMPAT_I2S_PORTS) return NULL;
    return &s_port[n];
}

static gpio_num_t to_gpio(int pin) {
    return (pin < 0) ? I2S_GPIO_UNUSED : (gpio_num_t)pin;
}

static i2s_data_bit_width_t to_width(i2s_bits_per_sample_t b) {
    switch(b) {
        case I2S_BITS_PER_SAMPLE_8BIT:  return I2S_DATA_BIT_WIDTH_8BIT;
        case I2S_BITS_PER_SAMPLE_24BIT: return I2S_DATA_BIT_WIDTH_24BIT;
        case I2S_BITS_PER_SAMPLE_32BIT: return I2S_DATA_BIT_WIDTH_32BIT;
        default:                        return I2S_DATA_BIT_WIDTH_16BIT;
    }
}

static int intr_priority_from_flags(int flags) {
    for(int lvl = 1; lvl <= 7; lvl++) {
        if(flags & (1 << lvl)) return lvl;  // ESP_INTR_FLAG_LEVELn == (1 << n)
    }
    return 0;
}

static void build_std_config(const compat_port_t *p, i2s_std_config_t *std) {
    memset(std, 0, sizeof(*std));

    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(p->cfg.sample_rate);
#if SOC_I2S_SUPPORTS_APLL
    if(p->cfg.use_apll) clk.clk_src = I2S_CLK_SRC_APLL;
#endif
    std->clk_cfg = clk;

    i2s_data_bit_width_t w = to_width(p->cfg.bits_per_sample);
    if(p->cfg.communication_format == I2S_COMM_FORMAT_STAND_MSB) {
        i2s_std_slot_config_t s = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(w, I2S_SLOT_MODE_STEREO);
        std->slot_cfg = s;
    }
    else if(p->cfg.communication_format == I2S_COMM_FORMAT_STAND_PCM_SHORT ||
            p->cfg.communication_format == I2S_COMM_FORMAT_STAND_PCM_LONG) {
        i2s_std_slot_config_t s = I2S_STD_PCM_SLOT_DEFAULT_CONFIG(w, I2S_SLOT_MODE_STEREO);
        std->slot_cfg = s;
    }
    else {
        i2s_std_slot_config_t s = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(w, I2S_SLOT_MODE_STEREO);
        std->slot_cfg = s;
    }

    std->gpio_cfg.mclk = to_gpio(p->pins.mck_io_num);
    std->gpio_cfg.bclk = to_gpio(p->pins.bck_io_num);
    std->gpio_cfg.ws   = to_gpio(p->pins.ws_io_num);
    std->gpio_cfg.dout = to_gpio(p->pins.data_out_num);
    std->gpio_cfg.din  = to_gpio(p->pins.data_in_num);
}

static void chan_disable(compat_port_t *p) {
    if(p->tx && p->enabled) { i2s_channel_disable(p->tx); p->enabled = false; }
}

static esp_err_t chan_enable(compat_port_t *p) {
    if(!p->tx) return ESP_ERR_INVALID_STATE;
    if(p->enabled) return ESP_OK;
    esp_err_t err = i2s_channel_enable(p->tx);
    if(err == ESP_OK) p->enabled = true;
    return err;
}

/* ---------------------------------------------------------------- internal DAC */
#if SOC_DAC_SUPPORTED
static void dac_destroy(compat_port_t *p) {
    if(p->dac) {
        dac_continuous_disable(p->dac);
        dac_continuous_del_channels(p->dac);
        p->dac = NULL;
    }
    p->dac_fill = 0;
}

static esp_err_t dac_create(compat_port_t *p) {
    dac_destroy(p);
    if(s_dac_mode == I2S_DAC_CHANNEL_DISABLE) return ESP_OK;

    bool both = (s_dac_mode == I2S_DAC_CHANNEL_BOTH_EN);
    dac_continuous_config_t c;
    memset(&c, 0, sizeof(c));
    // legacy mapping: right channel -> DAC1 (GPIO25) = DAC_CHAN_0, left channel -> DAC2 (GPIO26) = DAC_CHAN_1
    c.chan_mask = both ? DAC_CHANNEL_MASK_ALL
                       : (s_dac_mode == I2S_DAC_CHANNEL_RIGHT_EN ? DAC_CHANNEL_MASK_CH0 : DAC_CHANNEL_MASK_CH1);
    c.desc_num  = (p->cfg.dma_buf_count >= 2) ? p->cfg.dma_buf_count : 8;
    c.buf_size  = 1024;
    c.freq_hz   = (p->cfg.sample_rate ? p->cfg.sample_rate : 16000) * (both ? 2 : 1);
    c.offset    = 0;
    c.clk_src   = DAC_DIGI_CLK_SRC_APLL;  // allows sample rates < 19.6 kHz
    c.chan_mode = both ? DAC_CHANNEL_MODE_ALTER : DAC_CHANNEL_MODE_SIMUL;

    esp_err_t err = dac_continuous_new_channels(&c, &p->dac);
    if(err != ESP_OK) { ESP_LOGE(TAG, "dac_continuous_new_channels: %s", esp_err_to_name(err)); p->dac = NULL; return err; }
    err = dac_continuous_enable(p->dac);
    if(err != ESP_OK) ESP_LOGE(TAG, "dac_continuous_enable: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t dac_flush(compat_port_t *p, int timeout_ms) {
    if(!p->dac || !p->dac_fill) { p->dac_fill = 0; return ESP_OK; }
    esp_err_t err = dac_continuous_write(p->dac, p->dac_buf, p->dac_fill, NULL, timeout_ms);
    p->dac_fill = 0;
    return err;
}

static esp_err_t dac_write(compat_port_t *p, const void *src, size_t size, size_t *bytes_written, int timeout_ms) {
    if(bytes_written) *bytes_written = 0;
    if(!p->dac) return (s_dac_mode == I2S_DAC_CHANNEL_DISABLE) ? ESP_OK : ESP_ERR_INVALID_STATE;
    const uint8_t *in = (const uint8_t *)src;
    size_t frames = size / 4;  // 16-bit stereo frames: bits 31..16 = left, 15..0 = right
    for(size_t i = 0; i < frames; i++) {
        uint32_t s32;
        memcpy(&s32, in + i * 4, 4);
        uint8_t right = (uint8_t)(s32 >> 8);
        uint8_t left  = (uint8_t)(s32 >> 24);
        if(s_dac_mode == I2S_DAC_CHANNEL_BOTH_EN) {
            p->dac_buf[p->dac_fill++] = right;  // DAC_CHAN_0 (GPIO25)
            p->dac_buf[p->dac_fill++] = left;   // DAC_CHAN_1 (GPIO26)
        }
        else {
            p->dac_buf[p->dac_fill++] = (s_dac_mode == I2S_DAC_CHANNEL_RIGHT_EN) ? right : left;
        }
        if(p->dac_fill >= COMPAT_DAC_ACC - 1) {
            esp_err_t err = dac_flush(p, timeout_ms);
            if(err != ESP_OK) return err;
        }
    }
    if(bytes_written) *bytes_written = frames * 4;
    return ESP_OK;
}
#endif // SOC_DAC_SUPPORTED

/* ---------------------------------------------------------------- legacy API */
esp_err_t i2s_driver_uninstall(i2s_port_t i2s_num) {
    compat_port_t *p = get_port(i2s_num);
    if(!p) return ESP_ERR_INVALID_ARG;
    if(!p->installed) return ESP_ERR_INVALID_STATE;
#if SOC_DAC_SUPPORTED
    if(p->is_dac) dac_destroy(p);
#endif
    if(p->tx) {
        chan_disable(p);
        i2s_del_channel(p->tx);
        p->tx = NULL;
    }
    p->installed = false;
    p->is_dac = false;
    return ESP_OK;
}

esp_err_t i2s_driver_install(i2s_port_t i2s_num, const i2s_config_t *i2s_config, int queue_size, void *i2s_queue) {
    (void)queue_size; (void)i2s_queue;
    compat_port_t *p = get_port(i2s_num);
    if(!p || !i2s_config) return ESP_ERR_INVALID_ARG;
    if(p->installed) i2s_driver_uninstall(i2s_num);

    p->cfg = *i2s_config;
    if(!p->cfg.sample_rate) p->cfg.sample_rate = 16000;

    if(p->cfg.mode & I2S_MODE_DAC_BUILT_IN) {
#if SOC_DAC_SUPPORTED
        p->is_dac = true;
        p->installed = true;
        return dac_create(p);
#else
        ESP_LOGE(TAG, "internal DAC not available on this chip");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(i2s_num, (p->cfg.mode & I2S_MODE_SLAVE) ? I2S_ROLE_SLAVE : I2S_ROLE_MASTER);
    if(p->cfg.dma_buf_count >= 2) cc.dma_desc_num  = p->cfg.dma_buf_count;
    if(p->cfg.dma_buf_len   >  0) cc.dma_frame_num = p->cfg.dma_buf_len;
    cc.auto_clear    = p->cfg.tx_desc_auto_clear;
    cc.intr_priority = intr_priority_from_flags(p->cfg.intr_alloc_flags);

    esp_err_t err = i2s_new_channel(&cc, &p->tx, NULL);
    if(err != ESP_OK) { ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err)); p->tx = NULL; return err; }

    i2s_std_config_t std;
    build_std_config(p, &std);
    err = i2s_channel_init_std_mode(p->tx, &std);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        i2s_del_channel(p->tx); p->tx = NULL;
        return err;
    }
    p->installed = true;
    return chan_enable(p);  // the legacy driver started automatically
}

esp_err_t i2s_set_pin(i2s_port_t i2s_num, const i2s_pin_config_t *pin) {
    compat_port_t *p = get_port(i2s_num);
    if(!p || !pin) return ESP_ERR_INVALID_ARG;
    p->pins = *pin;  // remembered: re-applied after a driver re-install
    if(!p->tx) return p->is_dac ? ESP_OK : ESP_ERR_INVALID_STATE;
    i2s_std_config_t std;
    build_std_config(p, &std);
    bool was = p->enabled;
    chan_disable(p);
    esp_err_t err = i2s_channel_reconfig_std_gpio(p->tx, &std.gpio_cfg);
    if(err != ESP_OK) ESP_LOGE(TAG, "i2s_channel_reconfig_std_gpio: %s", esp_err_to_name(err));
    if(was) chan_enable(p);
    return err;
}

esp_err_t i2s_set_sample_rates(i2s_port_t i2s_num, uint32_t rate) {
    compat_port_t *p = get_port(i2s_num);
    if(!p || !rate) return ESP_ERR_INVALID_ARG;
    if(!p->installed) return ESP_ERR_INVALID_STATE;
    if(p->cfg.sample_rate == rate && (p->tx
#if SOC_DAC_SUPPORTED
        || p->dac
#endif
        )) return ESP_OK;
    p->cfg.sample_rate = rate;
#if SOC_DAC_SUPPORTED
    if(p->is_dac) return dac_create(p);
#endif
    if(!p->tx) return ESP_ERR_INVALID_STATE;
    i2s_std_config_t std;
    build_std_config(p, &std);
    bool was = p->enabled;
    chan_disable(p);
    esp_err_t err = i2s_channel_reconfig_std_clock(p->tx, &std.clk_cfg);
    if(err != ESP_OK) ESP_LOGE(TAG, "i2s_channel_reconfig_std_clock(%u): %s", (unsigned)rate, esp_err_to_name(err));
    if(was) chan_enable(p);
    return err;
}

esp_err_t i2s_set_dac_mode(i2s_dac_mode_t dac_mode) {
    s_dac_mode = dac_mode;
#if SOC_DAC_SUPPORTED
    compat_port_t *p = get_port(0);  // the internal DAC is wired to I2S0
    if(p && p->installed && p->is_dac) return dac_create(p);
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t i2s_start(i2s_port_t i2s_num) {
    compat_port_t *p = get_port(i2s_num);
    if(!p) return ESP_ERR_INVALID_ARG;
    if(p->is_dac) return ESP_OK;
    return chan_enable(p);
}

esp_err_t i2s_stop(i2s_port_t i2s_num) {
    compat_port_t *p = get_port(i2s_num);
    if(!p) return ESP_ERR_INVALID_ARG;
    if(p->is_dac) return ESP_OK;
    if(!p->tx) return ESP_ERR_INVALID_STATE;
    chan_disable(p);
    return ESP_OK;
}

esp_err_t i2s_zero_dma_buffer(i2s_port_t i2s_num) {
    compat_port_t *p = get_port(i2s_num);
    if(!p) return ESP_ERR_INVALID_ARG;
#if SOC_DAC_SUPPORTED
    if(p->is_dac) { p->dac_fill = 0; return ESP_OK; }
#endif
    if(!p->tx) return ESP_ERR_INVALID_STATE;

    // The new driver has no equivalent: stop the channel, fill the DMA
    // buffers with zeros (preload), then restart it.
    bool was = p->enabled;
    chan_disable(p);
    static const uint8_t zeros[256] = {0};
    size_t loaded = 0;
    int guard = 1024;
    do {
        loaded = 0;
        if(i2s_channel_preload_data(p->tx, zeros, sizeof(zeros), &loaded) != ESP_OK) break;
    } while(loaded == sizeof(zeros) && --guard);
    if(was) return chan_enable(p);
    return ESP_OK;
}

esp_err_t i2s_write(i2s_port_t i2s_num, const void *src, size_t size, size_t *bytes_written, TickType_t ticks_to_wait) {
    compat_port_t *p = get_port(i2s_num);
    if(bytes_written) *bytes_written = 0;
    if(!p || !src) return ESP_ERR_INVALID_ARG;
    uint32_t timeout_ms = (ticks_to_wait == portMAX_DELAY) ? portMAX_DELAY : pdTICKS_TO_MS(ticks_to_wait);
#if SOC_DAC_SUPPORTED
    if(p->is_dac) return dac_write(p, src, size, bytes_written, (ticks_to_wait == portMAX_DELAY) ? -1 : (int)timeout_ms);
#endif
    if(!p->tx) return ESP_ERR_INVALID_STATE;
    return i2s_channel_write(p->tx, src, size, bytes_written, timeout_ms);
}

#endif // ESP_IDF_VERSION_MAJOR >= 6
