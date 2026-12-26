#include "mic.h"
#include "driver/i2s.h"

static constexpr i2s_port_t PORT = I2S_NUM_0;
static constexpr int BCLK = 14, WS = 15, DIN = 32;

bool mic_init()
{
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
    cfg.sample_rate = MIC_RATE;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = 8;
    cfg.dma_buf_len = MIC_FRAMES; // 160 frames × 8 B = 1280 B
    cfg.use_apll = false;
    esp_err_t err = i2s_driver_install(PORT, &cfg, 0, nullptr);
    if (err != ESP_OK)
    {
        Serial.printf("[MIC] install err=%d\n", (int)err);
        return false;
    }
    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = BCLK;
    pins.ws_io_num = WS;
    pins.data_out_num = I2S_PIN_NO_CHANGE;
    pins.data_in_num = DIN;
    err = i2s_set_pin(PORT, &pins);
    if (err != ESP_OK)
    {
        Serial.printf("[MIC] pin err=%d\n", (int)err);
        i2s_driver_uninstall(PORT);
        return false;
    }
    return true;
}

void mic_deinit()
{
    i2s_driver_uninstall(PORT);
}

bool mic_read_raw(int32_t *interleaved)
{
    auto *p = reinterpret_cast<uint8_t *>(interleaved);
    const size_t total = MIC_FRAMES * 2 * sizeof(int32_t);
    size_t offset = 0;
    uint32_t start = millis();
    while (offset < total)
    {
        if (millis() - start >= 200)
            return false;
        size_t n = 0;
        esp_err_t err = i2s_read(PORT, p + offset, total - offset,
                                 &n, pdMS_TO_TICKS(50));
        if (err != ESP_OK || n > total - offset)
            return false;
        offset += n;
        if (!n)
            vTaskDelay(1);
    }
    return true;
}