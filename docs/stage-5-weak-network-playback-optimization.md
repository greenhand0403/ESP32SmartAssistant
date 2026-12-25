# ESP32 AI 语音助手重构 · 阶段五补充：HTTPS 与弱网播放优化

> 2026-12-25。基准：main 提交 [f7af38c](https://github.com/greenhand0403/ESP32SmartAssistant/commit/f7af38cafd15ef0e61a7edfefeb5010be6564ac1)。接续 [阶段五实验手册](stage-5-network-mp3-dual-ring-buffer.md)。由易到难，每完成一项便编译、烧录、记录日志；先保留原来可运行的版本。本手册只给出实验改动，不直接改应用源码。

## 0. 当前结论与实验路线

- 电脑 HTTP 5/10 完整下载，HTTPS 本次 10/10；两轮非交替测试，不能证明协议自身解决了断流。
- ESP32 当前小文件 HTTPS 三次均成功：60336 B、419 MP3 帧、241344 PCM 采样帧、15.08 s；GET 耗时 5304/4248/4331 ms，响应体耗时 10226/9714/9793 ms。NET 后半程受满 Ring 的背压影响，不能当作裸网络带宽。
- 1,102,032 B 文件的八次 HTTP 200 后立即失败，源码中 NET_MAX_FILE=512*1024 直接拒绝了该长度；不是 RAM 必须容纳整个文件。第一次请求没有 GET begin，另查 NTP/HTTP begin。
- 上电 WiFi reason=201/202 后又连接并取得 IP；未证明每次下载失败由该事件造成。
- 不增加任务栈、不换引脚、保持任务优先级 NET=4、AUDIO=5、PLAY=6、APP=3、INPUT=2，应用任务仍绑定 Core 1。保留合法 CA 验证，不使用 setInsecure()；真实网络密钥/URL 配置不提交。

| 步骤 | 修改位置 | 目标 |
| --- | --- | --- |
| 5.6 | net_task.cpp | 大文件长度限制、NTP 与错误日志 |
| 5.7 | net_task.cpp | 有限重试、准确判断能否重试 |
| 5.8 | audio_task.cpp | 按 MP3 完整帧补充数据，再做预缓冲 |
| 5.9 | play_task.cpp | 区分起播与播放中缺数据，实验性重新缓冲 |
| 5.10 | 全链路测试 | 弱网、正常 EOF、错误恢复、长文件与内存 |

## 1. 实验 5.6：先验证 HTTPS 大文件

### 1.1 分开请求错误与长度错误

在 src/net_task.cpp 顶部替换：

```cpp
static constexpr int NET_MAX_FILE = 8 * 1024 * 1024;
```

在 download_body() 内替换原来的合并判断：

```cpp
if (code != HTTP_CODE_OK)
{
    Serial.printf("[NET] HTTP request failed: %d\n", code);
    return false;
}
if (length <= 0)
{
    Serial.println("[NET] Invalid Content-Length");
    return false;
}
if (length > NET_MAX_FILE)
{
    Serial.printf("[NET] File too large: %d > %d\n", length, NET_MAX_FILE);
    return false;
}
```

8 MiB 是实验的业务上限，绝不 malloc(length)。目前 MP3 Ring=16×1024，有效载荷 16 KiB；PCM Ring=24×160×2×2，有效载荷 15 KiB；输入窗 4096 B。另有队列元数据、TLS、解码器、任务栈等内存开销。长度限制不代表物理 RAM 大小。

大文件必须仍满足固定测试格式。对自己有权使用的音频，可在电脑用以下命令检查：

```bash
ffprobe -v error -select_streams a:0 -show_entries stream=codec_name,sample_rate,channels,bit_rate -of default=noprint_wrappers=1 test-long.mp3
```

自检结果如下：
```
codec_name=mp3
sample_rate=16000
channels=1
bit_rate=32000
```

若需要，按原阶段四既有转码流程制成 16 kHz、mono、32 kbps CBR、无 ID3/Xing 的测试文件；不要直接把任意 44.1 kHz/双声道/VBR 音乐交给本阶段固定格式解码器。若 1,102,032 B 全部为无标签的 144 B 帧，预期 7653 帧、4,408,128 PCM 帧、275.508 s（仅在该格式确认后成立）。

### 1.2 NTP 不要每次播放都重新初始化

在 download_mp3() 之前新增：

```cpp
static bool ensure_clock()
{
    if (time(nullptr) >= 1700000000)
    {
        Serial.println("[NET] Clock already set");
        return true;
    }

    uint32_t start = millis();
    Serial.println("[NET] NTP begin");
    configTime(0, 0, "pool.ntp.org");
    while (time(nullptr) < 1700000000 &&
           millis() - start < 15000)
    {
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    bool ok = time(nullptr) >= 1700000000;
    Serial.printf("[NET] NTP ok=%d elapsed=%lu ms\n",
                  (int)ok, (unsigned long)(millis() - start));
    return ok;
}
```

将 download_mp3() 里原来的 configTime + while + if 整段替换为：

```cpp
if (!ensure_clock())
    return false;
```

让首次同步失败具有明确日志，已有可信时间时避免重复初始化同步。上述时间阈值只是判断 RTC 已设置的基础检查，不代表时钟绝对准确；TLS 仍使用 NET_ROOT_CA 验证服务端证书。不要因为证书/时间错误而关闭验证。

同时将 http.begin() 失败分支加上日志（不打印包含访问令牌的 URL）：

```cpp
if (!http.begin(client, NET_MP3_URL))
{
    Serial.println("[NET] HTTP begin failed");
    return false;
}
```

保留 http.end()。在 GET 之前/返回后可增加 ESP.getFreeHeap() 和 uxTaskGetStackHighWaterMark(NULL)；TLS 握手和 HTTP 头都在 GET 耗时中，不等于 TLS 握手时间。

### 1.3 验收

1. 用原 60336 B 文件 HTTPS 播放，确认帧数保持不变。
2. 再播放 1,102,032 B 文件，从 HTTP 200 后观察是否开始 rx 计数。若格式错误，先修测试文件，不立即修改解码器。
3. 完整播放需约四分半（若全文件为上述 32 kbps 格式）。若中途网络超时，应该回到 IDLE；观察 HeapFree 和 StackMinFree，而不是认为需要 1 MB RAM。
4. 小文件/大文件均保留成功和失败日志。后续实验先回到 60336 B 基准文件。

基本功能正常，日志太长了不贴出来了

## 2. 实验 5.7：起播前的有限重试

### 2.1 原理与边界

NET 任务当前对每次按键只尝试一个下载。改变为同一次会话最多 3 次尝试，只有**没有向 MP3 Ring 提交过有效数据**且错误属于可重试类型时才重试。读入临时 block 而尚未发送的字节可以丢弃；一旦送入 Ring，AUDIO 可能已经消费或播放，不能从文件起点拼接。

成功或最终失败时才发送终止标记，重试中不得发 ERROR/EOF。每次尝试重新创建 WiFiClientSecure/HTTPClient，原连接先 end。不要重试 404、无效长度、非 identity 编码或未能确定是暂时性故障的 TLS/证书错误。本实验保守地重试 -11、502/503/504、WiFi/NTP 超时、未完成的响应体断开/无数据超时；其他错误先保留日志，尤其 -1 不一定是暂时性故障。不实现 Range 或无限重试。

### 2.2 修改 NET 返回结果

在 net_task.cpp 顶部（在常量之后）增加：

```cpp
enum class NetResult { Ok, Retryable, Fatal };
static constexpr unsigned NET_MAX_ATTEMPTS = 3;
static constexpr uint32_t NET_RETRY_DELAY_MS = 500;

// 仅用于后面的可控故障注入，正常使用为 0。
static constexpr unsigned NET_TEST_FAIL_FIRST_ATTEMPTS = 0;
static constexpr size_t NET_TEST_FAIL_AFTER_BYTES = 0;
```

将 download_body() 的函数签名和返回值修改为：

```cpp
static NetResult download_body(HTTPClient &http, size_t &published)
```

保留原来的 collectHeaders、HTTP/1.1、setReuse(false)、GET、诊断日志、读取循环。将 5.6 的 code!=200 分支最后一句替换成：

```cpp
return (code == -11 || code == 502 || code == 503 || code == 504)
       ? NetResult::Retryable : NetResult::Fatal;
```

将其余 HTTP 响应校验（length<=0、length>NET_MAX_FILE、transfer/content encoding 非 identity、stream 为空）的 return false 都改为 return NetResult::Fatal，并保持各自日志。stream 为空也应加日志。

在原本的有效块发送处改为：

```cpp
if (block.bytes == MP3_BLOCK_BYTES || remaining == 0)
{
    send_mp3(block);
    published += block.bytes; // 已正式交给下游的数据
    block.bytes = 0;

    if (NET_TEST_FAIL_AFTER_BYTES != 0 &&
        published >= NET_TEST_FAIL_AFTER_BYTES)
    {
        Serial.println("[NET] Injected body failure");
        return NetResult::Retryable;
    }

    if (NET_TEST_DELAY_MS > 0)
        vTaskDelay(pdMS_TO_TICKS(NET_TEST_DELAY_MS));

    last_data = millis();
}
```

提前断开、NET_NO_DATA_MS 超时的 return false 改为 return NetResult::Retryable。正常收满的 return true 改为 return NetResult::Ok。其他逻辑不变。注意 published 统计的是提交给 Ring 的字节，不是 length-remaining，也不包含控制标记。

### 2.3 改写单次下载及重试循环

把 download_mp3() 改名并整体替换：

```cpp
static NetResult download_once(size_t &published)
{
    if (!ensure_wifi())
        return NetResult::Retryable;
    if (!ensure_clock())
        return NetResult::Retryable;

    WiFiClientSecure client;
    client.setCACert(NET_ROOT_CA);
    HTTPClient http;
    if (!http.begin(client, NET_MP3_URL))
    {
        Serial.println("[NET] HTTP begin failed");
        return NetResult::Fatal;
    }

    NetResult result = download_body(http, published);
    http.end();
    return result;
}
```

在 download_once() 后新增同名的 download_mp3()，用于调用方：

```cpp
static bool download_mp3()
{
    for (unsigned i = 1; i <= NET_MAX_ATTEMPTS; ++i)
    {
        size_t published = 0;
        Serial.printf("[NET] Attempt %u/%u\n", i, NET_MAX_ATTEMPTS);

        NetResult result;
        if (i <= NET_TEST_FAIL_FIRST_ATTEMPTS)
        {
            Serial.println("[NET] Injected start failure");
            result = NetResult::Retryable;
        }
        else
        {
            result = download_once(published);
        }

        if (result == NetResult::Ok)
            return true;

        Serial.printf("[NET] Attempt failed result=%d published=%u\n",
                      (int)result, (unsigned)published);

        if (result != NetResult::Retryable ||
            published != 0 || i == NET_MAX_ATTEMPTS)
            return false;

        vTaskDelay(pdMS_TO_TICKS(NET_RETRY_DELAY_MS));
    }
    return false;
}
```

net_task() 原来的 bool ok=download_mp3() 和 ERROR+EOF 逻辑保持不改。不要在重试过程中清空两个 Ring。

上述最多 3 次并不代表总起播时间固定：WiFi、NTP、TLS、GET 和接收超时会累加，背压也可能延长时间。本实验保证尝试次数有界，不宣称严格会话截止时间；后续应加入可取消和总时间预算。不要把重试用于已经输出 MP3 数据的会话。

### 2.4 分步验证

| 配置（每次仅改一个条件） | 预期 |
| --- | --- |
| 两个注入常量均为 0 | 正常 HTTPS 播放 |
| NET_TEST_FAIL_FIRST_ATTEMPTS=1 或 2 | 第 2 或 3 次真实下载，成功时只发一次 EOF |
| NET_TEST_FAIL_FIRST_ATTEMPTS=3 | 不发起真实 GET，最终 ERROR+EOF，APP 回 IDLE |
| NET_TEST_FAIL_FIRST_ATTEMPTS=0、NET_TEST_FAIL_AFTER_BYTES=4096 | 已提交 4 个 MP3 块后模拟失败，不允许重试，正常传播错误 |
| 恢复两个常量=0 | 连续按键能重新播放，无残留数据 |

真实 404/错误 URL 应正常失败而不是盲目重试。模拟的起播失败用于验证控制流程，不代表真实 TCP 超时已经解决。

## 3. 实验 5.8：按需补充 MP3 输入窗

### 3.1 理清“有多少字节”与“解码需要多少字节”

旧代码每次调用 source.fill(input, valid, 4096)，其 while 条件迫使输入窗填满或读取到 EOF 才返回。真实文件的 MP3 压缩帧并不是 4096 B。以本实验 MPEG-2 Layer III、16 kHz、32 kbps CBR 为例，帧长为 72000×32/16000 + padding = 144 或 145 B，输出 576 个单声道采样，对应 36 ms。

不能假定 MP3 网络块边界、PCM 块边界、DMA 块边界与压缩帧边界一致。也不能随意让解码器吃不完整帧并忽略错误，因为解码器内部状态可能变化。

### 3.2 只对固定测试格式识别完整帧

在 audio_task.cpp 的 decode_mp3() 前新增：

```cpp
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
    if ((h[3] >> 6) != 3)       // mono
        return 0;

    return 144 + ((h[2] >> 1) & 1); // padding
}
```

NetMp3Source::fill 原实现可复用：它的第三个参数实际是本次填充的目标有效字节数。为避免误会，可将形参 capacity 改名为 target，函数内同名引用一起修改；不要修改 pending/offset、ERROR 和 EOF 处理。仍保留 4096 B 实际分配容量。

在 decode_mp3() 的 while(1) 内，将原来的 source.fill(...)、if(valid==0) break 整段替换为：

```cpp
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
```

原 MP3FindSyncWord、MP3Decode、bytes_left 校验、memmove、PCM 打包、末块 flush、source.drain() 和双层 EOF 一律保留。

这版在不完整 MP3 帧时阻塞补充，而不是等待 4096 B 才开始解码，仍保留原 decoder 调用约定。需要通过实际库的 dry run 验证精确帧输入是否适用；如果 MP3Decode 报错或帧数不一致，恢复旧填充方式，再检查所用 Helix 解码器输入要求。不要跳过/忽略解码错误。也不支持 ID3/VBR/free-format 或其他采样率；不要用它误判任意 MP3 文件。

注意 NET 仍集满 1024 B 才发送，故存在最多 1023 B 暂存延时；本步先不改 NET 数据块尺寸或短块刷新策略。

### 3.3 验收按需解码

先 OUTPUT_PCM=false，以基准文件比较之前后的 419 MP3 帧、60336 B、241344 PCM 帧、15.08 s。再恢复 true，试听、观察 NET/AUDIO/PLAY 水位、剩余栈和堆。若小文件正确，再测格式一致的长文件。帧数、压缩字节和 PCM 采样帧必须保持一致；仅比较耗时不够。

### 3.4 预缓冲：在第一完整压缩帧之后开始计时

按需解码会更快起播，但也可能更早耗尽缓存，因此再单独增加起播门槛。不要启用旧 play_network_mp3() 中注释掉的请求后 5000 ms 预缓冲：HTTPS 首次握手可能就超过它。

在 audio_task.cpp 顶部新增：

```cpp
static constexpr UBaseType_t MP3_PREFILL_BLOCKS = 8; // 对照 0/8/12
static constexpr uint32_t MP3_PREFILL_WAIT_MS = 3000;
static_assert(MP3_PREFILL_BLOCKS <= MP3_RING_BLOCKS,
              "prefill exceeds ring capacity");
```

在上一步 decode_mp3() 新增代码的 valid<frame_bytes 检查之后、MP3FindSyncWord 之前插入：

```cpp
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
```

仅在起播前执行一次。此时 AUDIO 已持有第一完整帧及 pending 中的剩余字节，额外等待 MP3 Ring 积累 8 或 12 个块，分别约 2.048 s 或 3.072 s（满有效块时）。mp3_waiting_blocks() 也可能包含最后短块和 ERROR/EOF 标记，因此不是精确有效字节水位。短文件或失败时最多额外等 3 秒，然后继续读取终止标记，不永久等满。这个简化实现会额外增加短文件/失败的等待时间，正式版本应使用会话终止事件打断预缓冲。

网络供给速度低于 4 KB/s 时，预缓冲最终仍会耗尽。先保持 Ring 容量 16、其他参数不变，比较门槛 0/8/12。不要一开始就增加容量，也不要把门槛 12 当成 12 秒。

## 4. 实验 5.9：统计起播与播放中断，并增加简单重新缓冲

### 4.1 为什么 Receive timeouts 不能直接代表卡顿？

本次 HTTPS GET 耗时约 4~5 s，首次还可能进行 NTP，旧 PLAY 预缓冲仅等 500 ms。随后 PLAY 在 pcm_receive_block(10 ms) 等待音频，首个 PCM 尚未到达时的超时也计数。所以 986/404/420 不能直接理解为播放卡顿 9.86/4.04/4.20 秒。

拆为：
- startup_ms：从请求 AUDIO 到第一个有效 PCM 块成功写入 I2S 的时间（不是实际扬声器首样本时间）。
- startup_timeouts：第一次有效写入成功之前的 Ring 等待超时。
- mid_timeouts：第一次有效写入之后的 Ring 等待超时（可能包括等待 EOF）。
- starvation_events：一次连续超时段记一次，不是每个 10 ms 超时都记一次。DMA 仍可能有剩余数据，因此它不是精确的可听中断次数。
- rebuffer_wait_ms：重新缓冲主动等待时间。
- played_frames：实际成功提交有效 PCM 帧数，不含静音尾。

### 4.2 用以下函数整体替换 play_stream()（其余 PLAY 实现不改）

首先使用 ENABLE_REBUFFER=false，建立新的统计基线；然后切换 true 做对照。保留原 6 块/500 ms PCM 初始预缓冲、I2S write_pcm()、错误后排空、静音尾。

```cpp
static constexpr bool ENABLE_REBUFFER = false;
static constexpr UBaseType_t PCM_RESUME_BLOCKS = 12;
static constexpr uint32_t PCM_RESUME_WAIT_MS = 300;
static_assert(PCM_RESUME_BLOCKS <= PCM_RING_BLOCKS,
              "resume exceeds ring capacity");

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
```

在实际已经有 PCM 提交后，如果 Ring 接收超时，PLAY 标记 starving，下一有效块到来时才等待积累 12 块（约 120 ms），最多额外等 300 ms。高优先级 PLAY 在等待期间必须 vTaskDelay(1)，让 AUDIO/NET 生产数据。局部 block 是 memcpy 后数据，不持有 Ring item。EOF 或 ERROR 先于等待恢复逻辑处理，短尾不会永久等待。

这是简化版 rebuffer，不是无缝修复：等待会引入主动静音或延长中断，但可减少频繁走走停停；PCM 缓冲只有 240 ms，主要抗秒级停顿仍需 MP3 预缓冲。I2S 仍连续运行并使用原 DMA 自动清零配置，不主动清空正在播放的有效数据。将来可以引入真正的 BUFFERING/PLAYING 状态、低/高水位滞回、会话取消和 Range 恢复。当前 APP 仍只用原有 PLAYING/IDLE 状态。

## 5. 实验 5.10：可复现的测试与验收

### 5.1 控制变量

| 测试 | 条件 | 观察 |
| --- | --- | --- |
| 基准 | HTTPS 60336 B, NET_TEST_DELAY_MS=0，关闭故障注入 | 419/241344 帧，APP 回 IDLE |
| 网络重试 | 注入 1/2/3 次起播失败 | 次数有界，只有一次会话结束标记 |
| 中途失败 | 注入已提交 4096 B 后失败 | 不能从头拼接，ERROR+EOF 回 IDLE |
| MP3 预缓冲 | 0/8/12，PCM_RESUME_BLOCKS=12 不变 | 记录起播时间、中途饥饿次数 |
| 人为较慢供给 | NET_TEST_DELAY_MS=100/256/400，每次仅改一个 | 长期低于消费速度后最终耗尽 |
| 重新缓冲 | ENABLE_REBUFFER=false/true，固定其他条件 | 比较暂停频率、总时长、听感和帧数 |
| 长文件 | 已核实 16 kHz/mono/32 kbps CBR | NET rx 持续推进，不随总文件增大 RAM |
| 短文件及错误 URL | 小于预缓冲门槛 / 404 | 仍能结束，不能无限等水位 |
| TLS | 正确 CA 与错误 CA（本地实验配置） | 错误应失败并回 IDLE，不使用 setInsecure() |

为了模拟有限网络停顿，可在 net_task.cpp 完整块发送后、last_data=millis() 前，临时加入：

```cpp
// 只注入一次且位置准确（基准文件 1024 B 固定块）
if (published == 20 * MP3_BLOCK_BYTES)
{
    Serial.println("[NET] Inject 1500 ms supply gap");
    vTaskDelay(pdMS_TO_TICKS(1500));
}
```

这个位置会在同一文件累计提交 20480 B 时暂停 NET 供给一次；它不是 TCP 断网，且 last_data 在人为停顿后重置以免误报服务器超时。比较 1500/3000 ms 与预缓冲门槛；实际水位取决于调度与下游消费，容量不是保证。完成后删除注入代码。

### 5.2 记录表

每组建议 3~5 次，条件相同，记录失败而不强求网络始终成功。

| 序号 | HTTPS GET ms | NET 完成/字节 | 最大 gap ms | 起播 ms | mid timeouts | starvation events | rebuffer ms | 实际帧数 | 堆/栈 | 听感/结果 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | | | | | | | | | | |
| 2 | | | | | | | | | | |

### 5.3 验收

- [ ] 文件长度上限和真实响应体长度分开；大文件不再因 512 KiB 限制失败。
- [ ] 时间/TLS/HTTP/响应体各阶段失败日志可区分。
- [ ] 小文件完整成功时 60336 B、419 MP3 帧、241344 PCM 帧不变。
- [ ] 起播前失败可有限重试，提交有效块后失败不拼接。
- [ ] ERROR+EOF/正常 EOF 各自可靠，APP 最终 IDLE，并能再次请求。
- [ ] 能解释 startup_timeouts 和 mid_timeouts 的区别，能用控制变量比较预缓冲/重新缓冲。
- [ ] 长文件有正常传输进度、正确帧数（或明确网络失败），无栈溢出/重启；不要求当前网络 100% 成功。
- [ ] 恢复 NET_TEST_DELAY_MS、两种故障注入常量为 0，移除人为供给暂停。OUTPUT_PCM=true。根据听感选择 prefill/rebuffer，而非盲目启用。
- [ ] 保留本地 NET_ROOT_CA/网络配置安全，确认 git status 不含私密凭据或未经授权音频。

完成本阶段后即可进入阶段六的录音和语音识别，不必等待不受控制的公网完全稳定。Range 中途恢复、完整下载到 SPIFFS 的离线播放模式、通用 MP3 parser、取消流程和完整会话截止时间是后续独立实验。


### 5.4 本轮实验记录（基准提交 1c89a2c）

用户已完成起播前重试、按帧补窗、小文件预缓冲及 PLAY 新统计。最新源码 NET_MAX_ATTEMPTS=3（含首次，总共至多重试两次）、两个故障注入常量=0、NET_TEST_DELAY_MS=0、OUTPUT_PCM=true、MP3_PREFILL_BLOCKS=8、ENABLE_REBUFFER=true、PCM_RESUME_BLOCKS=12、PCM_RESUME_WAIT_MS=300。

| 指标 | Rebuffer=false | Rebuffer=true |
| --- | ---: | ---: |
| NTP | 4001 ms | Clock already set |
| HTTPS GET | 4651 ms | 4180 ms |
| MP3 预缓冲 | 8 块 / 653 ms | 9 块 / 647 ms |
| 第一个 PCM 提交 | 9339 ms | 4857 ms |
| startup_timeouts | 883 | 435 |
| mid_timeouts | 0 | 0 |
| starvation_events | 0 | 0 |
| rebuffer_ms | 0 | 0 |
| NET 完成 | 60336 B / 11068 ms | 60336 B / 11067 ms |
| 最大观测 gap | 1029 ms | 398 ms |
| 提交 PCM 帧 | 241344 | 241344 |

两次正常播放都没有观测到中途 PCM 接收超时；第二次起播更快主要是系统时钟已经同步、GET 耗时更短，而不是重新缓冲带来的改善。由于 starving 分支没有触发，ENABLE_REBUFFER=true 只是验证开启不破坏正常播放，尚不能证明重新缓冲减少实际卡顿。用户暂略过部分综合对照；不把未测试的项目勾为通过。如果之后需要验证该分支，可固定预缓冲门槛，按 5.1 的有限暂停注入（必要时加长至超过当前实际储备、但保持在模型可控范围内），观察 Starvation/Rebuffer 日志、帧数和听感；完成后恢复正常配置。最新版按帧解码的长文件完整播放此前亦尚待验证。现阶段可以保留这些进阶验收待后续测试，不阻塞录音方向的学习。

## 6. 思考题（实验后回答）

1. 为什么 1 MB 的 MP3 可以在只有几百 KB RAM 的 ESP32 上流式播放？NET_MAX_FILE 和 MP3 Ring 容量有何区别？
因为并不是将1MB的文件直接搬到RAM里面部分的，而是通过MP3 Ring Buffer 每次缓冲1个block的大小大概是4096B放到RAM里面播放

**参考解答：** 你的流式处理思路正确，但要区分三个容量。`MP3_BLOCK_BYTES=1024` 是 NET 每次提交的压缩数据块，`MP3_RING_BLOCKS=16` 是 Ring 的块数（有效载荷最多 16 KiB），`MP3_INPUT_BYTES=4096` 是 AUDIO 分配的解码输入窗口容量，不是网络块大小；按需解码时只补足当前帧（本测试约 144 B）。`NET_MAX_FILE=8*1024*1024` 是允许接受的 HTTP 文件长度上限，不是分配的 RAM。NET、AUDIO、PLAY 边生产边消费，满缓冲产生背压，内存循环使用；文件增长主要增加传输和播放时长，而不是等比例增大缓冲。另有 TLS、解码器、栈及元数据开销。


2. 为什么 HTTPS 的 GET 可能花费 4~5 秒，却不代表响应体供给速度很低？为何不需要每次调用 configTime？
GET请求头可能花费4~5秒，是因为中间有一些网络时间同步NTP、TLS/证书检验等操作
configTime只要连接WiFi后同步一次就行了，后续可以在芯片内部自动计算时间？

**参考解答：** 大方向对。注意在本项目中 NTP 是 `ensure_clock()` 内、GET 计时之前执行，不包含在 GET elapsed 中。`http.GET()` 的耗时包含连接建立（可能含 DNS/TCP/TLS 握手与证书验证）、发请求和接收/解析响应头等步骤，不能当作 TLS 单独耗时或响应体平均速度。响应体从 GET 成功后的读取循环计时，且受 Ring 背压影响。`configTime()` 设置 SNTP 时间同步，系统时钟同步成功后由 ESP32 继续计时，SNTP 也可按配置进行后续校时；同一上电会话中不必每次播放都重新初始化。`ensure_clock()` 用时间戳阈值做基本检查，并非精确时间校验；复位或时钟无效时重新同步。本次第二次播放的 `Clock already set` 验证了该分支。仍保留证书验证。


3. received 和 published 有何区别？若接收 1500 B 但只发送 1024 B，能否直接重试从 0 下载？为什么？
不知道有啥区别。不能重试从0下载，因为中间还有一部分数据没有取出吧

**参考解答：** `received`（现源码为 `length-remaining`，日志 rx）是 NET 已经从 HTTP 连接读出的有效响应体字节；`published` 是 `send_mp3(block)` 成功返回后，正式交给 MP3 Ring 的字节数。假设 received=1500，published=1024，则 476 B 尚在 NET 的临时 block，另外 1024 B 已交给下游，可能已被 AUDIO 解码甚至 PLAY 播放，不能假定仍在 Ring 中。真正不能从 0 重试的原因是已经提交的 1024 B 无法简单撤回，会重复数据并破坏连续 MP3 帧/解码状态。反之 published=0 时，即使接收了一部分，仍可丢弃当前临时 block，关闭旧连接后重新请求完整文件。对应 `download_body()` 的 remaining、block.bytes、published 和 `download_mp3()` 的 `published != 0` 判断。恢复中途传输需要额外的 Range + 内容一致性/偏移校验，或完全结束当前会话再重新开始。


4. 为什么重试过程中不能给 AUDIO 发送 EOF？如果 APP 收到播放失败后，旧会话数据仍在 Ring 中会怎样？
如果发EOF就代表传输结束了，而重试有可能是音频播放断在中间
收到播放失败后，旧会话数据仍在Ring中会被抛弃吧？

**参考解答：** 第一部分正确，但旧数据不会因 APP 变为 IDLE 而自动清除。EOF 标记当前 FIFO 会话结束，AUDIO 读到 EOF 后释放解码器、向 PLAY 传递结束标记；重试中的暂时失败不应发 EOF，否则后续成功的尝试会变成无人消费的旧会话数据。最终失败才发 ERROR+EOF。AUDIO 的 `source.drain()` 即使提前解码失败也继续接收直至 MP3 EOF，否则 NET 可能卡在满 Ring 的 send_mp3；PLAY 的 `play_stream()` 遇 ERROR 将 ok=false 并继续消费到 PCM EOF，而不是立即退出。最后才报告 APP 失败。如果残留旧会话块，下一次播放可能混入旧数据或错误标记，出现重复、解码错误、任务阻塞。当前设计由消费者按 FIFO 排空；不能随意清空正在被另一任务访问的 Ring。


5. 为什么原来的 4096 B 补窗策略会在仍有可解码数据时阻塞？按帧补窗仍有哪些网络延迟来源？
不清楚，你来解释

**参考解答：** 原 `source.fill(input, valid, MP3_INPUT_BYTES)` 在 `valid<4096 && !eof` 时阻塞补数据。以 144 B 压缩帧为例，填满 4096 B 解一帧后还剩约 3952 B，本可解码多帧，但旧逻辑会再次等待 144 B 以补满窗口。如果网络暂停，已有大量有效字节仍无法继续消耗。新实现先 `fill(..., 4)` 读帧头，按 `test_mp3_frame_bytes()` 计算 144 或 145 B，再 `fill(..., frame_bytes)`，完整帧到齐即可交给 MP3Decode；`pending` 和 `offset` 保留已出 Ring 但尚未复制的字节，压缩帧不必与网络块对齐。按帧补窗仍有网络断流、TLS、NET 凑满 1024 B 才提交（最多 1023 B 暂留）、等待第一完整帧和任务调度等延迟。需要验证解码库对准确帧长的支持；当前测试文件已验证，不代表任意 MP3 均支持。


6. 为什么 MP3 Prefill 从收到第一帧再计时？为什么短文件不能永久等满 12 个块？
不知道。

**参考解答：** 在 `decode_mp3()` 中，先取得第一完整压缩帧，再在 `mp3_frames==0` 时启动 3000 ms 的 MP3 prefill。这样 DNS/TCP/TLS/NTP、GET 以及第一帧到达之前的等待不会用掉预缓冲的计时额度。此时已经有可解码数据，额外积累 8 或 12 个 Ring 块（约 2.048/3.072 s 满有效载荷），增加起播时储备。若短文件只有几个块，NET 发 EOF 后不再产生数据，达到 12 块永远不可能；若失败则也可能只有 ERROR/EOF。门槛必须有有限等待（当前 3000 ms），到期继续读，确保读到 EOF/ERROR 后正常收尾。`mp3_waiting_blocks()` 是瞬时块数，可能略高于门槛、含控制或短块，不等于有效字节数；本次 prefill=9 是跨任务采样时生产者继续填充的正常现象。正式版本可用终止事件提前解除等待。


7. 为什么 PLAY 接收超时 10 ms 不一定意味着扬声器卡顿 10 ms？startup_timeouts 与 mid_timeouts 有何区别？
不知道。

**参考解答：** `pcm_receive_block(..., pdMS_TO_TICKS(10))` 返回失败仅说明 10 ms 等待窗口中没有取得一个 PCM 块；I2S DMA 可能仍有缓冲数据（理论最大约 64 ms），扬声器不一定立即缺样本。`startup_timeouts` 在第一块有效 PCM 成功提交前累计，是等待 NTP/GET/预缓冲等的信号；`mid_timeouts` 则在已起播后累计，可能包含等待 EOF；`starvation_events` 将连续的超时归为一次饥饿段，而不是每次 10 ms 都计作一次可听卡顿；`rebuffer_ms` 仅统计启用重新缓冲后主动等待 PCM 水位的时间。来自 `play_stream()` 的 started/starving 状态和 write_pcm() 返回值。不能用 timeout 数量×10 ms 直接计算听感卡顿时间或实际 I2S 欠载次数；精确评估需 I2S/DMA 事件或音频输出测量。


8. 如果网络平均供给仅 2.5 KB/s，增大缓冲能否永久实现实时播放？有哪些替代设计？
增大缓冲并不能保证实时播放，缓冲起到的作用是有限的

**参考解答：** 正确。32 kbps MP3 消耗 4 KB/s，而供给 2.5 KB/s，平均每秒少 1.5 KB。若只有满 16 KiB 的 MP3 Ring 储备，理想情况下约 16384/1500=10.92 s 后耗尽（不计其他缓冲、瞬时波动）。扩大缓冲只是推迟耗尽；可降低源音频码率至可持续吞吐以下并预留余量（相应修改固定测试格式解码校验）、改善网络、提前将整个有限文件下载至外部存储后播放，或采用暂停/重新缓冲等允许延时的模式。HTTP 重试与 Range 恢复可以处理连接失败，但不能凭空提高平均吞吐。


本手册依据 f7af38c 的实际源码与用户提交日志编写，代码片段尚未在实际 PlatformIO/ESP32 上编译烧录；精确帧解码兼容性和重新缓冲收益需要按上述实验验证，不承诺消除网络断流。
