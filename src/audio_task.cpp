#include "audio_task.h"
#include "pcm_buffer.h"
#include <Arduino.h>
#include <SPIFFS.h>
#include <stdlib.h>
#include <string.h>
#include "mp3_decoder/mp3_decoder.h"
#include "freertos/task.h"

static TaskHandle_t audio_handle = NULL;

static void send_block(const PcmBlock &block)
{
    // 在本实验中，每个块的大小合法且消费者始终负责读完 EOF。
    // 默认无限阻塞；如异常返回，稍作等待再试，避免忙等。
    while (!pcm_send_block(block, portMAX_DELAY))
        vTaskDelay(1);
}
static constexpr size_t MP3_INPUT_BYTES = 4096;
static constexpr size_t MP3_OUTPUT_SAMPLES = 1152 * 2;

// 在实验 4.2 先只验证解码，4.3 再改为 true。
static constexpr bool OUTPUT_PCM = true;

static bool decode_mp3(File &file, uint8_t *input, int16_t *decoded)
{
    size_t valid = 0;            // 输入窗内有效压缩字节
    uint32_t decoded_frames = 0; // PCM 采样帧数
    uint32_t compressed_bytes = 0;
    uint32_t mp3_frames = 0;
    PcmBlock block = {};

    while (1)
    {
        // 补满输入窗；保留之前尚未解码的压缩字节。
        while (valid < MP3_INPUT_BYTES && file.available() > 0)
        {
            size_t n = file.read(input + valid, MP3_INPUT_BYTES - valid);
            if (n == 0 || n > MP3_INPUT_BYTES - valid)
            {
                Serial.println("[AUDIO] File read failed");
                return false;
            }
            valid += n;
        }

        if (valid == 0)
            break; // 文件已读完，且输入窗没有剩余压缩数据

        // 本实验使用已去除 ID3/Xing 的完整本地测试 MP3，
        // 每次循环都应从下一完整压缩帧的同步字开始。
        if (MP3FindSyncWord(input, (int)valid) != 0)
        {
            Serial.println("[AUDIO] Unexpected MP3 sync/header");
            return false;
        }

        int bytes_left = (int)valid;
        int err = MP3Decode(input, &bytes_left, decoded, 0);
        if (err != 0)
        {
            Serial.printf("[AUDIO] MP3Decode error: %d\n", err);
            return false;
        }

        // 防止解码器没有消耗输入导致死循环。
        if (bytes_left < 0 || bytes_left >= (int)valid)
        {
            Serial.println("[AUDIO] Invalid decoder consumption");
            return false;
        }

        size_t consumed = valid - (size_t)bytes_left;
        int channels = MP3GetChannels();
        int sample_rate = MP3GetSampRate();
        int bits = MP3GetBitsPerSample();
        int output_samples = MP3GetOutputSamps();

        if (mp3_frames == 0)
        {
            Serial.printf("[MP3] rate=%d channels=%d bits=%d samples/frame=%d\n",
                          sample_rate, channels, bits, output_samples);
        }

        // 本阶段只接受 16 kHz / 单声道 / 16-bit 解码输出。
        // 不支持其他格式，防止音速、音调和声道错乱。
        if (sample_rate != (int)PCM_SAMPLE_RATE ||
            channels != 1 || bits != 16 ||
            output_samples <= 0 ||
            output_samples > (int)MP3_OUTPUT_SAMPLES)
        {
            Serial.println("[AUDIO] Unsupported PCM format");
            return false;
        }

        ++mp3_frames;
        compressed_bytes += consumed;
        decoded_frames += output_samples; // 单声道时 samples=frames

        if (OUTPUT_PCM)
        {
            for (int i = 0; i < output_samples; ++i)
            {
                int16_t s = decoded[i];
                uint16_t frame = block.frames;
                block.samples[frame * 2] = s;     // L
                block.samples[frame * 2 + 1] = s; // R
                ++block.frames;

                if (block.frames == PCM_BLOCK_FRAMES)
                {
                    send_block(block);
                    block.frames = 0;
                }
            }
        }

        // MP3Decode 通过 bytes_left 告诉我们还剩多少压缩字节。
        // 移动剩余字节到输入窗开头，下次只补读空闲空间。
        memmove(input, input + consumed, (size_t)bytes_left);
        valid = (size_t)bytes_left;

        // Dry run 没有 Ring Buffer 背压，适当阻塞一下，
        // 给低优先级任务和 IDLE 留出运行机会。
        if (!OUTPUT_PCM && mp3_frames % 16 == 0)
            vTaskDelay(1);
    }

    if (mp3_frames == 0)
        return false;

    if (OUTPUT_PCM && block.frames > 0)
        send_block(block); // 末块不足 160 帧也必须发送

    Serial.printf("[MP3] frames=%u, compressed=%u B, PCM frames=%u, duration=%.2f s\n",
                  (unsigned)mp3_frames,
                  (unsigned)compressed_bytes,
                  (unsigned)decoded_frames,
                  (double)decoded_frames / PCM_SAMPLE_RATE);
    return true;
}
static bool play_local_mp3()
{
    File file = SPIFFS.open("/test2.mp3", FILE_READ);
    if (!file)
    {
        Serial.println("[AUDIO] MP3 open failed");
        return false;
    }

    // 大数组放 heap 而非 4096 字节 AUDIO 任务栈。
    uint8_t *input = (uint8_t *)malloc(MP3_INPUT_BYTES);
    int16_t *decoded = (int16_t *)malloc(
        MP3_OUTPUT_SAMPLES * sizeof(int16_t));

    if (!input || !decoded)
    {
        Serial.println("[AUDIO] Buffer malloc failed");
        free(input);
        free(decoded);
        file.close();
        return false;
    }

    bool ok = false;
    Serial.printf("[AUDIO] Heap before decoder: %u\n",
                  (unsigned)ESP.getFreeHeap());

    if (MP3Decoder_AllocateBuffers())
    {
        Serial.printf("[AUDIO] Heap with decoder: %u\n",
                      (unsigned)ESP.getFreeHeap());

        ok = decode_mp3(file, input, decoded);
        MP3Decoder_FreeBuffers();
    }
    else
    {
        Serial.println("[AUDIO] MP3 decoder allocation failed");
    }

    free(input);
    free(decoded);
    file.close();

    Serial.printf("[AUDIO] Heap after cleanup: %u\n",
                  (unsigned)ESP.getFreeHeap());
    return ok;
}
static void audio_task(void *pvParameters)
{
    while (1)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.println("[AUDIO] Start MP3 decode");

        bool ok = play_local_mp3();

        PcmBlock marker = {};
        if (!ok)
        {
            marker.frames = PCM_STREAM_ERROR;
            send_block(marker);
        }
        marker.frames = 0;
        send_block(marker); // 成功或失败都必须结束本次流

        Serial.printf("[AUDIO] EOF, ok=%d, stack watermark=%u\n",
                      (int)ok,
                      (unsigned)uxTaskGetStackHighWaterMark(NULL));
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