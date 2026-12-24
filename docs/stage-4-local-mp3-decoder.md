# ESP32 AI 语音助手重构 · 阶段四：SPIFFS 本地 MP3 解码播放器

> 目标：从 SPIFFS 逐块读取压缩音频，调用 MP3 解码器获得 PCM，把解码结果交给现有 PCM Ring Buffer、PLAY 和 I2S DMA。先理解压缩数据与 PCM 的转换，再引入网络；不重写已验证的播放驱动。

## 0. 基准工程

基于当前 main 分支阶段三实际代码：
- espressif32@6.4.0、Arduino Core 2.0.11、esp32dev。
- GPIO27 BCLK、GPIO26 LRC、GPIO25 DOUT，I2S_NUM_1，16 kHz / 16 bit / 双声道。
- PCM_RING_BLOCKS=24（240 ms），起播门槛 6 块（60 ms），DMA 理论容量 64 ms。
- AUDIO 优先级 5、PLAY 优先级 6、APP 优先级 3、INPUT 优先级 2，保持 Core 1。
- 已安装的 esphome/ESP32-audioI2S@2.1.0 提供 MP3 解码器。只复用其中的解码 API，不创建 Audio 对象，不使用 connecttoFS() 或 Audio.loop()（否则会重新接管 I2S 和播放流程）。
- 沿用 main 分支。不要改变分区大小、I2S 引脚或播放参数。

**本阶段限定文件格式：MP3，16 kHz，单声道，32 kbps CBR，去除 ID3/Xing 元数据。** 解码得到 16-bit PCM，再把单声道复制到左右声道。这是为了先不处理任意采样率、声道数、标签、损坏帧及重采样。

## 1. 架构与实验顺序

```text
压缩文件                   AUDIO task                         PLAY task
/test.mp3 --> File.read --> MP3 输入暂存 --> MP3Decode --> PCM Ring Buffer
                                                              |
                                                      取出 PCM 数据块
                                                              |
                                                      i2s_write / DMA
                                                              |
                                                         MAX98357A
```

- 4.1：检查分区、生成测试文件、上传并验证 SPIFFS。
- 4.2：读取 MP3，调用解码器，验证帧信息与解码后数据量（不播放）。
- 4.3：把解码 PCM 推入现有 Ring Buffer，实现按键播放。
- 4.4：验证真实音乐、EOF、异常路径和内存使用。

AUDIO 不再生成正弦波，而是读取压缩文件并解码。PLAY 仍然只接收约定格式的 PCM，不需要知道原始声音来自什么文件。

## 2. 实验 4.1：SPIFFS 文件准备

### 2.1 核对新增分区表

仓库 partitions.csv：

| 分区 | 起始地址 | 大小 | 用途 |
| --- | --- | --- | --- |
| nvs | 0x9000 | 20 KiB | 非易失配置 |
| otadata | 0xE000 | 8 KiB | OTA 启动信息 |
| app0 | 0x10000 | 1536 KiB | 固件槽 0 |
| app1 | 0x190000 | 1536 KiB | 固件槽 1 |
| spiffs | 0x310000 | 960 KiB | 音频文件等资源 |

最后地址为 0x400000，刚好是 4 MiB Flash 的边界。SPIFFS 实际可写容量会低于分区原始大小，不能按 960 KiB 全部装文件。

当前 platformio.ini 已有 board_build.partitions = partitions.csv。可再显式增加：

```ini
board_build.filesystem = spiffs
```

不要重复增加 partitions 配置。首次换分区表必须正常烧录固件/分区表后再上传文件系统。Upload Filesystem Image 会覆盖 SPIFFS 分区原有文件，先备份需要保留的数据。不要为了本实验全片擦除 Flash。

### 2.2 创建不依赖外部歌曲的测试 MP3

在工程根目录建立 data/，与 src、include 同级。使用你熟悉的 FFmpeg：

```bash
ffmpeg -f lavfi -i "sine=frequency=600:sample_rate=16000:duration=5" -ac 1 -ar 16000 -c:a libmp3lame -b:a 32k -write_xing 0 -id3v2_version 0 -write_id3v1 0 data/test.mp3
```

命令生成约 5 秒、600 Hz 的测试音，并关闭 Xing/ID3 写入，减少文件头和特殊帧的处理。编码器仍可能产生少量编码延迟和末尾填充，因此实际解码时长不必恰好 5 秒。

```bash
ffprobe -hide_banner data/test.mp3
```

确认 Audio: mp3、16000 Hz、mono、32 kb/s。压缩文件约 20 KB；同样 5 秒的 16-bit 单声道 PCM 约 160 KB，而送给 I2S 的双声道 PCM 约 320 KB。

