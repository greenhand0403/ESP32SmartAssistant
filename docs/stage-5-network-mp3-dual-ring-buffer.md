# ESP32 AI 语音助手重构 · 阶段五：网络 MP3 播放与双 Ring Buffer

> 目标：将阶段四的本地 SPIFFS MP3 输入替换为独立 NET 任务的 HTTP/HTTPS 下载。理解压缩数据缓存、解码缓存、实时播放与弱网恢复。先 HTTP，后 HTTPS；不同时引入 ASR、LLM、TTS。

## 0. 基准与范围

当前 main 已包含 audio_task.cpp 的 MP3Decode、PCM_STREAM_ERROR/EOF、24 块 PCM 缓冲、6 块 PCM 起播门槛。沿用：
- espressif32@6.4.0、Arduino 2.0.11、esp32dev、4 MiB Flash 分区。
- I2S_NUM_1，GPIO27/26/25，DMA 8×128 帧；不改。
- AUDIO=5、PLAY=6、APP=3、INPUT=2，新增 NET=4；应用任务继续绑定 Core 1。
- 16 kHz / 32 kbps CBR / mono MP3（去 ID3、Xing），PCM 输出 16 kHz、16-bit 双声道。
- SPIFFS 本地版本已在 Git 中保留。本阶段网络播放不要求本地音频文件。

有限长度、静态 HTTP 文件，Content-Length 必须已知。不支持重定向、chunked、gzip、Range 恢复、无限直播，后续再扩展。

## 1. 双缓冲架构

```text
控制： INPUT -> APP -> PLAY -> AUDIO -> NET
                         <--- 完成/失败，经各层 EOF --- 
数据：
服务器 -> net_task -> MP3 Ring Buffer -> audio_task
                                          | MP3Decode()
                                          v
                                   PCM Ring Buffer -> play_task -> I2S DMA -> 功放
```

| 缓冲层 | 数据 | 本实验容量 |
| --- | --- | --- |
| MP3 Ring Buffer | 压缩数据 | 16 × 1024 B，最大有效载荷 16 KiB，约 4.096 s（32 kbps） |
| Decoder 输入窗 | 尚未解码的压缩数据 | 4096 B |
| PCM Ring Buffer | 双声道 PCM | 24 × 640 B = 15360 B，约 240 ms |
| DMA | 双声道 PCM | 8 × 512 B，约 64 ms |

相同内存用来缓存 MP3，能吸收更长的网络断流。压缩比：32 kbps = 4000 B/s，而 I2S PCM = 64000 B/s，约 16 倍。No-Split item 元数据和对齐还会额外占 RAM；估算时只用实际有效音频字节数。

API 保持 play_request_tone()、audio_request_tone() 兼容原有 APP；命名暂不改。后面可以统一重命名为播放请求。

## 2. 实验 5.1：搭建局域网 HTTP 和 WiFi

### 2.1 准备文件服务器

用阶段四生成的测试 MP3 或你自己有权使用的已转码文件。电脑和 ESP32 接同一局域网；在包含 test.mp3 的工程目录：

```bash
python -m http.server 8000 --bind 0.0.0.0 --directory data
```

Windows ipconfig 查看电脑局域网 IPv4，Mac 可用系统网络设置查看。假设为 192.168.1.100，先确认电脑/同网手机能访问：

```text
http://192.168.1.100:8000/test.mp3
```

不是 localhost，也不是 ESP32 自己的 IP。只在可信局域网测试，确保 TCP 8000 端口可达，不把服务器暴露到公网或关闭整个防火墙。

测试日志：
```
[WIFI] status=3 IP=10.241.6.150
[FS] total=896321 used=61244
[FS] test.mp3: 60336 bytes
[MAIN] System initialized
```

### 2.2 保护个人 WiFi 密码

新建 include/net_config.h，仅存在自己的本地工程中：

```cpp
#pragma once
#define NET_WIFI_SSID "YOUR_SSID"
#define NET_WIFI_PASSWORD "YOUR_PASSWORD"
#define NET_MP3_URL "http://192.168.1.100:8000/test.mp3"
```

先在仓库 .gitignore 追加：

```text
/include/net_config.h
```

不要把真实 SSID、密码、带访问令牌的 URL 提交到公开 GitHub。可以提交一份 net_config.example.h（全部占位符）作为以后使用说明。

### 2.3 第一轮 WiFi 自检

