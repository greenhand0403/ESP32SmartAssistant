#include <Arduino.h>
#include "mic.h"
#include "record_task.h"
#include "app_task.h"
#include "net_task.h"

static TaskHandle_t rec_handle = nullptr;
static constexpr unsigned REC_SECONDS = 2;
static constexpr unsigned MIC_SLOT = 0; // 按 6.1 实测改成 0 或 1
static constexpr size_t REC_SAMPLES = MIC_RATE * REC_SECONDS;
static_assert(REC_SAMPLES % MIC_FRAMES == 0, "block alignment");
// true 时录音上传云服务器做语音识别
static constexpr bool ENABLE_ASR = true;
static_assert(MIC_RATE == 16000, "IAT client expects 16 kHz");

static void dump_pcm(const int16_t *pcm, size_t samples)
{
    auto *p = reinterpret_cast<const uint8_t *>(pcm);
    const size_t bytes = samples * 2;
    const char *hex = "0123456789abcdef";
    Serial.printf("PCM_BEGIN rate=%u bytes=%u\n", MIC_RATE, (unsigned)bytes);
    for (size_t off = 0; off < bytes; off += 64)
    {
        char line[129];
        size_t n = min((size_t)64, bytes - off);
        for (size_t i = 0; i < n; ++i)
        {
            line[2 * i] = hex[p[off + i] >> 4];
            line[2 * i + 1] = hex[p[off + i] & 15];
        }
        line[2 * n] = 0;
        Serial.printf("PCM:%s\n", line);
        vTaskDelay(1);
    }
    Serial.println("PCM_END");
}

static bool capture(int16_t *pcm)
{
    if (!mic_init())
        return false;
    int32_t raw[MIC_FRAMES * 2];
    bool ok = true;
    // 丢弃约 80ms 上电/启动过渡数据，并检查读操作
    for (size_t i = 0; i < (MIC_RATE * 80 / 1000) / MIC_FRAMES; ++i)
    {
        if (!mic_read_raw(raw))
        {
            ok = false;
            break;
        }
    }
    uint32_t start = millis();
    size_t pos = 0;
    uint64_t ss = 0;
    int16_t minv = 32767, maxv = -32768;
    while (ok && pos < REC_SAMPLES)
    {
        if (!mic_read_raw(raw))
        {
            ok = false;
            break;
        }
        for (size_t i = 0; i < MIC_FRAMES; ++i)
        {
            int16_t x = (int16_t)(raw[2 * i + MIC_SLOT] >> 16);
            pcm[pos++] = x;
            if (x < minv)
                minv = x;
            if (x > maxv)
                maxv = x;
            ss += (int64_t)x * x;
        }
    }
    mic_deinit(); // 本次录音结束即释放 RX DMA，不影响 I2S1
    Serial.printf("[REC] samples=%u bytes=%u elapsed=%u ms min=%d max=%d rms=%.1f\n",
                  (unsigned)pos, (unsigned)(pos * sizeof(int16_t)),
                  (unsigned)(millis() - start), minv, maxv,
                  pos ? sqrt((double)ss / pos) : 0.0);
    return ok && pos == REC_SAMPLES;
}

static void post(AppEvent e)
{
    while (!app_post_event(e))
        vTaskDelay(pdMS_TO_TICKS(10));
}

static void record_task(void *)
{
    while (true)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.printf("[REC] Start heap=%u\n", ESP.getFreeHeap());
        auto *pcm = (int16_t *)malloc(REC_SAMPLES * sizeof(int16_t));
        bool ok = pcm && capture(pcm);
        // 6.4：此处增加导出，6.7：此处转移所有权,为避免 REC 和 NET 同时发事件时 APP 先收到 ASR 完成、再收到录音完成，REC 先将 EVENT_REC_READY 放入 APP 的事件队列，再将 PCM 指针交给 NET。转移成功后 REC 不再发 REC_FINISHED，由 NET 负责最终完成事件。APP 只通过事件管理状态，不需要接触裸指针
        if (ok && ENABLE_ASR)
        {
            // 必须先把 READY 入 APP FIFO，再把指针入 NET 队列。
            // 这样即使 ASR 极快失败，APP 也先看到 READY。
            post(EVENT_REC_READY);
            if (net_request_asr(pcm, REC_SAMPLES))
            {
                pcm = nullptr; // NET 已拥有
                continue;      // NET 负责完成/失败事件；REC 立即回等待
            }
            free(pcm);
            post(EVENT_ASR_FAILED); // READY 之后一定有终止事件
            continue;
        }
        free(pcm);
        Serial.printf("[REC] Finish ok=%d heap=%u stackMin=%u\n",
                      (int)ok, ESP.getFreeHeap(),
                      (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        post(ok ? EVENT_REC_FINISHED : EVENT_REC_FAILED);
    }
}

bool record_task_init()
{
    return xTaskCreatePinnedToCore(record_task, "REC", 4096,
                                   nullptr, 5, &rec_handle, 1) == pdPASS;
}
bool record_request()
{
    if (!rec_handle)
        return false;
    xTaskNotifyGive(rec_handle);
    return true;
}