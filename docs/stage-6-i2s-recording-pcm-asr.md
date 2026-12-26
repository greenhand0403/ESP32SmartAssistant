# ESP32 AI 语音助手重构 · 阶段六：I2S 麦克风、PCM 录音与语音识别（ASR）

> 2026-12-25。基于 main [4c52ff4](https://github.com/greenhand0403/ESP32SmartAssistant/commit/4c52ff401d38b5953e2eb2b6895386d745f5ffdf)。接续[阶段五弱网优化](stage-5-weak-network-playback-optimization.md)。保持 PlatformIO espressif32@6.4.0 / Arduino / 原生 FreeRTOS，使用现有 legacy driver/i2s.h。本文是实验指导，示例尚未在你的实物上编译烧录；一次只做一个小节。

## 0. 本阶段要学什么

阶段五的数据从网络流向扬声器；阶段六把方向反过来。

~~~text
阶段五：HTTP(S) -> MP3 Ring -> AUDIO 解码 -> PCM Ring -> PLAY -> I2S TX DMA -> MAX98357A
阶段六：数字麦克风 -> I2S RX DMA -> REC（取样、转换）-> 等待上传的 PCM -> NET -> WSS -> 讯飞 IAT -> 文本
                                             |
                                             +-> WAV 文件（仅本地验证听感）
APP：选择工作模式、发出请求、处理成功/失败事件，不搬运音频数据。
~~~

![系统框图](stage-6.png)

本阶段先固定录音 2 秒、录完再上传，刻意把麦克风和网络问题分开。最后再理解实时录音 Ring 的改造，暂不做唤醒词、VAD、LLM、TTS 或回声消除。

| 实验 | 新增/修改 | 验收 |
|---|---|---|
| 6.1 | mic.cpp / mic.h | I2S0 RX，8 kHz 两槽原始数据 |
| 6.2 | mic.cpp | 选有效声道、32 位槽转 16 位 PCM，切换 16 kHz |
| 6.3 | record_task.cpp / app_task.cpp / main.cpp | 按键触发 2 秒录音，失败也回 IDLE |
| 6.4 | 串口导出、电脑 WAV | 实际听清自己的说话声，验证时长 |
| 6.5 | 电脑 + 讯飞官方示例 | 用同一份裸 PCM 验证服务、格式、签名 |
| 6.6 | asr_client.cpp | ESP32 WSS 鉴权、分帧上传、解析文本 |
| 6.7 | net_task.cpp + APP | 队列传递所有权、ASR 状态、MP3 回归 |
| 6.8 | 可选录音 Ring 实验、全链路验收 | 理解实时采集的溢出、失败与 EOF |

## 1. 原项目核对（非常重要）

实际参考的是你的 [Esp32_VoiceChat_LLMs / SmartAssistant-LocalAccess](https://github.com/greenhand0403/Esp32_VoiceChat_LLMs/tree/88ccd13e62e3f2fefcd65c71a607fc3ff8b51d7e/SmartAssistant-LocalAccess/src/main)，而不是重新猜测引脚。

| 信号 | 旧录音 I2S.cpp | 当前阶段五 play_task.cpp |
|---|---|---|
| I2S 控制器 | I2S_NUM_0，RX master | I2S_NUM_1，TX master |
| BCLK | GPIO14 | GPIO27 |
| WS/LRCLK | GPIO15 | GPIO26 |
| DATA | GPIO32 输入 | GPIO25 输出 |
| 槽位 | stereo，32 bit/槽 | stereo，16 bit/槽 |
| 采样率 | 8000 Hz | 16000 Hz |

两套时钟引脚独立，保留扬声器现有配置。按键 GPIO0 不动！旧代码设置 MCLK 到 GPIO0，新录音仅使用 BCLK/WS/DIN，因此将 mck_io_num 设为 I2S_PIN_NO_CHANGE，不抢占启动/按键引脚。若你的实物麦克风不是三线标准 I2S 型，先核对型号及 L/R 选择脚；不要随意修改 GPIO15 启动绑带电平或用 5V 供电。

**纠正此前的 WAV 印象：** [Audio1.cpp](https://github.com/greenhand0403/Esp32_VoiceChat_LLMs/blob/88ccd13e62e3f2fefcd65c71a607fc3ff8b51d7e/SmartAssistant-LocalAccess/src/main/Audio1.cpp) 有 CreateWavHeader()，但 Record() 从每 8 字节取第 2、3 字节到 wavData（索引从 0 开始），实际上是第一个 32 位槽的高 16 位。旧 [main.cpp](https://github.com/greenhand0403/Esp32_VoiceChat_LLMs/blob/88ccd13e62e3f2fefcd65c71a607fc3ff8b51d7e/SmartAssistant-LocalAccess/src/main/main.cpp#L395-L490) 实际将 wavData[0] 1280 字节 Base64 后，作为 encoding=raw、format=audio/L16;rate=8000 发送至 IAT。没有把 WAV header 放进去。旧 5120 原始字节 / 8 = 640 采样帧，8 kHz 下为 80 ms，不是旧 delay(40) 所暗示的 40 ms；录音时钟、API 申报参数、发送间隔必须分清。旧 WAV header 固定 16 kHz，不能直接用于 8 kHz 录音。

## 2. 实验 6.1 / 6.2：从 DMA 读出采样

### 2.1 先算清单位

| 单位 | 8 kHz | 16 kHz |
|---|---:|---:|
| WS 频率、每秒立体声采样帧 | 8000 | 16000 |
| BCLK（双槽，每槽32 bit） | 512 kHz | 1.024 MHz |
| 原始 DMA 字节率（8 B/帧） | 64000 B/s | 128000 B/s |
| 单声道 s16 PCM 字节率（2 B/帧） | 16000 B/s | 32000 B/s |
| 40 ms PCM | 640 B | 1280 B |
| 2 秒 PCM | 32000 B | 64000 B |

32 位槽是总线传输宽度，并不表示麦克风有效精度为 32 bit。先按旧代码取高 16 位；若麦克风实际对齐方式不同再查数据手册。注意 signed、有符号右移和大小端。

### 2.2 新增 include/mic.h

~~~cpp
#pragma once
#include <Arduino.h>
static constexpr uint32_t MIC_RATE = 8000; // 6.2 验证后改为 16000
static constexpr size_t MIC_FRAMES = 160;
bool mic_init();
void mic_deinit();
bool mic_read_raw(int32_t *interleaved); // MIC_FRAMES × 2 个槽
~~~

新增 src/mic.cpp：

~~~cpp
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
    if (err != ESP_OK) {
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
    if (err != ESP_OK) {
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
    while (offset < total) {
        if (millis() - start >= 200) return false;
        size_t n = 0;
        esp_err_t err = i2s_read(PORT, p + offset, total - offset,
                                 &n, pdMS_TO_TICKS(50));
        if (err != ESP_OK || n > total - offset) return false;
        offset += n;
        if (!n) vTaskDelay(1);
    }
    return true;
}
~~~

DMA 8 × 160 帧在 16 kHz 时理论总时长 80ms（有效载荷 10240 B，另有描述符）。CPU 不需要每个 BCLK 中断一次；DMA 写入内存，驱动在数据不够时阻塞调用者。这里使用有限时间而非永久等待。实际耗时、DMA 队列溢出另需测量，完整读满一块并不证明中间没有丢采样。

### 2.3 先单独验证 MIC（不要连 ASR）

在 main.cpp 顶部 include mic.h；新增下面临时函数，在 setup() 的 Serial.begin 后、WiFi 初始化前调用一次。随后原有阶段五初始化照常执行。

~~~cpp
static void mic_probe()
{
    if (!mic_init()) return;
    int32_t raw[MIC_FRAMES * 2];
    for (unsigned round = 0; round < 6; ++round) {
        int16_t minv[2] = {32767, 32767};
        int16_t maxv[2] = {-32768, -32768};
        uint64_t ss[2] = {};
        size_t samples = 0;
        uint32_t t = millis();
        for (size_t b = 0; b < MIC_RATE / MIC_FRAMES / 2; ++b) {
            if (!mic_read_raw(raw)) {
                Serial.println("[MIC] read failed");
                mic_deinit();
                return;
            }
            for (size_t i = 0; i < MIC_FRAMES; ++i) {
                for (unsigned slot = 0; slot < 2; ++slot) {
                    int16_t x = (int16_t)(raw[2*i + slot] >> 16);
                    if (x < minv[slot]) minv[slot] = x;
                    if (x > maxv[slot]) maxv[slot] = x;
                    ss[slot] += (int64_t)x * x;
                }
            }
            samples += MIC_FRAMES;
        }
        Serial.printf("[MIC] frames=%u ms=%u slot0=[%d,%d] rms=%.1f slot1=[%d,%d] rms=%.1f\n",
                      (unsigned)samples, (unsigned)(millis()-t),
                      minv[0], maxv[0], sqrt((double)ss[0]/samples),
                      minv[1], maxv[1], sqrt((double)ss[1]/samples));
    }
    mic_deinit();
}
~~~

先安静后正常说话，再拍手（不要对着麦克风猛烈吹气）。观察两槽哪个随声音变化，而非武断地称第一个一定是左声道。预期 8 kHz 每轮约 4000 帧 / 500ms。然后改 MIC_RATE=16000，重测约 8000 帧 / 500ms。原始槽位顺序以读数为准，必要时打印少量 32-bit 十六进制。同一声道有正有负、说话 RMS 上升才有意义；RMS 高却一直饱和也不合格。若全为零，查时钟、DIN、L/R 接线及供电，而不是直接放大。

验收后删除 setup() 中的 mic_probe() 调用（函数也可删除），保持 MIC_RATE=16000。

测试日志如下：
```
[MIC] frames=4000 ms=500 slot0=[-134,263] rms=48.4 slot1=[0,0] rms=0.0
[MIC] frames=4000 ms=499 slot0=[-63,65] rms=11.9 slot1=[0,0] rms=0.0
[MIC] frames=4000 ms=500 slot0=[-327,346] rms=39.2 slot1=[0,0] rms=0.0
[MIC] frames=4000 ms=500 slot0=[-202,214] rms=44.9 slot1=[0,0] rms=0.0
[MIC] frames=4000 ms=500 slot0=[-205,262] rms=41.5 slot1=[0,0] rms=0.0
[MIC] frames=4000 ms=500 slot0=[-204,273] rms=43.4 slot1=[0,0] rms=0.0
```

## 3. 实验 6.3：独立 REC 任务，固定时长录音

为什么新增 record_task 而非把采集堆进 audio_task？后者现在是 MP3 解码器，REC 是实时硬件生产者。先分离职责，以后也可以合并为音频输入/处理子模块。REC 优先级 5，栈 4096 B、Core 1，与 AUDIO 同级，但 APP 保证两种会话不同时运行。不要改变 PLAY/NET/APP/INPUT 的优先级。

### 3.1 修改 include/app_task.h

在 AppEvent 末尾增加 EVENT_REC_FINISHED、EVENT_REC_FAILED、EVENT_ASR_FINISHED、EVENT_ASR_FAILED（ASR 后两项先预留）。现有接口不变。

新增 include/record_task.h：

~~~cpp
#pragma once
bool record_task_init();
bool record_request();
~~~

新增 src/record_task.cpp：

~~~cpp
#include <Arduino.h>
#include "mic.h"
#include "record_task.h"
#include "app_task.h"

static TaskHandle_t rec_handle = nullptr;
static constexpr unsigned REC_SECONDS = 2;
static constexpr unsigned MIC_SLOT = 0; // 按 6.1 实测改成 0 或 1
static constexpr size_t REC_SAMPLES = MIC_RATE * REC_SECONDS;
static_assert(REC_SAMPLES % MIC_FRAMES == 0, "block alignment");

static bool capture(int16_t *pcm)
{
    if (!mic_init()) return false;
    int32_t raw[MIC_FRAMES * 2];
    bool ok = true;
    // 丢弃约 80ms 上电/启动过渡数据，并检查读操作
    for (size_t i = 0; i < (MIC_RATE * 80 / 1000) / MIC_FRAMES; ++i) {
        if (!mic_read_raw(raw)) { ok = false; break; }
    }
    uint32_t start = millis();
    size_t pos = 0;
    uint64_t ss = 0;
    int16_t minv = 32767, maxv = -32768;
    while (ok && pos < REC_SAMPLES) {
        if (!mic_read_raw(raw)) { ok = false; break; }
        for (size_t i = 0; i < MIC_FRAMES; ++i) {
            int16_t x = (int16_t)(raw[2*i + MIC_SLOT] >> 16);
            pcm[pos++] = x;
            if (x < minv) minv = x;
            if (x > maxv) maxv = x;
            ss += (int64_t)x * x;
        }
    }
    mic_deinit(); // 本次录音结束即释放 RX DMA，不影响 I2S1
    Serial.printf("[REC] samples=%u bytes=%u elapsed=%u ms min=%d max=%d rms=%.1f\n",
                  (unsigned)pos, (unsigned)(pos*sizeof(int16_t)),
                  (unsigned)(millis()-start), minv, maxv,
                  pos ? sqrt((double)ss/pos) : 0.0);
    return ok && pos == REC_SAMPLES;
}

static void post(AppEvent e)
{
    while (!app_post_event(e)) vTaskDelay(pdMS_TO_TICKS(10));
}

static void record_task(void *)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.printf("[REC] Start heap=%u\n", ESP.getFreeHeap());
        auto *pcm = (int16_t *)malloc(REC_SAMPLES * sizeof(int16_t));
        bool ok = pcm && capture(pcm);
        // 6.4：此处增加导出，6.7：此处转移所有权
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
    if (!rec_handle) return false;
    xTaskNotifyGive(rec_handle);
    return true;
}
~~~

动态分配是为了录完释放，不要将 64KB 放在任务栈，也不要改用巨大静态数组掩盖内存问题。若 malloc 失败先改 REC_SECONDS=1，记录 heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)（需要 esp_heap_caps.h），不要盲目增大栈。录音中不逐采样串口打印，不加额外 delay；i2s_read 本身会等待。

### 3.2 接入 APP

在 src/main.cpp include record_task.h。在 input_task_init() 前添加：

~~~cpp
if (!record_task_init()) {
    Serial.println("[MAIN] REC init failed");
    return;
}
~~~

在 src/app_task.cpp include record_task.h，AppState 增加 STATE_RECORDING、STATE_RECOGNIZING；增加编译期模式开关：

~~~cpp
static constexpr bool TEST_RECORD = true;
~~~

将 STATE_IDLE 分支替换成：

~~~cpp
case STATE_IDLE:
    if (event == EVENT_BUTTON_PRESS) {
        if (TEST_RECORD) {
            if (record_request()) {
                state = STATE_RECORDING;
                Serial.println("[APP] Recording");
            } else Serial.println("[APP] Record request failed");
        } else {
            if (play_request_tone()) {
                state = STATE_PLAYING;
                Serial.println("[APP] Playing");
            } else Serial.println("[APP] Play request failed");
        }
    }
    break;
case STATE_RECORDING:
    if (event == EVENT_REC_FINISHED || event == EVENT_REC_FAILED) {
        state = STATE_IDLE;
        Serial.println("[APP] IDLE");
    }
    break;
~~~

保留 STATE_PLAYING 分支。不再引入第二个按键，先以模式开关隔离测试；忙态忽略重复按键。由于 GPIO0 是启动绑带脚，不要按住它复位。实验结束后 TEST_RECORD=false 即可回归现有音乐播放。

预期（数值示例，不是实测）：
~~~text
[INPUT] Button pressed
[APP] Recording
[REC] Start heap=...
[REC] samples=32000 bytes=64000 elapsed=2000 ms ...
[REC] Finish ok=1 heap=... stackMin=...
[APP] IDLE
~~~
高优先级 REC 可能先打印 Start 再出现 APP Recording，属于正常抢占。连续按键至少 5 次，录音有始有终，闲时不占采集 DMA，heap 无持续下降。

测试日志如下：
```
[INPUT] Button pressed
[REC] Start heap=192080
[APP] Recording
[REC] samples=32000 bytes=64000 elapsed=2000 ms min=-816 max=1051 rms=77.3
[REC] Finish ok=1 heap=191788 stackMin=792
[APP] IDLE
```
## 4. 实验 6.4：把 PCM 听出来（WAV 只用于验证）

只看 RMS 无法确认语音音质。暂时不写 Flash，也不启动网络上传。用标记化串口十六进制导出，便于从已有 PlatformIO Monitor 复制日志到电脑；115200 波特率输出 128000 个 hex 字符至少约 11 秒（还有标记、换行），因此必须放在录音结束之后。它不是实时传输协议。

在 record_task.cpp 的 record_task() 前增加：
~~~cpp
static void dump_pcm(const int16_t *pcm, size_t samples)
{
    auto *p = reinterpret_cast<const uint8_t *>(pcm);
    const size_t bytes = samples * 2;
    const char *hex = "0123456789abcdef";
    Serial.printf("PCM_BEGIN rate=%u bytes=%u\n", MIC_RATE, (unsigned)bytes);
    for (size_t off = 0; off < bytes; off += 64) {
        char line[129];
        size_t n = min((size_t)64, bytes-off);
        for (size_t i = 0; i < n; ++i) {
            line[2*i] = hex[p[off+i] >> 4];
            line[2*i+1] = hex[p[off+i] & 15];
        }
        line[2*n] = 0;
        Serial.printf("PCM:%s\n", line);
        vTaskDelay(1);
    }
    Serial.println("PCM_END");
}
~~~
在 free(pcm) 之前调用 if (ok) dump_pcm(pcm, REC_SAMPLES);。保存完整 Monitor 输出为 rec-log.txt，保留 BEGIN 与 END。其他日志行可忽略；若丢了一行必须重录。

电脑新建 pcm_to_wav.py（Python 标准库，无需安装包）：
~~~python
import re
import wave
from pathlib import Path

lines = Path("rec-log.txt").read_text(encoding="utf-8", errors="replace").splitlines()
rate = expected = None
parts = []
done = False
for line in lines:
    m = re.search(r"PCM_BEGIN rate=(\d+) bytes=(\d+)", line)
    if m:
        rate, expected = map(int, m.groups())
        parts, done = [], False
    elif rate is not None and line.startswith("PCM:"):
        chunk = line[4:].strip()
        if not re.fullmatch(r"[0-9a-fA-F]+", chunk) or len(chunk) % 2:
            raise ValueError("bad hex line")
        parts.append(bytes.fromhex(chunk))
    elif rate is not None and line.strip() == "PCM_END":
        done = True
        break

pcm = b"".join(parts)
assert done and len(pcm) == expected and len(pcm) % 2 == 0, "incomplete PCM"
Path("rec.pcm").write_bytes(pcm)
with wave.open("rec.wav", "wb") as f:
    f.setnchannels(1)
    f.setsampwidth(2)
    f.setframerate(rate)
    f.writeframes(pcm)
print(f"{len(pcm)} B, {len(pcm)/2/rate:.3f} s, {rate} Hz")
~~~

执行 python pcm_to_wav.py，打开 rec.wav 听录音。用自己的声音说简短一句，例如“你好，打开台灯”，响度适中，不失真不变速。必要时调整麦克风槽位；如果声音偏小但清晰，可尝试在转换为 int16 前使用 int32 运算、乘 2 后限制到 -32768..32767；不要直接将 16 位数左移导致回绕。

16k/16bit/mono，2 秒原始 PCM 是 64000 B；标准 44 B PCM WAV header 含 RIFF、WAVE、fmt、data 等字段，文件 64044 B，byteRate=32000，blockAlign=2，RIFF size=64036，data size=64000。WAV 是容器，不是压缩算法。电脑生成 WAV 是为了验证原始采样，不是依赖 WAV 才能上传。

如果录音播放速度不对，首先检查实际采样率和 WAV rate；不要用修改音量去补救。通过后注释 dump_pcm 调用，释放串口带宽。

将ESP32串口打印的PCM数据保存为txt文件后，用Python脚本生成wav文件，最后验证完毕，电脑端正常播放 wav ，确实是刚才录制的2秒声音

## 5. 实验 6.5：先在电脑做 ASR 基线

使用讯飞开放平台的[语音听写（流式版）WebAPI 文档](https://static.xfyun.cn/doc/asr/voicedictation/API.html)所附 Python 示例，选择你自己已开通的 IAT 服务，填本地 APPID/APIKey/APISecret，音频路径指向本次 rec.pcm。注意是 /v2/iat 的接口，不是星火 LLM，也不是实时长音频转写接口。使用 wss://iat-api.xfyun.cn/v2/iat 和 TLS 证书验证；如果控制台要求其他域名，host、签名、连接三处都要一致。

- 16 kHz、signed 16-bit、mono、little endian 原始 PCM；每 40 ms 发送 1280 B。Base64 后一块 1708 个 ASCII 字符，再包 JSON。
- 第一包 status=0，含 common.app_id、business.domain=iat、language=zh_cn、accent=mandarin；data.format=audio/L16;rate=16000，encoding=raw。
- 后续音频 status=1；所有音频结束后发送一次仅 data.status=2 的结束标记。
- 持续接收响应，先判断 code，再解析 data.result.ws 中每项 cw 的第一个候选 w，按顺序合成文本；本实验不启用动态修正 dwa=wpgs，避免处理替换区间。以服务端 data.status=2 为识别结束，不要把“上传完成”当作“识别完成”。
- 示例原始 PCM 文件每块 1280 字节、约 40 ms 间隔；不要将 rec.wav 的 44 字节头传给 raw 接口，也不要读取录音文件中的空头或 Base64 二次编码。
- 音频仅用于你授权的测试；API 密钥、签名 URL、用户录音、识别私密文本不要推送到公开仓库。使用本地配置，确认 git status。

电脑先识别成功一次，然后才能进行 ESP32 WSS。电脑失败时不要先改 ESP32 代码；按服务返回错误码查鉴权、日期、格式、配额。若没有 IAT 权限，可以先停在 6.4，离线音频部分仍然完成。

测试情况，可以用电脑端python调用讯飞语音识别服务
```
sid:iat000d720a@xxxxx call success!,data is:[{"bg": 0, "cw": [{"ng": "0.00", "sc": 0,
 "w": "开始", "wb": 0, "wp": "n", "lg": "taiyuan", "ph": "", "wc": 1, "we": 0}]}, {"bg": 0, "cw": [{
"lg": "taiyuan", "ng": "0.00", "w": "录音", "wb": 0, "wc": 1, "we": 0, "ph": "", "sc": 0, "wp": "n"}
]}, {"bg": 0, "cw": [{"ng": "0.00", "ph": "", "sc": 0, "w": "，", "wb": 0, "wc": 0, "we": 0, "wp": "
p"}]}, {"bg": 0, "cw": [{"ng": "0.00", "ph": "", "sc": 0, "wc": 1, "we": 0, "lg": "taiyuan", "w": "
能", "wb": 0, "wp": "n"}]}, {"bg": 0, "cw": [{"ng": "0.00", "ph": "", "wb": 0, "we": 0, "wp": "n", "
lg": "taiyuan", "sc": 0, "w": "听到", "wc": 1}]}, {"bg": 0, "cw": [{"lg": "taiyuan", "ph": "", "w":
"吗", "wb": 0, "ng": "0.00", "sc": 0, "wc": 1, "we": 0, "wp": "n"}]}]
sid:iat000d720a@xxxxx call success!,data is:[{"bg": 0, "cw": [{"sc": 0, "w": "？"}],
"ver": "1.3.2.9.6.63"}]
### closed ###
0:00:01.850894
```

## 6. 实验 6.6：编写 ASR 客户端（不是新的网络任务）

现工程 platformio.ini 已依赖 ArduinoWebsockets@0.5.3 和 ArduinoJson@6.21.3。复用已有 NTP/ensure_wifi，NET 任务独占 WSS 客户端。不要在 ConnectionOpened 回调中再写一个无限录音循环；回调只解析消息，主循环发送数据并 poll。

### 6.1 私密配置

新增 include/asr_config.h，并先在 .gitignore 加一行 /include/asr_config.h。配置 ASR_APP_ID、ASR_API_KEY、ASR_API_SECRET、ASR_ROOT_CA，全部为 const char* 或字符数组。CA 是 IAT 域名当前证书链对应的可信 PEM 根证书（查看浏览器证书链或官方 CA 库），不是照搬 Cloudflare R2 的 CA；不使用 setInsecure()。校验系统时间后才连接。不要打印 URL。可另提交仅含占位符的 asr_config.example.h。

### 6.2 认证与发送函数

新增 include/asr_client.h：
~~~cpp
#pragma once
#include <Arduino.h>
bool asr_recognize(const int16_t *pcm, size_t samples, String &text);
~~~

新增 src/asr_client.cpp：

~~~cpp
#include "asr_client.h"
#include "asr_config.h"
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <base64.h>
#include <mbedtls/md.h>
#include <time.h>

using namespace websockets;
static const char *HOST = "iat-api.xfyun.cn";
static const char *PATH = "/v2/iat";

static String url_encode(const String &s)
{
    String out;
    const char *hex = "0123456789ABCDEF";
    for (size_t i = 0; i < s.length(); ++i) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c=='-' || c=='_' || c=='.' || c=='~')
            out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static String make_url()
{
    time_t now = time(nullptr);
    if (now < 1700000000) return "";
    struct tm utc = {};
    if (!gmtime_r(&now, &utc)) return "";
    char date[40];
    if (!strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &utc))
        return "";
    String origin = String("host: ") + HOST + "\ndate: " + date +
                    "\nGET " + PATH + " HTTP/1.1";
    unsigned char digest[32];
    auto *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || mbedtls_md_hmac(md,
            (const unsigned char*)ASR_API_SECRET, strlen(ASR_API_SECRET),
            (const unsigned char*)origin.c_str(), origin.length(), digest) != 0)
        return "";
    String sign = base64::encode(digest, sizeof(digest));
    String auth = String("api_key=\"") + ASR_API_KEY +
        "\", algorithm=\"hmac-sha256\", headers=\"host date request-line\", signature=\"" +
        sign + "\"";
    String encoded = base64::encode((const uint8_t*)auth.c_str(), auth.length());
    return String("wss://") + HOST + PATH + "?authorization=" + url_encode(encoded) +
           "&date=" + url_encode(String(date)) + "&host=" + url_encode(String(HOST));
}

static bool send_audio(WebsocketsClient &ws, const uint8_t *p,
                       size_t bytes, int status)
{
    DynamicJsonDocument doc(4096);
    if (status == 0) {
        doc["common"]["app_id"] = ASR_APP_ID;
        doc["business"]["domain"] = "iat";
        doc["business"]["language"] = "zh_cn";
        doc["business"]["accent"] = "mandarin";
    }
    JsonObject data = doc.createNestedObject("data");
    data["status"] = status;
    if (status != 2) {
        data["format"] = "audio/L16;rate=16000";
        data["encoding"] = "raw";
        data["audio"] = base64::encode(p, bytes);
    }
    if (doc.overflowed()) return false;
    String json;
    if (!serializeJson(doc, json)) return false;
    return ws.send(json);
}

bool asr_recognize(const int16_t *pcm, size_t samples, String &text)
{
    text = "";
    if (!pcm || !samples) return false;
    String url = make_url();
    if (!url.length()) return false;
    bool failed = false, done = false, eof_sent = false;
    WebsocketsClient ws;
    ws.setCACert(ASR_ROOT_CA);
    ws.onMessage([&](WebsocketsMessage msg) {
        DynamicJsonDocument doc(8192); // heap，不放 NET 栈
        if (deserializeJson(doc, msg.data())) {
            Serial.println("[ASR] JSON parse failed");
            failed = true;
            return;
        }
        int code = doc["code"] | -1;
        if (code != 0) {
            Serial.printf("[ASR] code=%d\n", code);
            failed = true;
            return;
        }
        for (JsonObject item : doc["data"]["result"]["ws"].as<JsonArray>()) {
            const char *w = item["cw"][0]["w"] | "";
            if (text.length() + strlen(w) > 1024) {
                failed = true;
                return;
            }
            text += w;
        }
        if ((doc["data"]["status"] | -1) == 2) done = true;
    });
    uint32_t t = millis();
    Serial.printf("[ASR] WSS begin heap=%u\n", ESP.getFreeHeap());
    if (!ws.connect(url)) {
        Serial.println("[ASR] WSS connect failed");
        ws.close();
        return false;
    }
    Serial.printf("[ASR] Connected ms=%u\n", (unsigned)(millis()-t));
    t = millis();
    auto *p = reinterpret_cast<const uint8_t *>(pcm);
    size_t total = samples * sizeof(int16_t), sent = 0;
    while (!failed && !done && sent < total) {
        ws.poll();
        if (failed || done || !ws.available() || millis()-t >= 30000) break;
        size_t n = min((size_t)1280, total-sent);
        uint32_t frame_start = millis();
        if (!send_audio(ws, p+sent, n, sent == 0 ? 0 : 1)) {
            failed = true;
            break;
        }
        sent += n;
        // 发送间隔约 40ms，同时处理服务端消息，避免长时间不 poll
        while (!failed && !done && millis()-frame_start < 40) {
            ws.poll();
            if (!ws.available()) break;
            vTaskDelay(1);
        }
    }
    if (!failed && !done && sent == total && ws.available())
        eof_sent = send_audio(ws, nullptr, 0, 2);
    if (eof_sent) {
        uint32_t wait = millis();
        while (!failed && !done && millis()-wait < 10000) {
            ws.poll();
            if (!ws.available() && !done) break;
            vTaskDelay(1);
        }
    }
    ws.close();
    bool ok = !failed && eof_sent && done && sent == total && text.length() > 0;
    Serial.printf("[ASR] sent=%u/%u eof=%d final=%d ok=%d\n",
                  (unsigned)sent, (unsigned)total, eof_sent, done, ok);
    return ok;
}
~~~

这里 30 秒为发送循环期限，10 秒为结果等待期限；不是底层库 connect/send/poll 的硬实时上限（同步 TCP/TLS 可能自身阻塞，应记录实际耗时）。遇到服务端提前结束、空识别、错误、断开或超时，先整次失败回 IDLE，不复制阶段五“从中间重试”的逻辑。部分成功的文字不送给 LLM。后续若启用动态修正，须按 sn/pgs/rg 管理结果，而不是简单拼接。

这一节先编译，暂时不调用。若 ArduinoWebsockets 版本不匹配，查看 .pio/libdeps/esp32dev/ArduinoWebsockets/src 中的接口声明；当前 0.5.3 有 setCACert/connect/poll/onMessage。JSON 分配、TLS 和录音缓冲合计较大，留意 freeHeap 与 largest block，必要时 1 秒录音先验证。禁止以关闭证书验证作为解决办法。

## 7. 实验 6.7：NET 任务增加识别请求 & PCM 所有权

当前 NET 只用任务通知唤起 MP3 下载，不能区分下载/ASR，更不能传输指针。改为命令队列（不是把 64000 B 拷贝进队列）。

### 7.1 net_task.h 增加
~~~cpp
#include <Arduino.h>
bool net_request_asr(int16_t *pcm, size_t samples);
~~~
约定：返回 true 后指针交给 NET，REC 不再访问或释放；false 仍由 REC 释放。

在 net_task.cpp 顶部增加 include asr_client.h、app_task.h、freertos/queue.h，新增：
~~~cpp
enum class NetKind { MP3, ASR };
struct NetJob {
    NetKind kind;
    int16_t *pcm;
    size_t samples;
};
static QueueHandle_t net_jobs = nullptr;
~~~

替换文件末尾的 net_task、net_task_init、net_request_mp3（原 download_mp3/ensure_clock/ensure_wifi/send_mp3 不变）：

~~~cpp
static void net_task(void *)
{
    NetJob job;
    while (true) {
        if (xQueueReceive(net_jobs, &job, portMAX_DELAY) != pdTRUE)
            continue;
        if (job.kind == NetKind::MP3) {
            Serial.println("[NET] Start MP3 download");
            bool ok = download_mp3();
            Mp3Block marker = {};
            if (!ok) {
                marker.bytes = MP3_STREAM_ERROR;
                send_mp3(marker);
            }
            marker.bytes = 0;
            send_mp3(marker);
            Serial.printf("[NET] EOF ok=%d\n", (int)ok);
        } else if (job.kind == NetKind::ASR) {
            String result;
            bool ok = ensure_wifi() && ensure_clock() &&
                      asr_recognize(job.pcm, job.samples, result);
            free(job.pcm); // 不论鉴权、连接、识别成功还是失败
            if (ok) Serial.printf("[ASR] Text: %s\n", result.c_str());
            Serial.printf("[NET] ASR done=%d heap=%u stackMin=%u\n",
                          (int)ok, ESP.getFreeHeap(),
                          (unsigned)uxTaskGetStackHighWaterMark(nullptr));
            AppEvent e = ok ? EVENT_ASR_FINISHED : EVENT_ASR_FAILED;
            while (!app_post_event(e)) vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

bool net_task_init()
{
    net_jobs = xQueueCreate(2, sizeof(NetJob));
    if (!net_jobs) return false;
    if (xTaskCreatePinnedToCore(net_task, "NET", 8192, nullptr,
                                4, &net_handle, 1) != pdPASS) {
        vQueueDelete(net_jobs);
        net_jobs = nullptr;
        return false;
    }
    return true;
}
bool net_request_mp3()
{
    NetJob job = {NetKind::MP3, nullptr, 0};
    return net_jobs && xQueueSend(net_jobs, &job, 0) == pdTRUE;
}
bool net_request_asr(int16_t *pcm, size_t samples)
{
    NetJob job = {NetKind::ASR, pcm, samples};
    return pcm && samples && net_jobs &&
           xQueueSend(net_jobs, &job, 0) == pdTRUE;
}
~~~

### 7.2 APP 统一会话所有权

为避免 REC 和 NET 同时发事件时 APP 先收到 ASR 完成、再收到录音完成，REC 先将 EVENT_REC_READY 放入 APP 的事件队列，再将 PCM 指针交给 NET。转移成功后 REC 不再发 REC_FINISHED，由 NET 负责最终完成事件。APP 只通过事件管理状态，不需要接触裸指针。具体顺序如下。

在 app_task.h 增加 EVENT_REC_READY；在 record_task.cpp include net_task.h，顶部增加：
~~~cpp
static constexpr bool ENABLE_ASR = true;
static_assert(MIC_RATE == 16000, "IAT client expects 16 kHz");
~~~
将 record_task 中 capture 后到 post 的部分替换为：

~~~cpp
if (ok && ENABLE_ASR) {
    // 必须先把 READY 入 APP FIFO，再把指针入 NET 队列。
    // 这样即使 ASR 极快失败，APP 也先看到 READY。
    post(EVENT_REC_READY);
    if (net_request_asr(pcm, REC_SAMPLES)) {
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
~~~

确认删除了原来的 free/post，避免重复释放；删除/注释 PCM dump。READY 只是通知 APP 已采集完成，实际 NET 请求由 REC 发出，APP 不接触 PCM。NET 队列满的路径也有终止事件。

在 APP 的 STATE_RECORDING 分支新增：
~~~cpp
if (event == EVENT_REC_READY) {
    state = STATE_RECOGNIZING;
    Serial.println("[APP] Recognizing");
} else if (event == EVENT_REC_FINISHED || event == EVENT_REC_FAILED) {
    state = STATE_IDLE;
    Serial.println("[APP] IDLE");
}
~~~
新增 STATE_RECOGNIZING 分支：
~~~cpp
case STATE_RECOGNIZING:
    if (event == EVENT_ASR_FINISHED || event == EVENT_ASR_FAILED) {
        state = STATE_IDLE;
        Serial.println("[APP] IDLE");
    }
    break;
~~~

首次启动有 NTP 等待、TLS 握手时间；录音在此之前已结束，用户不必重复说话。预计日志（非实测）：
~~~text
[INPUT] Button pressed
[APP] Recording
[REC] samples=32000 bytes=64000 elapsed=2000 ms ...
[APP] Recognizing
[NET] NTP ...
[ASR] WSS begin heap=...
[ASR] Connected ms=...
[ASR] sent=64000/64000 eof=1 final=1 ok=1
[ASR] Text: 你好，打开台灯。
[NET] ASR done=1 heap=... stackMin=...
[APP] IDLE
~~~

实测日志如下：
```
[INPUT] Button pressed
[REC] Start heap=188228
[APP] Recording
[REC] samples=32000 bytes=64000 elapsed=2001 ms min=-1986 max=1592 rms=237.7
[19922][NET] WiFi check status=255 RSSI=0 IP=0.0.0.0
[APP] Recognizing
[22349][WIFI] STA connected
[22405][WIFI] Got IP
[NET] IP=10.241.6.150
[NET] NTP begin
[NET] NTP ok=1 elapsed=4202 ms
[ASR] WSS begin heap=75452
[ 27024][E][ssl_client.cpp:37] _handle_error(): [start_ssl_client():264]: (-32512) SSL - Memory allocation failed
[ 27025][E][WiFiClientSecure.cpp:144] connect(): start_ssl_client: -32512
[ 27033][E][WiFiClient.cpp:313] setSocketOption(): fail on 0, errno: 9, "Bad file number"
[ASR] WSS connect failed
[NET] ASR done=0 heap=139188 stackMin=2820
[APP] IDLE
[INPUT] Button pressed
[REC] Start heap=139360
[REC] Finish ok=0 heap=139360 stackMin=924
[APP] Recording
[APP] IDLE
[INPUT] Button pressed
[REC] Start heap=139360
[REC] Finish ok=0 heap=139360 stackMin=924
[APP] Recording
[APP] IDLE
```

6.7 验收时分别设置 ENABLE_ASR=false（录音独立）、true（录音上传）以及 TEST_RECORD=false（播放阶段五 MP3）。先单次成功，再连续 5 次，不要求弱网百分百成功，但每次失败都必须能重新按键。测试无 WiFi（最好在录音成功后关闭热点）、错误的本地 API 配置（只进行少量测试、不输出密钥）和正常恢复。不要绕开合法认证。

## 8. 实验 6.8：理解真正的流式录音与缓冲（选做，不阻塞本阶段）

本阶段固定数组的内存复杂度为 O(录音长度)：10 秒 × 32000 B/s = 320000 B，WROOM32 不适合这样实现长录音。之后可以把它换成独立的录音 Ring Buffer，并在 WSS 建连完成之后才开始录音；不复用目前 PLAY 的 PCM Ring，因为格式、方向及会话所有权不同。

~~~text
APP -> NET 建连/NTP/WSS
NET Ready -> APP -> REC 启动 I2S0
REC: i2s_read / 槽转换 / 640 samples -> RecordBlock -> NET: base64 / WSS
REC: EOF -> NET: status=2 -> poll final -> APP IDLE
~~~

设计 RecordBlock：uint16_t samples；int16_t pcm[640]；约定 samples=0 为 EOF，特殊值 0xffff 为 ERROR（或独立 kind）。40 ms 1280 B，8 块仅 10240 B 有效音频载荷，约 320ms。使用 xQueueCreate(8,sizeof(RecordBlock))（队列按值复制）或沿用阶段三 Ring 的 send/receive/return_item，不混用所有权。源头是实时物理时钟：播放端没数据可以等，采集端不能无限等空间，否则 DMA 仍在不断覆盖旧音频，这是与阶段五背压的核心区别。

先不用云端，建一个 MOCK 消费者任务，以 40ms 为消耗节奏，收满 50 个块检查 32000 采样帧；再注入每块 100ms 消费时间，观察队列水位到满。生产者必须有限等待（例如 10ms），一旦送不进去，记 overflow 并结束本会话，不静默丢块、不假装完整录音。消费者仍需退出：用独立取消/失败事件或在消费者持续 drain 时依次发送 ERROR/EOF；绝不能依赖已经满的同一个队列无限阻塞地发送 ERROR。消费者失败也要通知 REC 停止并释放 DMA；待两个任务确认结束后才重置队列。测试中记录最大水位、录音帧数、出队帧数、溢出次数、取消与 EOF 以及内存。若做真实实时 WSS，NET 自动读取 RecordBlock，按协议节奏 send/poll；连接断开设置取消标志，REC 每块检查，APP 等双方结束才进入 IDLE。不要直接在 ISR 内做 JSON、Base64、网络调用。此处是设计/进阶实验，不宣称已实现或无丢帧；先以 6.7 的固定两秒 ASR 为必做验收。

先不做这个拓展了，感觉好复杂。

## 9. 验收清单与排错

| 症状 | 优先排查 |
|---|---|
| 两槽都全零或固定 | I2S0 14/15/32、供电、L/R、格式和时钟 |
| 声音低/强噪声/失真 | 有效槽，signed 对齐，高 16 位，饱和计数，实物供电 |
| WAV 速度不对 | 帧计数、WS 频率、WAV rate、mono vs stereo |
| 连续录音失败 | 驱动 install/uninstall、内存、DMA、按键状态 |
| WSS connect false | WiFi、NTP、证书链、域名、URL 编码与 HMAC |
| 上传成功但没文本 | 采样率/格式、final 状态、服务端 code、音量 |
| 只有小录音能识别 | contiguous heap、TLS 峰值、JSON 分配；先缩短录音 |
| 播放回归失败 | NET 命令队列 MP3 路径、ERROR/EOF、I2S1 引脚不变 |

- [ ] MIC 8k 和 16k 两槽读数；录音样本数、RMS 与实际声音相符。
- [ ] 16k mono s16 2秒 PCM=64000 B，电脑 WAV 播放清晰、时长正确。
- [ ] 电脑 IAT + ESP32 IAT 至少各一次成功；有完整上传字节数和 final 标记。
- [ ] 错误后回 IDLE，允许下一次录音；记录 5 次 heap / stack watermark。
- [ ] 切回播放模式仍能完成阶段五小 MP3，保持两个 I2S 控制器各司其职。
- [ ] 配置密钥、录音及私人日志不提交。删除临时 probe/dump 调用。
- [ ] 可选：录音队列正常与慢消费者对照，有清楚的溢出处理。

## 10. 思考题（请实验完成后先自己回答，之后我再逐题批注）

1. 为什么播放阶段的 I2S1 用 16-bit 双声道，而录音阶段的 I2S0 用 32-bit 双槽，却只输出单声道 PCM？哪部分才是有效语音？
不知道啊，I2S1 和 I2S0 是 ESP32 上面的两个外设吗？还是只同一个 I2S 不同的引脚配置？

2. MIC_RATE=16000、DMA_LEN=160、DMA_COUNT=8 的情况下 BCLK、DMA 每块字节数、每块音频时长、总缓存时长各是多少？DMA 和应用块必须相同吗？
DMA 和应用块不必相同。

3. mic_read_raw() 为什么不能忽略 bytes_read？为什么录音时无需再 vTaskDelay(10) 去人为维持 16kHz？
不知道。

4. 旧工程的 wavData 是不是 WAV 文件？8kHz 时 1280 B 表示多少毫秒？切换为 16kHz 为什么还必须调整协议 format？
不是 WAV 文件，不知道。

5. 为什么使用 64KB 堆缓冲而不是局部数组？为什么 NET 请求队列只传指针/长度，成功之后 REC 不能 free()？
用局部数组的话占了太多栈空间。不知道

6. NTP、HMAC、Base64、TLS 分别解决什么问题？Base64 是加密或音频压缩吗？
NTP是用同步时间的，Base64是加密，TLS是长连接保持的协议。Base64是加密格式，不是音频压缩。

7. WebSocket 的 status 0/1/2 和服务端 final 各代表什么？为什么上传失败不继续送给 LLM？为什么 APP 不应该直接调用 WSS？
不知道。

8. MP3 下载 Ring 满时可以阻塞网络生产者，录音 Ring 满时为什么不能无限等待？若 NET 卡 500ms、录音缓存仅 320ms，可能发生什么？怎样让双方都退出？
不知道。

9. STATE_RECORDING 与 STATE_RECOGNIZING 分开有什么意义？READY 后 NET 很快失败时如何保证 APP 事件顺序？
录音状态、语音识别状态分开处理

10. 怎样用电脑 WAV、电脑 IAT、ESP32 IAT 三个对照实验定位到底是采样、协议还是网络问题？
用电脑端 python 程序去请求云服务的语音识别服务，对照 ESP32

完成后将实验日志与代码提交 main，下一阶段进入文本对话 -> LLM -> TTS -> PCM 播放。先保留录音/识别/播放三个独立闭环再拼接。

## 参考资料

- [原项目 I2S.cpp](https://github.com/greenhand0403/Esp32_VoiceChat_LLMs/blob/88ccd13e62e3f2fefcd65c71a607fc3ff8b51d7e/SmartAssistant-LocalAccess/src/main/I2S.cpp) 与 Audio1.cpp、main.cpp（见第 1 节）。
- [ESP-IDF 4.4.6 I2S legacy API](https://docs.espressif.com/projects/esp-idf/en/v4.4.6/esp32/api-reference/peripherals/i2s.html)
- [讯飞语音听写流式 API](https://static.xfyun.cn/doc/asr/voicedictation/API.html)
- [ArduinoWebsockets 0.5.3 client.hpp](https://github.com/gilmaimon/ArduinoWebsockets/blob/0.5.3/src/tiny_websockets/client.hpp)