### 2.3 上传文件系统

VS Code PlatformIO 项目任务中依次执行：

1. Upload（先保证板上分区表正确）。
2. Upload Filesystem Image。
3. Monitor。

CLI 等价命令：

```bash
pio run -e esp32dev -t upload
pio run -e esp32dev -t uploadfs
pio device monitor -b 115200
```

本地 data/test.mp3 变成 ESP32 SPIFFS 中的 /test.mp3，不是 /data/test.mp3。

### 2.4 修改 main.cpp，先验证文件读取

顶部新增：

```cpp
#include <SPIFFS.h>
```

在 Serial.begin(115200) 之后，所有任务初始化之前添加：

```cpp
if (!SPIFFS.begin(false))
{
    Serial.println("[MAIN] SPIFFS mount failed");
    return;
}
Serial.printf("[FS] total=%u used=%u\n",
              (unsigned)SPIFFS.totalBytes(),
              (unsigned)SPIFFS.usedBytes());

File f = SPIFFS.open("/test.mp3", FILE_READ);
if (!f)
{
    Serial.println("[FS] test.mp3 not found");
    return;
}
Serial.printf("[FS] test.mp3: %u bytes\n", (unsigned)f.size());
f.close();
```

SPIFFS.begin(false) 表示挂载失败时不自动格式化，避免误删文件。挂载失败先确认文件系统上传成功、分区表一致。

同时，把阶段三 main.cpp 中临时的 FIFO 测试（PcmBlock a/b、111/222 打印）整段删除。你目前提交的测试仍位于 input_task_init() 之后，有可能在用户按键触发播放时向真正的 PCM 流插入样本。现在已经验证通过，不再需要保留这段代码。

完成后，SPIFFS 初始化仍保留，文件检查可保留作为本阶段自检。先烧录并确认文件大小正常，再继续解码。

此时得到的日志是
```
[FS] total=896321 used=20582
[FS] test.mp3: 20304 bytes
[MAIN] System initialized
```

## 3. 实验 4.2：理解 MP3 解码器

### 3.1 MP3 帧与 PCM 帧不是同一个概念

MP3 文件由压缩的 MPEG Audio Layer III 帧组成。解码器读取一个压缩帧后，输出多个 PCM 采样帧。16 kHz 的 MPEG-2 Layer III 常见每个压缩帧对应 576 个 PCM 采样帧，即 36 ms；不应假定每次解码恰好产生 160 帧。

因此：

```text
一个 MP3 压缩帧 -> 解码输出 PCM -> 160 帧 + 160 帧 + 160 帧 + 96 帧（举例）
```

最后 96 帧可以暂时保留，与下一次解码的数据拼成完整 160 帧块。MP3 压缩帧字节数、PCM 采样帧数、Ring Buffer 数据块和 DMA 块各自有不同意义。

### 3.2 复用原项目的解码接口

我检查了旧项目 SmartAssistant-LocalAccess/src/main/Audio2.cpp 的 include 与 sendBytes() 解码逻辑，确认使用以下接口：

```cpp
#include "mp3_decoder/mp3_decoder.h"

MP3Decoder_AllocateBuffers();
MP3FindSyncWord(data, len);
MP3Decode(data, &bytesLeft, pcm, 0);
MP3GetChannels();
MP3GetSampRate();
MP3GetBitsPerSample();
MP3GetOutputSamps();
MP3Decoder_FreeBuffers();
```

这里使用旧库特有的 API，不是原版 Helix 的 HMP3Decoder / MP3InitDecoder 接口，也不是 ESP32-audioI2S 最新版 API。

先在 audio_task.cpp 顶部加入头文件：

```cpp
#include <SPIFFS.h>
#include <stdlib.h>
#include <string.h>
#include "mp3_decoder/mp3_decoder.h"
```

先编译确认 .pio/libdeps/esp32dev 下已安装库中的 src/mp3_decoder/mp3_decoder.h 能找到，且签名与上面一致。如果你实际安装的版本有差异，先将报错和该头文件发给我，不盲目升级库或拷贝整套 Audio2.cpp。已根据旧项目源码核对接口，但未能独立验证当前机器上的实际 2.1.0 库文件。

本阶段不需要新增第三方依赖，保留现有 lib_deps。

### 3.3 增加失败标记，以免解码失败被当成正常结束

在 include/pcm_buffer.h 的 PCM 常量附近增加：

```cpp
constexpr uint16_t PCM_STREAM_ERROR = UINT16_MAX;
```