临时在 main.cpp 顶部增加 WiFi.h、net_config.h，在 Serial.begin 后、其他任务前加：

```cpp
WiFi.mode(WIFI_STA);
WiFi.begin(NET_WIFI_SSID, NET_WIFI_PASSWORD);
uint32_t start = millis();
while (WiFi.status() != WL_CONNECTED && millis() - start < 15000)
    delay(200);
Serial.printf("[WIFI] status=%d IP=%s\n",
              WiFi.status(), WiFi.localIP().toString().c_str());
```

确认能获得 IP 后删除这段临时自检及 main 中 WiFi 相关 include。正式 WiFi 连接归 NET 任务管理，每次播放请求时检查连接。

## 3. 实验 5.2：新增压缩 MP3 Ring Buffer

### 3.1 include/mp3_buffer.h

```cpp
#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

constexpr size_t MP3_BLOCK_BYTES = 1024;
constexpr size_t MP3_RING_BLOCKS = 16;
constexpr uint16_t MP3_STREAM_ERROR = UINT16_MAX;

struct Mp3Block
{
    uint16_t bytes; // 1..1024 有效数据, 0 EOF, UINT16_MAX ERROR
    uint8_t data[MP3_BLOCK_BYTES];
};

bool mp3_buffer_init();
bool mp3_send_block(const Mp3Block &block, TickType_t wait);
bool mp3_receive_block(Mp3Block &block, TickType_t wait);
UBaseType_t mp3_waiting_blocks();
```

如编译器提示 size_t 未定义，在头文件补充 #include <stddef.h>。注意 MP3_BLOCK_BYTES 与 PCM_BLOCK_FRAMES 单位不同。

### 3.2 src/mp3_buffer.cpp

```cpp
#include "mp3_buffer.h"
#include "freertos/ringbuf.h"
#include <string.h>

static RingbufHandle_t mp3_ring = NULL;

bool mp3_buffer_init()
{
    mp3_ring = xRingbufferCreateNoSplit(
        sizeof(Mp3Block), MP3_RING_BLOCKS);
    return mp3_ring != NULL;
}

bool mp3_send_block(const Mp3Block &block, TickType_t wait)
{
    return xRingbufferSend(mp3_ring, &block,
                           sizeof(block), wait) == pdTRUE;
}

bool mp3_receive_block(Mp3Block &block, TickType_t wait)
{
    size_t size = 0;
    void *item = xRingbufferReceive(mp3_ring, &size, wait);
    if (!item)
        return false;
    bool ok = size == sizeof(Mp3Block);
    if (ok)
        memcpy(&block, item, sizeof(block));
    vRingbufferReturnItem(mp3_ring, item);
    return ok;
}

UBaseType_t mp3_waiting_blocks()
{
    UBaseType_t count = 0;
    vRingbufferGetInfo(mp3_ring, NULL, NULL, NULL, NULL, &count);
    return count;
}
```

和 pcm_buffer.cpp 几乎相同，区别在于 MP3 是字节流。这里继续选择 No-Split 固定块，方便携带 EOF/ERROR。不要把 HTTP 响应头、标记或元数据送进 MP3Decode。

## 4. 实验 5.3：创建 NET 任务

### 4.1 include/net_task.h

```cpp
#pragma once
bool net_task_init();
bool net_request_mp3();
```

### 4.2 src/net_task.cpp

