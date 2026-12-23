#include "play_task.h"
#include <Arduino.h>
#include "app_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"

static constexpr i2s_port_t I2S_PORT = I2S_NUM_1;
static constexpr int PIN_BCLK = 27; // 按实际硬件确认
static constexpr int PIN_LRC = 26;
static constexpr int PIN_DOUT = 25;

static constexpr uint32_t SAMPLE_RATE = 16000;
static constexpr float TONE_HZ = 400.0f;
static constexpr float AMPLITUDE = 2000.0f;
static constexpr uint32_t BLOCK_FRAMES = 160;
static constexpr uint32_t DMA_COUNT = 8;
static constexpr uint32_t DMA_FRAMES = 128;

static TaskHandle_t play_handle = NULL;

static bool speaker_init()
{
    i2s_config_t cfg = {};
    cfg.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate = SAMPLE_RATE;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = DMA_COUNT;
    cfg.dma_buf_len = DMA_FRAMES;
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;

    esp_err_t err = i2s_driver_install(I2S_PORT, &cfg, 0, NULL);
    if (err != ESP_OK)
    {
        Serial.printf("[PLAY] I2S install error: %d\n", (int)err);
        return false;
    }

    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = PIN_BCLK;
    pins.ws_io_num = PIN_LRC;
    pins.data_out_num = PIN_DOUT;
    pins.data_in_num = I2S_PIN_NO_CHANGE;

    err = i2s_set_pin(I2S_PORT, &pins);
    if (err != ESP_OK)
    {
        Serial.printf("[PLAY] I2S pin error: %d\n", (int)err);
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }

    err = i2s_zero_dma_buffer(I2S_PORT);
    if (err != ESP_OK)
    {
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }
    return true;
}

// 考虑部分写入和超时，不假设一次调用必然写完
static bool write_pcm(const int16_t *samples, size_t bytes)
{
    const uint8_t *data = reinterpret_cast<const uint8_t *>(samples);
    size_t offset = 0;
    while (offset < bytes)
    {
        size_t written = 0;
        esp_err_t err = i2s_write(
            I2S_PORT, data + offset, bytes - offset,
            &written, pdMS_TO_TICKS(200));

        if (err != ESP_OK || written == 0)
        {
            Serial.printf("[PLAY] PCM write failed: %d, %u bytes\n",
                          (int)err, (unsigned)written);
            return false;
        }
        offset += written;
    }
    return true;
}

static bool play_tone()
{
    // 160 帧 × 2 声道，每次写 640 B
    int16_t pcm[BLOCK_FRAMES * 2];
    const uint32_t total_frames = SAMPLE_RATE; // 一秒

    for (uint32_t base = 0; base < total_frames; base += BLOCK_FRAMES)
    {
        for (uint32_t i = 0; i < BLOCK_FRAMES; ++i)
        {
            uint32_t n = base + i;
            float angle = 2.0f * 3.14159265f * TONE_HZ * n / SAMPLE_RATE;
            int16_t s = static_cast<int16_t>(AMPLITUDE * sinf(angle));
            pcm[i * 2] = s;     // 左声道
            pcm[i * 2 + 1] = s; // 右声道
        }

        if (!write_pcm(pcm, sizeof(pcm)))
            return false;
    }

    // 追加 80 ms 静音，超过当前约 64 ms 的 DMA 理论容量，
    // 让最后的有效音频获得输出时间，再报告完成。
    // 这不是所有格式/配置通用的精确硬件 drain API。
    for (uint32_t i = 0; i < BLOCK_FRAMES * 2; ++i)
        pcm[i] = 0;

    for (int block = 0; block < 8; ++block)
    {
        if (!write_pcm(pcm, sizeof(pcm)))
            return false;
    }

    return true;
}

static void play_task(void *pvParameters)
{
    while (1)
    {
        // 等待播放请求；没有请求时不占用 CPU
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        Serial.println("[PLAY] Start tone");
        bool ok = play_tone();
        if (!ok)
            i2s_zero_dma_buffer(I2S_PORT);

        Serial.println(ok ? "[PLAY] Finish tone" : "[PLAY] Tone failed");
        AppEvent event = ok ? EVENT_PLAY_FINISHED : EVENT_PLAY_FAILED;
        while (!app_post_event(event))
        {
            // 队列满时暂时等待再重试，防止完成事件丢失，
            // 让 APP 有机会消费队列。
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

bool play_task_init()
{
    if (!speaker_init())
        return false;

    if (xTaskCreatePinnedToCore(
            play_task, "PLAY",
            4096, NULL, 6, &play_handle, 1) != pdPASS)
    {
        play_handle = NULL;
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }
    return true;
}

bool play_request_tone()
{
    if (play_handle == NULL)
        return false;

    xTaskNotifyGive(play_handle);
    return true;
}