约定：
- frames=1~160，有效 PCM。
- frames=0，EOF。
- frames=PCM_STREAM_ERROR，生产者失败，随后仍发送 EOF。

PCM Ring Buffer 的实现、容量、PcmBlock 类型本身不变。

在 play_task.cpp 的 play_stream() 接收循环里，EOF 检查之后、block.frames > PCM_BLOCK_FRAMES 检查之前加入：

```cpp
if (block.frames == PCM_STREAM_ERROR)
{
    Serial.println("[PLAY] Producer reported error");
    ok = false;
    continue; // 仍然接收 EOF，保持下一次播放时缓冲区为空
}
```

原有 I2S 错误清理、静音尾、完成/失败 APP 事件全部保留。

### 3.4 在 audio_task.cpp 中新增解码函数

先保留原 send_block()、audio_task_init()、audio_request_tone()。删除正弦波 generate_pcm() 与仅用于正弦波的 TONE_HZ、AMPLITUDE、TONE_SECONDS、PRODUCER_DELAY_MS。现在源文件已经改成 MP3，不再人为延时。

在 send_block() 之后加入以下函数（这是本阶段新模块的主要逻辑）：

```cpp
static constexpr size_t MP3_INPUT_BYTES = 4096;
static constexpr size_t MP3_OUTPUT_SAMPLES = 1152 * 2;

// 在实验 4.2 先只验证解码，4.3 再改为 true。
static constexpr bool OUTPUT_PCM = false;

static bool decode_mp3(File &file, uint8_t *input, int16_t *decoded)
{
    size_t valid = 0;                     // 输入窗内有效压缩字节
    uint32_t decoded_frames = 0;          // PCM 采样帧数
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
```

代码说明：

1. input 是压缩数据暂存窗，不是 PCM Ring Buffer，更不是 DMA。这次不额外创建压缩数据网络任务。
2. 4096 字节输入窗允许一个压缩帧跨 File.read 边界；解码完成后保留未消费数据。
3. decoded 按 MP3 解码器常见最大输出 1152 个采样帧 × 2 声道预留，共 4608 字节；这个缓冲应在解码调用前就足够大。
4. 原始单声道样本逐个复制到双声道 PcmBlock。block.frames 跨 MP3 帧累积，直到达到 160 才发送，只有最后一块可能不足 160。
5. 这是针对受控测试文件的严格解码器：遇到无同步字、坏帧、格式改变或 decoder 非零返回立即失败，不尝试任意 ID3 跳过或错误重同步。完整 MP3 播放器后续需要增强这些逻辑。

### 3.5 新增文件打开与解码资源管理函数

紧接上述函数下面添加：

```cpp
static bool play_local_mp3()
{
    File file = SPIFFS.open("/test.mp3", FILE_READ);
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
```

每次播放重新打开文件、分配解码状态、解码并释放资源。不得同时创建另一个 Audio 对象使用同一套解码器全局状态。库内部的解码工作区也会占用堆内存，所以不要只根据 4096+4608 字节就估算全部解码内存。

### 3.6 修改 audio_task() 的工作内容

保留任务初始化和启动通知接口，只替换原任务循环中的 generate_pcm()：

```cpp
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
```

为何由最外层发送 EOF？文件打开失败、内存不足、解码失败也必须通知 PLAY；否则消费者会永久等待数据。错误标记在 EOF 之前，确保 PLAY 将本次会话报告为失败。

当前固定流模型继续使用阻塞 send_block()；异常退出主动取消机制留到后面。检查 AUDIO 任务栈高水位（本 ESP32 FreeRTOS 端口的指标以字节计）；不要假设 4096 一定足够。若发生栈溢出或余量偏低，先将 AUDIO 栈增至 8192 再测，并记录堆内存变化，之后根据实际高水位调整。

### 3.7 Dry run 验证

保持 OUTPUT_PCM=false，按键后执行完整文件解码但不向 Ring Buffer 发送有效 PCM，只发送 EOF/错误标记。本步骤不应该听到测试音；PLAY 最后仍写静音尾。

正常日志大致如下：

```text
[FS] test.mp3: ... bytes
[AUDIO] Start MP3 decode
[MP3] rate=16000 channels=1 bits=16 samples/frame=576
[MP3] frames=..., compressed=... B, PCM frames=..., duration=5.xx s
[AUDIO] EOF, ok=1, stack watermark=...
[PLAY] Played frames: 0
[PLAY] Finish tone
[APP] IDLE
```
我观察到的日志是这样的
```
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[AUDIO] Heap before decoder: 256900
[AUDIO] Heap with decoder: 233540
[MP3] rate=16000 channels=1 bits=16 samples/frame=576
[APP] Playing
[MP3] frames=141, compressed=20304 B, PCM frames=81216, duration=5.08 s
[AUDIO] Heap after cleanup: 269724
[AUDIO] EOF, ok=1, stack watermark=1568
[PLAY] Prefill: 1 blocks
[PLAY] Receive timeouts: 0
[PLAY] Played frames: 0
[PLAY] Finish tone
[APP] IDLE
```