```cpp
#include "net_task.h"
#include "net_config.h"
#include "mp3_buffer.h"
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "freertos/task.h"

static TaskHandle_t net_handle = NULL;
static constexpr uint32_t NET_NO_DATA_MS = 10000;
static constexpr uint32_t NET_TEST_DELAY_MS = 0;
static constexpr int NET_MAX_FILE = 512 * 1024;

static bool ensure_wifi()
{
    if (WiFi.status() == WL_CONNECTED)
        return true;

    WiFi.mode(WIFI_STA);
    WiFi.begin(NET_WIFI_SSID, NET_WIFI_PASSWORD);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED)
    {
        if (millis() - start >= 15000)
        {
            Serial.println("[NET] WiFi timeout");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    Serial.printf("[NET] IP=%s\n", WiFi.localIP().toString().c_str());
    return true;
}

static void send_mp3(const Mp3Block &b)
{
    while (!mp3_send_block(b, portMAX_DELAY))
        vTaskDelay(1);
}

// 只下载响应体。HTTPClient 负责连接和解析响应头。
static bool download_body(HTTPClient &http)
{
    const char *headers[] = {"Transfer-Encoding", "Content-Encoding"};
    http.collectHeaders(headers, 2);
    http.useHTTP10(true);
    http.setConnectTimeout(5000);
    http.setTimeout(5000);

    int code = http.GET();
    int length = http.getSize();
    Serial.printf("[NET] HTTP=%d length=%d\n", code, length);

    if (code != HTTP_CODE_OK || length <= 0 || length > NET_MAX_FILE)
        return false;

    // 本阶段只处理已知 Content-Length 的 identity 响应体。
    // getStreamPtr() 直接访问底层流，不能假定它会去掉 chunk framing。
    String transfer = http.header("Transfer-Encoding");
    String encoding = http.header("Content-Encoding");
    if ((transfer.length() && !transfer.equalsIgnoreCase("identity")) ||
        (encoding.length() && !encoding.equalsIgnoreCase("identity")))
    {
        Serial.println("[NET] Unsupported HTTP body encoding");
        return false;
    }

    WiFiClient *stream = http.getStreamPtr();
    if (!stream)
        return false;

    Mp3Block block = {};
    int remaining = length;
    uint32_t last_data = millis();
    uint32_t start = last_data;
    uint32_t last_log = start;
    uint32_t max_gap = 0;

    while (remaining > 0)
    {
        int available = stream->available();
        if (available > 0)
        {
            size_t want = MP3_BLOCK_BYTES - block.bytes;
            if ((int)want > available)
                want = available;
            if ((int)want > remaining)
                want = remaining;

            int n = stream->read(block.data + block.bytes, want);
            if (n > 0)
            {
                uint32_t gap = millis() - last_data;
                if (gap > max_gap)
                    max_gap = gap;
                last_data = millis();

                block.bytes += n;
                remaining -= n;

                if (block.bytes == MP3_BLOCK_BYTES || remaining == 0)
                {
                    send_mp3(block);
                    block.bytes = 0;

                    // 模拟有效供给速度下降，仅在实验 5.5 改。
                    if (NET_TEST_DELAY_MS > 0)
                        vTaskDelay(pdMS_TO_TICKS(NET_TEST_DELAY_MS));

                    // Ring Buffer 满造成的背压并不代表服务器断流。
                    last_data = millis();
                }
            }
        }
        else if (!http.connected())
        {
            Serial.println("[NET] Disconnected before Content-Length reached");
            return false;
        }

        if (millis() - last_data >= NET_NO_DATA_MS)
        {
            Serial.println("[NET] No data timeout");
            return false;
        }

        if (millis() - last_log >= 1000)
        {
            last_log = millis();
            Serial.printf("[NET] rx=%d/%d ring=%u blocks\n",
                length - remaining, length, (unsigned)mp3_waiting_blocks());
        }

        // available=0 时必须让出 CPU；此处也给低优先级任务让路。
        if (available <= 0)
            vTaskDelay(1);
    }

    Serial.printf("[NET] complete=%d B, elapsed=%u ms, max gap~%u ms\n",
                  length, (unsigned)(millis() - start), (unsigned)max_gap);
    return true;
}

static bool download_mp3()
{
    if (!ensure_wifi())
        return false;

    WiFiClient client;
    HTTPClient http;
    if (!http.begin(client, NET_MP3_URL))
        return false;

    bool ok = download_body(http);
    http.end();
    return ok;
}

static void net_task(void *pvParameters)
{
    while (1)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Serial.println("[NET] Start MP3 download");
        bool ok = download_mp3();

        Mp3Block marker = {};
        if (!ok)
        {
            marker.bytes = MP3_STREAM_ERROR;
            send_mp3(marker);
        }
        marker.bytes = 0;
        send_mp3(marker);
        Serial.printf("[NET] EOF ok=%d\n", (int)ok);
    }
}

bool net_task_init()
{
    return xTaskCreatePinnedToCore(
        net_task, "NET", 8192, NULL, 4, &net_handle, 1) == pdPASS;
}

bool net_request_mp3()
{
    if (!net_handle)
        return false;
    xTaskNotifyGive(net_handle);
    return true;
}
```

先核对编译。Arduino Core 2.0.11 使用 WiFiClient 指针；不要照抄 Core 3.x 的 NetworkClient 类型。

下载结束依据 Content-Length 已收满，而不是 available()==0。短读是正常网络现象，暂时无数据也不等于 EOF。若 Content-Length 未收满就断开或长时间无数据，会报告 ERROR+EOF。最后不足 1024 B 的压缩数据也必须发送。

