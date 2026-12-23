#include "audio_task.h"
#include "pcm_buffer.h"
#include <Arduino.h>
#include <math.h>
#include "freertos/task.h"

static TaskHandle_t audio_handle = NULL;
static constexpr float TONE_HZ = 400.0f;
static constexpr float AMPLITUDE = 16000.0f;
static constexpr uint32_t TONE_SECONDS = 3;
static constexpr uint32_t PRODUCER_DELAY_MS = 0;

static void send_block(const PcmBlock &block)
{
    // 在本实验中，每个块的大小合法且消费者始终负责读完 EOF。
    // 默认无限阻塞；如异常返回，稍作等待再试，避免忙等。
    while (!pcm_send_block(block, portMAX_DELAY))
        vTaskDelay(1);
}

static void generate_pcm()
{
    PcmBlock block = {};
    const uint32_t total_frames = PCM_SAMPLE_RATE * TONE_SECONDS;
    uint32_t waited = 0;

    for (uint32_t base = 0; base < total_frames; base += PCM_BLOCK_FRAMES)
    {
        uint32_t remain = total_frames - base;
        block.frames = remain < PCM_BLOCK_FRAMES ? remain : PCM_BLOCK_FRAMES;

        for (uint32_t i = 0; i < block.frames; ++i)
        {
            uint32_t n = base + i;
            float angle = 2.0f * 3.14159265f * TONE_HZ * n / PCM_SAMPLE_RATE;
            int16_t s = static_cast<int16_t>(AMPLITUDE * sinf(angle));
            block.samples[i * 2] = s;
            block.samples[i * 2 + 1] = s;
        }

        TickType_t begin = xTaskGetTickCount();
        send_block(block);
        if (xTaskGetTickCount() != begin)
            ++waited;

        // 正常实验不主动延时；后面用该值模拟解码耗时。
        if (PRODUCER_DELAY_MS > 0)
            vTaskDelay(pdMS_TO_TICKS(PRODUCER_DELAY_MS));
    }

    // EOF 与 PCM 块在同一个 FIFO 中，保证消费者先收到全部音频。
    block.frames = 0;
    send_block(block);
    Serial.printf("[AUDIO] Produced EOF, send crossed tick: %u\n",
                  (unsigned)waited);
}

static void audio_task(void *pvParameters)
{
    while (1)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.println("[AUDIO] Start PCM");
        generate_pcm();
    }
}

bool audio_task_init()
{
    return xTaskCreatePinnedToCore(
               audio_task, "AUDIO", 4096, NULL, 5, &audio_handle, 1) == pdPASS;
}

bool audio_request_tone()
{
    if (audio_handle == NULL)
        return false;

    xTaskNotifyGive(audio_handle);
    return true;
}