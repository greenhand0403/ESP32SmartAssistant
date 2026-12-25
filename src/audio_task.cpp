#include "audio_task.h"
#include "pcm_buffer.h"
#include <Arduino.h>
// #include <SPIFFS.h>
#include "mp3_buffer.h"
#include "net_task.h"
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
// 解码输入窗口，每次从 MP3 Ring Buffer 中取 4K 的数据解码成 PCM 来播放
static constexpr size_t MP3_INPUT_BYTES = 4096;
static constexpr size_t MP3_OUTPUT_SAMPLES = 1152 * 2;
static void print_audio_memory(const char *tag)
{
    Serial.printf(
        "[MEM] %s | StackMinFree=%u B | HeapFree=%u B\n",
        tag,
        (unsigned)uxTaskGetStackHighWaterMark(NULL),
        (unsigned)ESP.getFreeHeap());
}
// 是否解码输出到 PCM 缓冲用于后续播放，false时可以隔离后级播放链路和前级网络传输任务
static constexpr bool OUTPUT_PCM = true;
// 预缓冲：在第一完整压缩帧之后开始计时
static constexpr UBaseType_t MP3_PREFILL_BLOCKS = 8; // 对照 0/8/12
static constexpr uint32_t MP3_PREFILL_WAIT_MS = 3000;
static_assert(MP3_PREFILL_BLOCKS <= MP3_RING_BLOCKS,
              "prefill exceeds ring capacity");
struct NetMp3Source
{
    Mp3Block pending = {};
    size_t offset = 0;
    bool eof = false;
    bool failed = false;

    // 为 decoder 输入窗补数据。可能跨多个 MP3 Ring Buffer 块。
    // 保留只用了一部分的 pending，避免丢失后半块。
    bool fill(uint8_t *input, size_t &valid, size_t target)
    {
        while (valid < target && !eof)
        {
            if (offset < pending.bytes)
            {
                size_t n = pending.bytes - offset;
                if (n > target - valid)
                    n = target - valid;

                memcpy(input + valid, pending.data + offset, n);
                valid += n;
                offset += n;
                continue;
            }

            Mp3Block b = {};
            if (!mp3_receive_block(b, portMAX_DELAY))
                continue;

            if (b.bytes == 0)
            {
                eof = true;
                break;
            }
            if (b.bytes == MP3_STREAM_ERROR || b.bytes > MP3_BLOCK_BYTES)
            {
                failed = true;
                continue;
            }

            // 失败后不再提供有效数据，但继续收到 EOF。
            if (failed)
                continue;

            pending = b;
            offset = 0;
        }
        return !failed;
    }