net_task 的 HTTPClient 和 WiFiClient 均在同一次请求作用域内，由 NET 创建、使用和关闭。TCP 层可能仍有缓存，所以日志 elapsed/max gap 包含或受任务调度、背压影响，不能直接等同于纯链路吞吐测速。

如果出现 available>0 但 read 返回 0/-1 的反复情况，可在该分支加入 vTaskDelay(1)，记录错误；无数据超时仍应生效。不要让任务空转。

## 5. 实验 5.4：让 AUDIO 从网络 MP3 缓冲读取

目标是只替换解码器的输入来源，而非重写 MP3Decode/PCM 打包代码。

### 5.1 在 src/audio_task.cpp 新增输入适配器

新增：

```cpp
#include "mp3_buffer.h"
#include "net_task.h"
```

SPIFFS.h 此阶段不再需要，可删掉。原有 MP3_INPUT_BYTES=4096、MP3_OUTPUT_SAMPLES、send_block() 等保留。

在 decode_mp3() 前加入以下结构体：

```cpp
struct NetMp3Source
{
    Mp3Block pending = {};
    size_t offset = 0;
    bool eof = false;
    bool failed = false;

    // 为 decoder 输入窗补数据。可能跨多个 MP3 Ring Buffer 块。
    // 保留只用了一部分的 pending，避免丢失后半块。
    bool fill(uint8_t *input, size_t &valid, size_t capacity)
    {
        while (valid < capacity && !eof)
        {
            if (offset < pending.bytes)
            {
                size_t n = pending.bytes - offset;
                if (n > capacity - valid)
                    n = capacity - valid;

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
```

pending 存的是已经从 Ring Buffer 复制出来的一个块，offset 表示这个块内的读取位置。MP3 压缩帧可能跨网络块，块边界不是解码帧边界。

### 5.2 只修改 decode_mp3() 的函数签名与填充循环

旧代码：

```cpp
static bool decode_mp3(File &file, uint8_t *input, int16_t *decoded)
```

改为：

```cpp
static bool decode_mp3(NetMp3Source &source,
                       uint8_t *input, int16_t *decoded)
```

在 while(1) 内，原先的 while(valid < MP3_INPUT_BYTES && file.available() > 0) 文件读入整段替换为：

```cpp
if (!source.fill(input, valid, MP3_INPUT_BYTES))
{
    Serial.println("[AUDIO] Network source failed");
    return false;
}
```

原 if(valid == 0) break、MP3FindSyncWord、MP3Decode、bytes_left、PCM 数据块打包、memmove、最后不足 160 帧的 flush，全部保留。

注意：source.fill 必须等待数据直到填满 4096 B 或读到 EOF，避免在数据暂时不足时把不完整压缩帧交给严格解码器。此方法简单但增加首次起播时间，阶段后期可优化为按需补足完整压缩帧。

### 5.3 修改 play_local_mp3()，改名为 play_network_mp3()

保留资源释放的精神，函数整体改为：

```cpp
static bool play_network_mp3()
{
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
        // 先准备好 decoder，再启动网络，避免初始化失败后无人消费。
        if (net_request_mp3())
        {
            NetMp3Source source;
            ok = decode_mp3(source, input, decoded);

            // 无论解码是否成功，都确保消费完本次压缩流。
            source.drain();
            if (source.failed)
                ok = false;
        }

        MP3Decoder_FreeBuffers();
    }

    free(input);
    free(decoded);
    return ok;
}
```

在 audio_task() 中把 play_local_mp3() 改为 play_network_mp3()。外层 PCM_STREAM_ERROR 和 EOF 不改。建议保留阶段四的堆内存日志，在上述函数进入、解码器分配后、资源释放后打印 ESP.getFreeHeap()。

NetMp3Source、临时 Mp3Block、PcmBlock 均使用栈；将 AUDIO 任务栈从 4096 改为 8192，测试 uxTaskGetStackHighWaterMark(NULL)，以后根据真实余量再优化。NET 的 TLS 测试也可能需要更多栈和堆，不凭猜测无限增大。

### 5.4 修改 main.cpp 初始化

删除当前 SPIFFS.h 与 setup 中 SPIFFS.begin、打开 /test.mp3 的自检段（网络实验不依赖本地文件系统）。

新增头文件：