prefill 仍有最长 500 ms 等待，dry run 只送 EOF，因此可能等待到超时才读取 EOF，这是此临时诊断模式的预期。解码输出计数应接近 80,000 个单声道 PCM 采样帧，受编码延迟和填充影响，不要求精确 80000。不是 80,000 个 MP3 压缩帧。

如果 dry run 出现 MP3Decode error，不要跳过本步骤直接接 I2S，也不要随机修改采样率。记录错误码、输入文件 ffprobe 信息、库版本及第一帧日志。

## 4. 实验 4.3：解码结果接入已有播放流水线

只做一个改动：

```cpp
static constexpr bool OUTPUT_PCM = true;
```

重新编译烧录、按键，应该听到约五秒 600 Hz 声音。与阶段三的 400 Hz 三秒测试音不同，这次声音是从压缩 MP3 文件解码得到的。

日志中的 [PLAY] Played frames 应与生产者 [MP3] PCM frames 一致；AUDIO 可能比 PLAY 更早解码结束，因为 Ring Buffer 和 DMA 中仍有数据。

现在验证：
- PCM Ring Buffer 水位合理。
- 按键反复播放，每次都从文件头开始。
- 消费者在播放结束后回到 IDLE。
- 堆内存在多次播放后没有持续下降（首次使用的系统缓存可能造成一次性变化）。
- 播放期间按键检测仍正常，APP 按原规则忽略重复播放请求。

如果成功，PLAY 不需要改动解码格式、采样率和 DMA 参数，也不要另行调用 I2S 播放库。

## 5. 实验 4.4：替换为真实音乐与异常测试

### 5.1 转码你自己的音乐文件

使用你有权使用的本地音频，先截取 10～20 秒：

```bash
ffmpeg -i "input.mp3" -t 15 -ac 1 -ar 16000 -c:a libmp3lame -b:a 32k -write_xing 0 -id3v2_version 0 -write_id3v1 0 data/test.mp3
```

重新 Upload Filesystem Image，无需修改固件路径。保留实际硬件音量适中；原始音乐数字满幅可能大于测试正弦波。若太响，优先在 FFmpeg 转码时加 -af volume=0.5，后续才增加软件音量控制（乘法缩放 + 饱和保护）。

原 32 kbps MP3 约 4 KB/s。15 秒约 60 KB，远低于 SPIFFS 容量，便于重复测试。

### 5.2 验证失败不会卡住

每次只修改一个条件，测试后恢复。

| 测试 | 操作 | 预期 |
| --- | --- | --- |
| 文件打开失败 | 保留 setup 的挂载，但临时把 AUDIO 文件路径改为 /missing.mp3 | Producer reported error → Tone failed → APP IDLE，可再次触发 |
| 格式不符 | 临时上传 44.1 kHz MP3 | 检查解码输出格式，报告失败，不以错误采样率播放 |
| 截断/损坏 | 在测试副本中截断到压缩帧中间 | 当前严格解码通常报告失败，错误后清理至 EOF |
| 重复播放 | 同一文件连续播放 5 次 | 不出现任务卡死、持续内存下降或声道异常 |

注意：如果先在 setup() 中检查固定路径 /test.mp3 并 return，在启动时缺少这个文件将无法进入交互测试。测试 AUDIO 自身的文件错误时应临时改变 AUDIO 内部文件路径，而不是删除 setup 自检所需的文件。

测试日志如下：
```
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[AUDIO] Heap before decoder: 260788
[AUDIO] Heap with decoder: 237428
[AUDIO] Heap after cleanup: 269996
[AUDIO] EOF, ok=0, stack watermark=1632
[APP] Playing
[PLAY] Prefill: 2 blocks
[PLAY] Producer reported error
[PLAY] Tone failed
[APP] IDLE
```

## 6. 典型问题排查

