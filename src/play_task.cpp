#include "play_task.h"
#include <Arduino.h>
#include "app_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"
#include "pcm_buffer.h"
#include "audio_task.h"

static constexpr i2s_port_t I2S_PORT = I2S_NUM_1;
static constexpr int PIN_BCLK = 27; // 按实际硬件确认
static constexpr int PIN_LRC = 26;
static constexpr int PIN_DOUT = 25;

static constexpr uint32_t SAMPLE_RATE = PCM_SAMPLE_RATE;

static constexpr uint32_t DMA_COUNT = 8;
static constexpr uint32_t DMA_FRAMES = 128;

static TaskHandle_t play_handle = NULL;
// 统计起播与播放中断，并增加简单重新缓冲
static constexpr bool ENABLE_REBUFFER = true;
static constexpr UBaseType_t PCM_RESUME_BLOCKS = 12;
static constexpr uint32_t PCM_RESUME_WAIT_MS = 300;
static_assert(PCM_RESUME_BLOCKS <= PCM_RING_BLOCKS,
              "resume exceeds ring capacity");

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

static bool play_stream()
{
    uint32_t session_start = millis();
    if (!audio_request_tone())
        return false;

    const UBaseType_t prefill = 6;
    uint32_t start = millis();
    while (pcm_waiting_blocks() < prefill &&
           millis() - start < 500)
        vTaskDelay(1);
    Serial.printf("[PLAY] Prefill: %u blocks\n",
                  (unsigned)pcm_waiting_blocks());

    PcmBlock block = {};
    int16_t silence[PCM_BLOCK_FRAMES * PCM_CHANNELS] = {};
    bool ok = true;
    bool started = false;
    bool starving = false;
    uint32_t consumed_frames = 0;
    uint32_t startup_ms = 0;
    uint32_t startup_timeouts = 0;
    uint32_t mid_timeouts = 0;
    uint32_t starvation_events = 0;
    uint32_t rebuffer_wait_ms = 0;
    uint32_t last_log = millis();

    while (1)
    {
        if (!pcm_receive_block(block, pdMS_TO_TICKS(10)))
        {
            if (!started)
                ++startup_timeouts;
            else if (ok)
            {
                ++mid_timeouts;
                if (!starving)
                {
                    starving = true;
                    ++starvation_events;
                    Serial.println("[PLAY] Starvation");
                }
            }
            continue;
        }

        if (block.frames == 0)
            break;
        if (block.frames == PCM_STREAM_ERROR)
        {
            Serial.println("[PLAY] Producer reported error");
            ok = false;
            continue;
        }
        if (block.frames > PCM_BLOCK_FRAMES)
        {
            ok = false;
            continue;
        }

        if (ok)
        {
            // 已复制到局部 block，Ring 中对应 item 已归还。
            // 仅在实际缺数据后等待下一批 PCM，禁止忙等待。
            if (starving)
            {
                if (ENABLE_REBUFFER)
                {
                    uint32_t t = millis();
                    while (pcm_waiting_blocks() < PCM_RESUME_BLOCKS &&
                           millis() - t < PCM_RESUME_WAIT_MS)
                        vTaskDelay(1);

                    rebuffer_wait_ms += millis() - t;
                    Serial.printf("[PLAY] Rebuffer wait=%lu ms blocks=%u\n",
                                  (unsigned long)(millis() - t),
                                  (unsigned)pcm_waiting_blocks());
                }
                starving = false;
            }

            size_t bytes = block.frames * PCM_CHANNELS * sizeof(int16_t);
            if (!write_pcm(block.samples, bytes))
                ok = false;
            else
            {
                consumed_frames += block.frames;
                if (!started)
                {
                    started = true;
                    startup_ms = millis() - session_start;
                    Serial.printf("[PLAY] First PCM submitted=%lu ms\n",
                                  (unsigned long)startup_ms);
                }
            }
        }

        if (millis() - last_log >= 500)
        {
            last_log = millis();
            Serial.printf("[PLAY] Ring waiting: %u blocks\n",
                          (unsigned)pcm_waiting_blocks());
        }
    }

    Serial.printf("[PLAY] started=%d startup_ms=%u startup_timeouts=%u "
                  "mid_timeouts=%u starvation_events=%u rebuffer_ms=%u "
                  "submitted_frames=%u\n",
                  (int)started, (unsigned)startup_ms,
                  (unsigned)startup_timeouts, (unsigned)mid_timeouts,
                  (unsigned)starvation_events, (unsigned)rebuffer_wait_ms,
                  (unsigned)consumed_frames);

    // 不论播放失败与否，都已消费到 EOF，保留原错误恢复。
    if (!ok)
        return false;

    for (int i = 0; i < 8; ++i)
    {
        if (!write_pcm(silence, sizeof(silence)))
            return false;
    }
    Serial.printf("[PLAY] Played frames: %u\n", (unsigned)consumed_frames);
    return true;
}

static void play_task(void *pvParameters)
{
    while (1)
    {
        // 等待播放请求；没有请求时不占用 CPU
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        Serial.println("[PLAY] Start tone");
        bool ok = play_stream();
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