```cpp
#include "mp3_buffer.h"
#include "net_task.h"
```

在 PCM buffer 初始化之前增加：

```cpp
if (!mp3_buffer_init())
{
    Serial.println("[MAIN] MP3 buffer init failed");
    return;
}
```

在 AUDIO 初始化之前增加：

```cpp
if (!net_task_init())
{
    Serial.println("[MAIN] NET init failed");
    return;
}
```

顺序：MP3 buffer -> PCM buffer -> APP -> NET -> AUDIO -> PLAY -> INPUT。所有错误判断保留。APP、INPUT、PLAY、PCM buffer 逻辑均不改。

### 5.5 先 dry run，再播放

先将 AUDIO 中 OUTPUT_PCM=false。按键后预期：
```text
[NET] HTTP=200 length=...
[MP3] rate=16000 channels=1 bits=16 samples/frame=576
[NET] EOF ok=1
[MP3] frames=... compressed=... PCM frames=...
[AUDIO] EOF, ok=1
[APP] IDLE
```

实验进行到这里，我的日志报错了：
```
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[NET] Start MP3 download
[APP] Playing
[PLAY] Prefill: 0 blocks
[NET] HTTP=200 length=60336
[MP3] rate=16000 channels=1 bits=16 samples/frame=576
[NET] rx=8616/60336 ring=0 blocks
[NET] complete=60336 B, elapsed=1651 ms, max gap~579 ms
[NET] EOF ok=1
Guru Meditation Error: Core  1 panic'ed (Unhandled debug exception). 
Debug exception reason: Stack canary watchpoint triggered (AUDIO) 
Core  1 register dump:
PC      : 0x40148c66  PS      : 0x00060036  A0      : 0x8014e3b9  A1      : 0x3ffdea10  
A2      : 0x402e2b02  A3      : 0x0c49ba5e  A4      : 0x00000002  A5      : 0x3ffdec50  
A6      : 0x00000240  A7      : 0x00000046  A8      : 0x00000250  A9      : 0x3ffdea00  
A10     : 0x00000000  A11     : 0x402e2b02  A12     : 0x0c49ba5e  A13     : 0x402e2b02  
A14     : 0x00000003  A15     : 0x3fc1d4fd  SAR     : 0x00000004  EXCCAUSE: 0x00000001  
EXCVADDR: 0x00000000  LBEG    : 0x4008a791  LEND    : 0x4008a7a1  LCOUNT  : 0xffffffff  


Backtrace: 0x40148c63:0x3ffdea10 0x4014e3b6:0x3ffded20 0x4014e3f2:0x3ffdedb0 0x400dc82a:0x3ffdedf0 0x400d31c5:0x3ffdee90




ELF file SHA256: 676cab98449f9b7f

E (9074) esp_core_dump_flash: Core dump flash config is corrupted! CRC=0x7bd5c66f instead of 0x0
Rebooting...
ets Jul 29 2019 12:21:46

rst:0xc (SW_CPU_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)
configsip: 0, SPIWP:0xee
clk_drv:0x00,q_drv:0x00,d_drv:0x00,cs0_drv:0x00,hd_drv:0x00,wp_drv:0x00
mode:DIO, clock div:2
load:0x3fff0030,len:1184
load:0x40078000,len:13232
load:0x40080400,len:3028
entry 0x400805e4
E (364) esp_core_dump_flash: No core du枀�partition found!
E (364) esp_core_dump_flash: No core dump partition found!
[WIFI] status=3 IP=10.241.6.150
[MAIN] System initialized
```

不应有音频输出。再把 OUTPUT_PCM=true，重新编译烧录。按键听到与你本地文件相同的声音；完成后按键能再次播放。