- 头文件找不到 / 未定义引用：核对已安装的 esphome/ESP32-audioI2S 2.1.0 目录和解码头文件签名，先确认 PIO 构建确实包含 decoder 实现，不要升级框架或同时引入另一个 Helix 实现。
- SPIFFS 挂载失败：确认烧录的是当前分区表、UploadFS 已按相同分区表执行。
- Sync/header error：首先验证 FFmpeg 参数（去 ID3/Xing）和真实文件类型。严格测试不负责解析标签。
- MP3Decode nonzero：记录错误码；旧项目对帧同步/主数据不足有额外恢复逻辑，本实验先使用 MPEG2 CBR 完整文件。不要在解码状态可能已变化时对同一错误帧无限重试。
- 没声音：先确认 OUTPUT_PCM=true、解码计数非零、PLAY Played frames 非零；不要先修改已验证的 I2S 引脚。
- 堆不足/栈溢出：检查 ESP.getFreeHeap() 及 AUDIO 栈余量；避免大型解码数组放栈。当前 RAM 主要压力来自解码器工作区、Ring Buffer、DMA、各任务栈。
- 音速/音调不正确：对比 MP3GetSampRate() 与 PCM_SAMPLE_RATE。16 kHz 的 I2S 不应直接播放 44.1 kHz 的 PCM。
- 首尾延迟：MP3 编解码填充与预缓冲均可能贡献少量延迟，不能把 I2S 写完等同于听到末尾。

## 7. 思考题

1. MP3 压缩字节数、MP3 帧、PCM 采样帧和 Ring Buffer 数据块有什么区别？
2. 为什么 4096 字节的 MP3 输入窗不能直接传给 I2S DMA？
3. 为什么 MP3Decode 之后必须依据 bytes_left 计算 consumed，并保留未解码的字节？
4. 如果一次解码输出 576 帧，如何打包成每块 160 帧的数据？何时发送末块？
5. 为什么 16 kHz 单声道 MP3 解码 PCM 后仍需要复制成双声道输出？
6. 如果解码器输出 44.1 kHz 而 I2S 仍以 16 kHz 消费，会出现什么现象？有哪些解决方式？
7. 为什么解码失败也必须发送错误标记和 EOF？
8. 接下来更换成 HTTP/HTTPS 音乐服务器时，应在哪两个任务之间增加新的压缩音频 Ring Buffer？哪些模块可以不修改？

## 8. 验收标准

- [ ] Flash 分区表与 SPIFFS 上传一致，能读取 test.mp3。
- [ ] Dry run 能正常显示 MP3 解码参数、消耗字节和 PCM 采样帧数。
- [ ] OUTPUT_PCM=true 时能连续播放 FFmpeg 测试音及本地转码音乐。
- [ ] AUDIO 输出帧数与 PLAY 消费帧数一致。
- [ ] 播放失败能反馈 APP，下一次会话不被旧数据阻塞。
- [ ] 反复播放，内存与任务状态可恢复。
- [ ] 不使用 connecttoFS、Audio.loop 或第二套 I2S 播放器。

完成之后检查 git status。测试音是本地生成的，可以提交生成命令/说明而无需提交 MP3 二进制；已有音乐文件不要提交到公开仓库，特别注意 data/ 下哪些文件被跟踪。确认需要提交的源码后：

```bash
git add src include platformio.ini
git commit -m "feat: decode local SPIFFS MP3 into PCM ring buffer"
git push origin main
```

阶段五将新增 NET 任务、压缩 MP3 Ring Buffer，AUDIO 从本地 File 输入替换为网络压缩数据输入；PCM Ring Buffer、PLAY、DMA、APP 状态机继续复用。

## 参考

- [旧项目 Audio2.cpp 的 MP3 解码使用方式](https://github.com/greenhand0403/Esp32_VoiceChat_LLMs/blob/main/SmartAssistant-LocalAccess/src/main/Audio2.cpp)
- [ESP-IDF 4.4.2 FreeRTOS Ring Buffer](https://docs.espressif.com/projects/esp-idf/en/v4.4.2/esp32/api-reference/system/freertos_additions.html#ring-buffers)
- [PlatformIO ESP32 文件系统上传](https://docs.platformio.org/en/latest/platforms/espressif32.html#uploading-files-to-file-system)

本手册基于当前 main 分支和原项目的解码调用编写，尚未在实物板或你本地工具链完成编译/烧录验证。特别是实际安装库的底层解码器 API、栈需求和错误返回行为，应先通过实验 4.2 核实。当前只覆盖受控格式的单次播放，不是任意 MP3 文件播放器。

## 思考题解答

1、MP3压缩帧，里面是mp3格式数据；PCM采样帧，瞬时的声音数据，由位深、声道数决定的；PCM Ring buffer 我们软件上RTOS设置的数据块，用于任务之间传输声音数据；DMA数据块，给I2S驱动使用的，直接搬运到功放芯片播放的音频数据