    // 下游提前失败时，丢弃余量并消费直到 NET 的 EOF。
    // 否则 NET 可能永远阻塞在满缓冲区。
    void drain()
    {
        Mp3Block b = {};
        while (!eof)
        {
            if (!mp3_receive_block(b, portMAX_DELAY))
                continue;
            if (b.bytes == 0)
                eof = true;
            else if (b.bytes == MP3_STREAM_ERROR)
                failed = true;
        }
    }
};
// 只对固定测试格式识别完整帧
static size_t test_mp3_frame_bytes(const uint8_t *h)
{
    // 仅支持本阶段固定测试格式，不是通用 MP3 parser。
    if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0)
        return 0;
    if (((h[1] >> 3) & 3) != 2) // MPEG-2
        return 0;
    if (((h[1] >> 1) & 3) != 1) // Layer III
        return 0;
    if (((h[2] >> 4) & 15) != 4) // MPEG-2 L3: 32 kbps
        return 0;
    if (((h[2] >> 2) & 3) != 2) // MPEG-2: 16 kHz
        return 0;
    if ((h[3] >> 6) != 3) // mono
        return 0;

    return 144 + ((h[2] >> 1) & 1); // padding
}
static bool decode_mp3(NetMp3Source &source,
                       uint8_t *input, int16_t *decoded)
{
    size_t valid = 0;            // 输入窗内有效压缩字节
    uint32_t decoded_frames = 0; // PCM 采样帧数
    uint32_t compressed_bytes = 0;
    uint32_t mp3_frames = 0;
    PcmBlock block = {};

    while (1)
    {
        //  不同格式的音频压缩帧不一样，尝试获取对应的压缩帧大小 用于后续解码，不再是预设一个 4096
        // 注意，这并不是说网络每次只需要下载 144 B(mp3格式一个完整帧大小)。NET 仍然按照 1024 B 的压缩数据块向 AUDIO 供给，变化的是解码器开始工作的条件
        if (!source.fill(input, valid, 4))
        {
            Serial.println("[AUDIO] Network source failed");
            return false;
        }
        if (valid == 0)
            break; // 已读到 EOF：没有剩余数据
        if (valid < 4)
        {
            Serial.println("[AUDIO] Truncated MP3 header");
            return false;
        }

        size_t frame_bytes = test_mp3_frame_bytes(input);
        if (frame_bytes == 0 || frame_bytes > MP3_INPUT_BYTES)
        {
            Serial.println("[AUDIO] Unsupported MP3 frame header");
            return false;
        }
        if (!source.fill(input, valid, frame_bytes))
        {
            Serial.println("[AUDIO] Network source failed");
            return false;
        }
        if (valid < frame_bytes)
        {
            Serial.println("[AUDIO] Truncated MP3 frame");
            return false;
        }
        // 仅在起播前执行一次预缓存，此时 AUDIO 已持有第一完整帧及 pending 中的剩余字节，额外等待 MP3 Ring 积累 8 或 12 个块，分别约 2.048 s 或 3.072 s（满有效块时）
        if (mp3_frames == 0 && MP3_PREFILL_BLOCKS > 0)
        {
            uint32_t start = millis();
            while (mp3_waiting_blocks() < MP3_PREFILL_BLOCKS &&
                   millis() - start < MP3_PREFILL_WAIT_MS)
            {
                vTaskDelay(1);
            }
            Serial.printf("[AUDIO] MP3 prefill=%u wait=%lu ms\n",
                          (unsigned)mp3_waiting_blocks(),
                          (unsigned long)(millis() - start));
        }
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

static bool play_network_mp3()
{
    print_audio_memory("Before alloc");

    uint8_t *input = (uint8_t *)malloc(MP3_INPUT_BYTES);
    int16_t *decoded = (int16_t *)malloc(
        MP3_OUTPUT_SAMPLES * sizeof(int16_t));

    if (!input || !decoded)
    {
        free(input);
        free(decoded);
        return false;
    }

    bool ok = false;
    if (MP3Decoder_AllocateBuffers())
    {
        print_audio_memory("Decoder ready");

        // 先准备好 decoder，再启动网络，避免初始化失败后无人消费。
        if (net_request_mp3())
        {

            NetMp3Source source;
            ok = decode_mp3(source, input, decoded);
            print_audio_memory("Decode finished");
            // 无论解码是否成功，都确保消费完本次压缩流。
            source.drain();
            if (source.failed)
                ok = false;
        }

        MP3Decoder_FreeBuffers();
    }

    free(input);
    free(decoded);
    print_audio_memory("Cleanup finished");
    return ok;
}

static void audio_task(void *pvParameters)
{
    while (1)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.println("[AUDIO] Start MP3 decode");

        bool ok = play_network_mp3();

        PcmBlock marker = {};
        if (!ok)
        {
            marker.frames = PCM_STREAM_ERROR;
            send_block(marker);
        }
        marker.frames = 0;  // 代表 EOF, 告知消费者本次数据流到此结束
        send_block(marker); // 成功或失败都必须结束本次流

        Serial.printf("[AUDIO] EOF, ok=%d, stack watermark=%u\n",
                      (int)ok,
                      (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
}

bool audio_task_init()
{
    return xTaskCreatePinnedToCore(
               audio_task, "AUDIO", 8192, NULL, 5, &audio_handle, 1) == pdPASS;
}

bool audio_request_tone()
{
    if (audio_handle == NULL)
        return false;

    xTaskNotifyGive(audio_handle);
    return true;
}