改为true后再测试，有时候有声音，有时候失败无声音
```
[WIFI] status=3 IP=10.241.6.150
[MAIN] System initialized
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[NET] Start MP3 download
[APP] Playing
[PLAY] Prefill: 0 blocks
[NET] HTTP=200 length=60336
[MP3] rate=16000 channels=1 bits=16 samples/frame=576

***ERROR*** A stack overflow in task AUDIO has been detected.


Backtrace: 0x400e8b81:0x3ffdec60 0x400e8be1:0x3ffdec90 0x400e9027:0x3ffded00 0x400838f1:0x3ffded50 0x40084b08:0x3ffded70 0x4008384d:0x3ffdee30 0x4008d87d:0x3ffdee50 0x40090e55:0x3ffdee70 0x4008f4a1:0x3ffdeef0 0x4008d98c:0x3ffdef20 0x4008d93c:0x00000000 |<-CORRUPTED




ELF file SHA256: 6ba78f284d304ee7

E (13176) esp_core_dump_flash: Core dump flash config is corrupted! CRC=0x7bd5c66f instead of 0x0
Rebooting...
ets Jul 29 2019 12:21:46

rst:0xc (SW_CPU_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)
configsip: 0, SPIWP:0xee
clk_drv:0x00,q_drv:0x00,d_drv:0x00,cs0_drv:0x00,hd_drv:0x00,wp_drv:0x00
mode:DIO, clock div:2
load:0x3fff0030,len:1184
load:0x40078000,len:13232
load:0x40080400,len:3028
entry 0x400805e4
E (364) esp_core_dump_flash: No core du���partition found!
E (364) esp_core_dump_flash: No core dump partition found!
[WIFI] status=3 IP=10.241.6.150
[MAIN] System initialized
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[NET] Start MP3 download
[APP] Playing
[PLAY] Prefill: 0 blocks
[NET] HTTP=200 length=60336
[MP3] rate=16000 channels=1 bits=16 samples/frame=576
[PLAY] Ring waiting: 24 blocks
[PLAY] Ring waiting: 24 blocks
[PLAY] Ring waiting: 24 blocks
[NET] rx=27648/60336 ring=16 blocks
[PLAY] Ring waiting: 24 blocks
[PLAY] Ring waiting: 24 blocks
[NET] rx=31744/60336 ring=16 blocks
[PLAY] Ring waiting: 24 blocks
[PLAY] Ring waiting: 24 blocks
[NET] rx=35840/60336 ring=16 blocks
[PLAY] Ring waiting: 24 blocks
```

注意首次连接 WiFi 会有等待，PLAY 的 PCM 预缓冲仅等最多 500 ms，之后仍继续等待接收，期间会累计 receive_timeouts。整个首次连接和起播等待期间没有声音是正常现象。后续可将起播状态从 PLAYING 独立为 BUFFERING。

本实验只验证固定有限流。解码失败时 AUDIO 仍然把压缩流消费到 EOF，因此错误恢复不即时（最长取决于文件及网络），但不会遗留满缓冲区；以后可引入会话取消与断点续传。

通过增加 audio_task 的栈空间，解决了上述栈溢出问题。

## 6. 实验 5.5：弱网、缓冲水位与 HTTPS

### 6.1 人为降低压缩数据供给速度

保持同一个测试文件（建议 15–30 秒），只修改 net_task.cpp：

| NET_TEST_DELAY_MS | 理想供给上限（每块 1024 B） | 预期 |
| --- | --- | --- |
| 0 | 由网络/背压决定 | 局域网通常连续 |
| 100 | 约 10.24 KB/s | 通常连续 |
| 256 | 约 4 KB/s，尚未计开销 | 临界，水位下降 |
| 400 | 约 2.56 KB/s | 长期供给不足，卡顿 |

每次记录 NET ring、PLAY ring、receive_timeouts、实际播放时长、听感。这个延时是人为限制任务向 Ring Buffer 提交数据的速率，不是精确模拟无线链路；TCP 可能仍在接收数据。

重点观察网络压缩缓存与 PCM 缓存的先后变化：MP3 水位长期降低，随后 AUDIO 等待数据，PCM 水位降低，最后 DMA 缺数据。

### 6.2 调整压缩音频预缓冲

在 play_network_mp3() 的 if(net_request_mp3()) 成功后的分支中，在 NetMp3Source source; 之前，实验性加入：

```cpp
const UBaseType_t prefill = 8;
uint32_t start = millis();
while (mp3_waiting_blocks() < prefill &&
       millis() - start < 5000)
{
    vTaskDelay(1);
}
Serial.printf("[AUDIO] MP3 prefill=%u blocks\n",
              (unsigned)mp3_waiting_blocks());
```

8 个满块约 2.048 秒压缩音频。门槛是块数近似，最后短块或 ERROR/EOF 会使实际音频量少于估算。短文件/失败时最多等 5 秒，不可永久等待。初次 WiFi 连接较慢也可能超时，之后仍进入正常阻塞读取。

比较相同供给条件下 8 与 12/16 块容量/门槛，避免同时改变多个变量。扩大容量不代表实际起播缓存增加。注意 RAM：一次只调一种缓存，记录 ESP.getFreeHeap 和最大连续可分配块（ESP-IDF heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)，需 include esp_heap_caps.h），为 TLS 留空间。

TODO: 弱网测试的两处地方，我暂时不做了，先把全流程跑通，后续再调优

### 6.3 断网/服务器停机测试

播放期间停止电脑 HTTP 服务器或暂时断开 WiFi。
预期路径：
```text
NET: 连接失败 / 传输提前结束 / No data timeout
   -> MP3 ERROR + EOF
AUDIO: decode_mp3 false，drain 到 EOF
   -> PCM ERROR + EOF
PLAY: Producer reported error -> Tone failed
APP: IDLE
```

重新启动服务器，再按键应能重新建立 WiFi/HTTP 会话。当前策略是结束失败会话并允许下一次完整重试，不是无缝断点续播。对固定长度文件，不应在断开后按照已解码帧数直接拼接另一个请求；将来支持 Range 必须维护压缩文件偏移、服务器响应和解码状态。
TODO: 尚未测试
### 6.4 进阶：HTTPS（最后做，HTTP 先稳定）

在你自己控制或获准使用的 HTTPS 服务器上传同一个测试文件。确保直接 URL 返回 200 和 Content-Length，无重定向/压缩传输，证书主机名匹配；使用可信根 CA，不把 setInsecure() 当作生产方案。

在 net_config.h 定义 HTTPS URL 和对应证书根 CA 的 PEM 文本（从服务提供方或可信证书颁发机构获取）。不要填随意证书，也不要直接复制服务器私钥。NET 在 WiFi 连通后先 configTime(0,0,"pool.ntp.org")，以有限等待确认系统时间有效再开始 TLS。示例：

```cpp
#include <WiFiClientSecure.h>
#include <time.h>

// WiFi 成功后，在 NET 上执行一次：
configTime(0, 0, "pool.ntp.org");
uint32_t t0 = millis();
while (time(nullptr) < 1700000000 && millis() - t0 < 15000)
    vTaskDelay(pdMS_TO_TICKS(200));
if (time(nullptr) < 1700000000)
    return false; // 位于 download_mp3() 内，外层会送 ERROR+EOF

WiFiClientSecure client;
client.setCACert(NET_ROOT_CA);
HTTPClient http;
if (!http.begin(client, NET_MP3_URL))
    return false;
bool ok = download_body(http);
http.end();
return ok;
```

上述替换 download_mp3() 中普通 WiFiClient 的配置，并在该函数内 WiFi 检查之后调用时间同步。NET_ROOT_CA 需自己配置；不要把这段代码与原来的 client/http 定义同时保留。HTTPS 握手可能比 HTTP耗时且消耗更多堆/栈，观察解码器与 TLS 并存时的空闲堆、最大连续空闲块，必要时先减小压缩 Ring Buffer 而不是盲目增加。HTTP/HTTPS 对比应尽量用相同文件、服务器、网络，实际结果受链路、服务器、TLS 与缓存背压影响。
TODO: 前面只是本地网络的音乐文件播放测试，目前没有对比http网络下载音乐的情况
没测试http的情况，直接测https，这个是URL填错时的日志
```
[WIFI] status=3 IP=10.241.6.150
[MAIN] System initialized
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[MEM] Before alloc | StackMinFree=4840 B | HeapFree=149156 B
[MEM] Decoder ready | StackMinFree=4060 B | HeapFree=117060 B
[NET] Start MP3 download
[APP] Playing
[PLAY] Prefill: 0 blocks
[ 46538][E][ssl_client.cpp:37] _handle_error(): [start_ssl_client():273]: (-80) UNKNOWN ERROR CODE (0050)
[ 46538][E][WiFiClientSecure.cpp:144] connect(): start_ssl_client: -80
[NET] HTTP=-1 length=-1
[AUDIO] Network source failed
[MEM] Decode finished | StackMinFree=4060 B | HeapFree=116008 B
[MEM] Cleanup finished | StackMinFree=4060 B | HeapFree=148104 B
[PLAY] Producer reported error
[PLAY] Tone failed
[AUDIO] EOF, ok=0, stack watermark=3784
[NET] EOF ok=0
[APP] IDLE
```
但是URL填对了还是一样报错
```
[WIFI] status=3 IP=10.241.6.150
[MAIN] System initialized
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start MP3 decode
[MEM] Before alloc | StackMinFree=4840 B | HeapFree=149284 B
[MEM] Decoder ready | StackMinFree=4060 B | HeapFree=117188 B
[NET] Start MP3 download
[APP] Playing
[PLAY] Prefill: 0 blocks
[AUDIO] Network source failed
[MEM] Decode finished | StackMinFree=4060 B | HeapFree=116612 B
[MEM] Cleanup finished | StackMinFree=4060 B | HeapFree=148700 B
[PLAY] Producer reported error
[PLAY] Tone failed
[AUDIO] EOF, ok=0, stack watermark=3832
[NET] EOF ok=0
[APP] IDLE
```
## 7. 思考题

1. 为什么要在 NET 与 AUDIO 之间增加 MP3 Ring Buffer，而非在 AUDIO 与 PLAY 间再放一份 PCM Ring Buffer？
我的回答
MP3 Ring Buffer 是为了缓解网络速度波动的问题，吸收一部分网络延迟，避免播放卡顿
PCM Ring Buffer 是第二层缓冲，提前存储一些音频数据，吸收解码器解码的速度波动，避免播放卡顿
2. 32 kbps MP3 和 16 kHz/16 bit/双声道 PCM，同样 16 KB 的有效数据分别能缓存多长时间？
我的回答
32kbps MP3 16KB就代表0.5s缓冲，双声道 PCM 的话，1s有 16k * 2 * 16 / 8 = 16*4 kb,16KB就只能缓冲0.25s
3. available()==0、连接断开、Content-Length 收满分别意味着什么？
我的回答
意味着网络音频文件传输完毕？
4. HTTP Content-Length 已收满，为什么 AUDIO、PLAY 不一定已经完成？
我的回答
因为后续播放流程，还有mp3解码、转换为PCM ring buffer块发送给DMA任务去播放
5. 网络故障为何需要两层 ERROR+EOF？如果 AUDIO 解码失败，为什么要 drain MP3 Ring Buffer？
我的回答
一层代表传输故障中断ERROR，一层代表音频传输正常结束EOF
因为有其他任务依赖这个 audio 解码的动作，不管是否成功完成解码，最终 audio 都要释放内存，让其他任务继续收尾执行后续动作
6. 如果下载速度时快时慢但长期平均大于 4 KB/s，如何减轻卡顿？长期低于 4 KB/s 又有什么不同？
我的回答
长期低速？不知道如何解决
7. 为什么 HTTPS 可能比 HTTP 更占内存？如何判断是 TLS 连接问题、网络供给不足、还是解码/任务调度瓶颈？
我的回答
因为https有一些中间机制要耗时间
程序日志可以打时间戳标记一下，是哪一个环节占用了较多的时间导致延迟卡顿
## 8. 验收与提交

- [ ] WiFi 连接、局域网 HTTP 200、Content-Length 与文件大小一致。
- [ ] 干跑解码帧数与阶段四相同。
- [ ] HTTP 连续播放，重复按键可再播放。
- [ ] 弱供给实验能理解双缓冲水位变化。
- [ ] 断线、错误 URL、HTTP 非 200 后能够回到 IDLE，再次触发。
- [ ] 若具有可用 HTTPS 测试服务器，完成证书验证和堆内存对比（没有则暂时保留 HTTP 验收）。
- [ ] 恢复 NET_TEST_DELAY_MS=0，确认 git status 无个人密码、私钥和不应公开的音频。

```bash
git add src include .gitignore
git commit -m "feat: stream HTTP MP3 through dual ring buffers"
git push origin main
```

注意先确认 include/net_config.h 已被忽略（git status --ignored 或 git check-ignore include/net_config.h）。不要强制添加该文件。

## 9. 参考与局限

- [Arduino ESP32 2.0.11 HTTPClient](https://github.com/espressif/arduino-esp32/tree/2.0.11/libraries/HTTPClient)
- [ESP-IDF FreeRTOS Ring Buffer](https://docs.espressif.com/projects/esp-idf/en/v4.4.2/esp32/api-reference/system/freertos_additions.html#ring-buffers)

代码基于当前 main 的阶段四实现编写，尚未在实物和你的 PlatformIO 工具链编译烧录。HTTPS 为进阶实验，需要用户自行提供正确 CA 与可控测试服务器。未实现任意 HTTP 流、取消、任务崩溃恢复或断点续播；当前用有限文件、超时与双层 EOF 做最小可验证架构。后续阶段六再引入麦克风录音与网络 ASR。
