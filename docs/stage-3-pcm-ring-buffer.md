# ESP32 AI 语音助手重构 · 阶段三：PCM Ring Buffer 与多任务协作

> 目标：将阶段二 play_task 内部的正弦波生成移到独立 audio_task，通过 ESP-IDF FreeRTOS Ring Buffer 串联生产者与消费者；亲自观察缓冲区满、空、任务阻塞、供给抖动和预缓冲。暂不引入 MP3、WiFi 或第三方音频库。

## 0. 基于已验证的阶段二

当前 main 分支已完成按键触发、任务通知、I2S TX、播放完成事件以及 APP 状态机。

- 平台保持 espressif32@6.4.0、Arduino Core 2.0.11、esp32dev。
- I2S_NUM_1，BCLK=27、LRC=26、DOUT=25；这些是旧项目和当前仓库中已验证的播放配置，不改动。
- APP 优先级 3，INPUT 2，PLAY 6；本阶段新增 AUDIO 优先级 5，均绑定 Core 1。
- 使用 main 分支继续完成实验，不创建新分支。
- 阶段二音量较小，本阶段可将测试波形幅值设为 4000；若太响就调回 2000。先保持硬件不变。

## 1. 数据流与控制流

```text
控制流：
INPUT --按键事件--> APP --play_request_tone()--> PLAY
                       ▲                          │
                       │                          │ audio_request_tone()
                       └-- PLAY_FINISHED/FAILED --┤
                                                  ▼
                                                AUDIO

数据流：
AUDIO (优先级 5) --> PCM Ring Buffer --> PLAY (优先级 6)
  生成 PCM           12 个数据块           读取 PCM
                                            │ i2s_write()
                                            ▼
                                     DMA TX Buffer --> I2S --> MAX98357A
```

这里保留 APP 现有的 play_request_tone() 接口。PLAY 收到启动通知，再通知 AUDIO 生成本次测试音。这样可以确保每次只有一个生产者和一个消费者，APP 不必自己启动两个任务、同步两者的起始时刻。

未来 AUDIO 负责解码，PLAY 只负责输出；以后再替换 AUDIO 的输入源。APP 仍只管理业务状态。

## 2. 实验 3.1：理解并创建 PCM Ring Buffer

### 2.1 为什么共享数组不够？

假设 uint8_t buffer[7680] 是共享内存，生产者写入，消费者读取。还必须追踪写指针、读指针、可用数据长度，处理回绕、空满、并发以及唤醒。仅声明全局数组或 volatile 变量都不能解决这些问题。

ESP-IDF 提供的 freertos/ringbuf.h 已实现这些机制。我们本次选用 No-Split（单个数据块始终连续存放），未来 MP3 字节流可以另行使用 Byte Buffer。控制事件继续用 Queue。

| 通信机制 | 本项目用途 |
| --- | --- |
| Queue | APP 事件 |
| Task Notification | PLAY / AUDIO 启动 |
| Ring Buffer | PCM 数据块 |
| I2S DMA Buffer | 外设按固定采样时钟消费 PCM |

Ring Buffer 不是 DMA Buffer，也不是额外的 PCM 编码。它只是在任务之间传递音频。

### 2.2 计算容量

沿用阶段二的 16 kHz、16 bit、双声道（两个声道填相同采样值）。

- 每帧 2 声道 × 2 B = 4 B。
- 每秒 16,000 × 4 = 64,000 B。
- 每个 PCM 数据块 160 帧 = 640 B，对应 10 ms。
- 12 个数据块的纯音频载荷 = 7,680 B，对应 120 ms。
- DMA 仍是 8 × 128 帧，对应理论 64 ms，不改变配置。

Ring Buffer No-Split 还需存储每块的帧数、内部头部及对齐开销，实际内存大于 7680 B。120 ms 是纯 PCM 的最大预存时长，不代表系统的固定延迟，也不包括尚在消费者局部数组或 DMA 中的数据。

### 2.3 新建 include/pcm_buffer.h

```cpp
#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

constexpr uint32_t PCM_SAMPLE_RATE = 16000;
constexpr uint32_t PCM_CHANNELS = 2;
constexpr uint32_t PCM_BLOCK_FRAMES = 160;
constexpr uint32_t PCM_RING_BLOCKS = 12;

struct PcmBlock
{
    uint16_t frames; // 0 表示 EOF（本次音频数据结束）
    int16_t samples[PCM_BLOCK_FRAMES * PCM_CHANNELS];
};

bool pcm_buffer_init();
bool pcm_send_block(const PcmBlock &block, TickType_t wait);
bool pcm_receive_block(PcmBlock &block, TickType_t wait);
UBaseType_t pcm_waiting_blocks();
```

帧数单独存放，后面可支持不足 160 帧的末块。EOF 是一条有顺序的数据流标记，不是 PCM 采样值，也不能拿 EOF 元数据直接给功放播放。

### 2.4 新建 src/pcm_buffer.cpp

```cpp
#include "pcm_buffer.h"
#include "freertos/ringbuf.h"
#include <string.h>

static RingbufHandle_t pcm_ring = NULL;

bool pcm_buffer_init()
{
    pcm_ring = xRingbufferCreateNoSplit(
        sizeof(PcmBlock), PCM_RING_BLOCKS);

    return pcm_ring != NULL;
}

bool pcm_send_block(const PcmBlock &block, TickType_t wait)
{
    // Send 将结构体内容复制到 Ring Buffer。
    return xRingbufferSend(pcm_ring, &block,
                           sizeof(block), wait) == pdTRUE;
}

bool pcm_receive_block(PcmBlock &block, TickType_t wait)
{
    size_t size = 0;
    void *item = xRingbufferReceive(pcm_ring, &size, wait);
    if (item == NULL)
        return false;

    bool ok = size == sizeof(PcmBlock);
    if (ok)
        memcpy(&block, item, sizeof(block));

    // Receive 返回的是缓冲区内部地址，必须归还。
    // 这里复制到调用者的局部数组后就释放，避免持有期间占用空间。
    vRingbufferReturnItem(pcm_ring, item);
    return ok;
}

UBaseType_t pcm_waiting_blocks()
{
    UBaseType_t count = 0;
    vRingbufferGetInfo(pcm_ring, NULL, NULL, NULL, NULL, &count);
    return count;
}
```

本阶段同步用 Ring Buffer 自身的阻塞及唤醒机制，不需要自己再实现读写指针、互斥锁或计数信号量。pcm_waiting_blocks() 是瞬时快照，可能马上被其他任务改变；不拿这个数值做并发安全保证。

注意：若没有调用 vRingbufferReturnItem()，即使 Receive 已成功，环形缓冲区相应空间也不能被重用。现在采用一次接收复制的简单方案，后面有性能需求才讨论零拷贝。

### 2.5 可选小测试：先不创建 AUDIO 任务

在 main.cpp 增加 #include "pcm_buffer.h"，在 setup() 的 APP 初始化之前调用：

```cpp
if (!pcm_buffer_init())
{
    Serial.println("[MAIN] PCM buffer init failed");
    return;
}
```

为了验证 FIFO，紧接着临时加入：

```cpp
PcmBlock a = {};
PcmBlock b = {};
a.frames = b.frames = 1;
a.samples[0] = 111;
b.samples[0] = 222;
pcm_send_block(a, 0);
pcm_send_block(b, 0);
Serial.printf("Waiting: %u\n", (unsigned)pcm_waiting_blocks());
if (pcm_receive_block(a, 0))
    Serial.println(a.samples[0]);
if (pcm_receive_block(b, 0))
    Serial.println(b.samples[0]);
Serial.printf("Waiting: %u\n", (unsigned)pcm_waiting_blocks());
```

预期 2、111、222、0。这里没有把样本送给喇叭，只验证先入先出与归还机制。通过后删除临时测试代码，保留 pcm_buffer_init()。

## 3. 实验 3.2：新增 AUDIO 生产任务

### 3.1 新建 include/audio_task.h

```cpp
#pragma once

bool audio_task_init();
bool audio_request_tone();
```

### 3.2 新建 src/audio_task.cpp

```cpp
#include "audio_task.h"
#include "pcm_buffer.h"
#include <Arduino.h>
#include <math.h>
#include "freertos/task.h"

static TaskHandle_t audio_handle = NULL;
static constexpr float TONE_HZ = 400.0f;
static constexpr float AMPLITUDE = 4000.0f;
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
        audio_task, "AUDIO", 4096, NULL, 5, &audio_handle, 1
    ) == pdPASS;
}

bool audio_request_tone()
{
    if (audio_handle == NULL)
        return false;

    xTaskNotifyGive(audio_handle);
    return true;
}
```

send crossed tick 统计一次发送前后是否跨过 RTOS Tick，用来粗略观察发送等待/抢占现象；它不是精确的满缓冲阻塞次数。后面会使用缓冲水位进行交叉验证。

注意：三秒 PCM 共 192,000 B，内存中只需要存 12 块，不需要一次性分配 192 KB 数组。这就是流式处理。

### 3.3 为什么 AUDIO 任务不用固定每 10 ms 生成一次？

AUDIO 应在有空间时尽快填充，一旦缓冲满，pcm_send_block() 会阻塞，直到消费者释放空间。这样生产速度自然受下游消费能力约束，称为背压（backpressure）。

如果强行延时 10 ms，再额外计算样本、调度、发送，实际上每块生产可能超过 10 ms，长期就会缺数据。

## 4. 实验 3.3：让 PLAY 只消费 PCM + DMA

### 4.1 修改 src/play_task.cpp 的头文件与常量

新增：

```cpp
#include "pcm_buffer.h"
#include "audio_task.h"
```

删除 TONE_HZ、AMPLITUDE、BLOCK_FRAMES 这些不再属于播放任务的常量。将 SAMPLE_RATE 定义改为：

```cpp
static constexpr uint32_t SAMPLE_RATE = PCM_SAMPLE_RATE;
```

保留原 I2S 引脚、speaker_init()、write_pcm()、play_task_init()、play_request_tone()，DMA_COUNT=8、DMA_FRAMES=128 都不改变。

### 4.2 替换原来的 play_tone()

仅将原来生成正弦波的 play_tone() 函数替换成下面的函数；其他函数不需要整文件重写。

```cpp
static bool play_stream()
{
    if (!audio_request_tone())
        return false;

    PcmBlock block = {};
    int16_t silence[PCM_BLOCK_FRAMES * PCM_CHANNELS] = {};
    bool ok = true;
    uint32_t consumed_frames = 0;
    uint32_t last_log = millis();

    while (1)
    {
        if (!pcm_receive_block(block, portMAX_DELAY))
            continue;

        if (block.frames == 0)
            break; // 到达 EOF，而不是检测队列为空

        if (block.frames > PCM_BLOCK_FRAMES)
        {
            ok = false;
            continue;
        }

        if (ok)
        {
            size_t bytes = block.frames * PCM_CHANNELS * sizeof(int16_t);
            if (!write_pcm(block.samples, bytes))
                ok = false;
            else
                consumed_frames += block.frames;
        }

        if (millis() - last_log >= 500)
        {
            last_log = millis();
            Serial.printf("[PLAY] Ring waiting: %u blocks\n",
                          (unsigned)pcm_waiting_blocks());
        }
    }

    // 即使 I2S 写入异常，也读完剩余数据直至 EOF，避免生产者
    // 永远卡在满缓冲区；返回失败后由外层清空 DMA、报告 APP。
    if (!ok)
        return false;

    // 沿用阶段二的 80 ms 静音尾，等待有效音频离开 DMA。
    for (int i = 0; i < 8; ++i)
    {
        if (!write_pcm(silence, sizeof(silence)))
            return false;
    }

    Serial.printf("[PLAY] Played frames: %u\n",
                  (unsigned)consumed_frames);
    return true;
}
```

在 play_task() 内找到：

```cpp
bool ok = play_tone();
```

改为：

```cpp
bool ok = play_stream();
```

保留原来的 ulTaskNotifyTake、错误清理以及 EVENT_PLAY_FINISHED / EVENT_PLAY_FAILED 反馈。

### 4.3 修改 main.cpp 初始化顺序

增加头文件：

```cpp
#include "pcm_buffer.h"
#include "audio_task.h"
```

如果之前已经在实验 3.1 中添加 PCM buffer 初始化，不要重复创建。最终 setup() 依次执行：

1. Serial.begin(115200)
2. pcm_buffer_init()
3. app_task_init()
4. audio_task_init()
5. play_task_init()
6. input_task_init()

每一步继续保留原先的失败检查；在 play_task_init() 前加入：

```cpp
if (!audio_task_init())
{
    Serial.println("[MAIN] AUDIO init failed");
    return;
}
```

input_task 和 app_task 的实现都不需要修改。APP 仍然通过 play_request_tone() 发起一次播放。

### 4.4 验证

预期按键一次播放约三秒 400 Hz 的声音，然后回到 IDLE，允许再次触发。

```text
[INPUT] Button pressed
[PLAY] Start tone
[AUDIO] Start PCM
[APP] Playing
[PLAY] Ring waiting: ... blocks
[AUDIO] Produced EOF, send crossed tick: ...
[PLAY] Played frames: 48000
[PLAY] Finish tone
[APP] IDLE
```

由于任务优先级不同，日志先后顺序可以变化。AUDIO 发布 EOF 只表示生产结束；PLAY 需要消费完全部 PCM，再写入静音尾，才报告播放结束。水位日志不包括已经复制到消费者局部变量或 DMA 中的数据。

如果只播放出一小段、再次按键却无响应，优先检查 EOF 是否发送/接收、每次 Receive 后是否 ReturnItem、以及 APP 的完成事件是否送达。

## 5. 实验 3.4：模拟弱供给与观察水位

### 5.1 观察自然背压

PRODUCER_DELAY_MS=0 时，生产者计算正弦波通常远快于 I2S 真实输出。PLAY 在 DMA 满时阻塞，AUDIO 趁机继续生成，Ring Buffer 逐渐填满。满后 AUDIO 也会阻塞，两个任务都不忙等。

```text
AUDIO 生成 -> SEND 满时阻塞 -> PLAY 取出后释放 -> AUDIO 唤醒
PLAY 读取 -> RECEIVE 空时阻塞 -> AUDIO 写入 -> PLAY 唤醒
```

查看 [PLAY] Ring waiting 的值和 AUDIO 的发送等待统计。不要求每次水位完全相同。

### 5.2 模拟生产耗时

建议每次只改 src/audio_task.cpp 内的 PRODUCER_DELAY_MS，其他配置保持一致：

| 额外延时 | 理论供给情况 | 预期 |
| --- | --- | --- |
| 0 ms | 有空间就生产 | 正常连续播放 |
| 5 ms | 理论上仍可快于 10 ms/块的消耗 | 多数情况连续 |
| 10 ms | 理论上接近消耗速度，尚未计入生成及调度开销 | 水位偏低，可能有波动 |
| 20 ms | 每 20 ms 约生产 10 ms 音频 | 长期供给不足，出现断续 |

实际延时受 RTOS Tick 量化及调度影响，应结合听感和时间日志判断。

在 20 ms 实验中，播完同样三秒的有效 PCM 可能需要更长的墙钟时间，因为欠载时 DMA 会输出静音（阶段二设置 tx_desc_auto_clear=true）。不要把更长的播放时间误认为音频内容变长。

### 5.3 增加空缓冲统计（可选）

将 play_stream() 中的阻塞接收改为有限等待并在超时后继续等待，不主动输送额外音频：

在 while 循环之前定义：

```cpp
uint32_t receive_timeouts = 0;
```

原接收代码替换为：

```cpp
if (!pcm_receive_block(block, pdMS_TO_TICKS(10)))
{
    ++receive_timeouts;
    continue;
}
```

在 EOF 后统计：

```cpp
Serial.printf("[PLAY] Receive timeouts: %u\n",
              (unsigned)receive_timeouts);
```

这个计数表示 Ring Buffer 在接收等待期间未能供应数据，不等于 DMA 实际欠载次数。DMA 中可能还有缓存，短暂空缓冲不一定能听见。日志只在一次播放结束时打印，避免串口输出干扰实时任务。

### 5.4 起播预缓冲

目前 AUDIO 一产生数据，PLAY 就可以开始消费。模拟启动抖动时，可以尝试先积攒 6 个 PCM 块（约 60 ms）再起播。

在 play_stream() 中，audio_request_tone() 成功之后、进入接收循环之前，加入：

```cpp
const UBaseType_t prefill = 6;
uint32_t start = millis();
while (pcm_waiting_blocks() < prefill &&
       millis() - start < 500)
{
    vTaskDelay(1); // 让 AUDIO 执行，绝不能在高优先级任务中忙等
}
Serial.printf("[PLAY] Prefill: %u blocks\n",
              (unsigned)pcm_waiting_blocks());
```

仅用于固定三秒测试音；prefill 必须小于等于 Ring Buffer 容量。这里设置 500 ms 起播等待上限，防止短流或不够数据时永远等待。后续真正的流式播放器可以用专用事件或水位策略实现非轮询的起播管理。

测试 0 ms 与 20 ms producer delay。预缓冲能吸收短期供给波动，但无法改变长期平均生产速度。

### 5.5 改变 Ring Buffer 容量

将 pcm_buffer.h 的 PCM_RING_BLOCKS 从 12 改为 24，重新编译；理论音频缓存从 120 ms 增加到 240 ms。测试结束恢复 12，保持 DMA 参数不变。

记录三组条件：

| 测试 | PCM Ring Buffer | Producer Delay | 听感 | 水位 / 超时 |
| --- | --- | --- | --- | --- |
| A | 12块 | 0 ms | 自测 | 自测 |
| B | 12块 | 20 ms | 自测 | 自测 |
| C | 24块 | 20 ms | 自测 | 自测 |

观察：如果起播门槛没有相应增加，且生产速度从一开始就偏慢，扩大容量也未必能实际积攒更多数据。只有真正填入的音频才具有抗抖动能力。

## 6. 思考题

1. 为什么生产者和消费者都可以永久阻塞，而不会在正常情况下相互死锁？
2. 当 Ring Buffer 满时，哪个任务获得 CPU，谁负责释放 Ring Buffer 空间？
3. xRingbufferReceive() 返回一个指针后，为什么不能直接忽略 vRingbufferReturnItem()？
4. 为什么 PCM 流结束不能只用缓冲区空来判断？EOF 在 FIFO 中的位置有什么意义？
5. 假设起播时实际已经缓存 120 ms PCM，生产者此后持续每 20 ms 生成 10 ms PCM，在忽略其他缓冲时，大约多久耗尽？
6. 为什么对于同一次播放，播放任务不能在 I2S 写入失败后直接丢下 Ring Buffer 返回 IDLE？
7. 后续从本地 MP3 文件解码时，哪些模块可以继续使用，哪些需要修改？

## 7. 通过标准与提交

- [ ] 流程不再由 PLAY 生成 PCM，而由 AUDIO 独立生成。
- [ ] APP 与 INPUT 源码保持原有逻辑。
- [ ] PCM Ring Buffer 满/空可以通过阻塞机制协调，正常播放无需人为延时。
- [ ] 3 秒正弦波能正常播放，48000 帧，结束后 APP 回 IDLE，重复播放成功。
- [ ] 验证生产不足及预缓冲实验，记录水位和听感。
- [ ] 恢复默认容量 12 块、PRODUCER_DELAY_MS=0，检查串口和音量。

```bash
git add .
git commit -m "feat: split PCM producer and player using FreeRTOS ring buffer"
git push origin main
```

## 8. 本阶段刻意保留的限制

只有一个固定长度，单生产者/单消费者会话。尚未支持主动取消、生产者永久故障、动态音频格式、全双工、多个音源或者运行期销毁。阻塞发送与 EOF 协议依赖生产者、消费者持续正常运行；正式产品需要取消机制、超时、会话编号及错误恢复。不要在当前实验中直接删除任务或重置仍被使用的 Ring Buffer。本阶段代码是学习指导，尚未在实物和当前 PIO 编译环境实测。

下一阶段将保留 PCM Ring Buffer、PLAY 和 APP 架构，把 AUDIO 的正弦波生成换成本地 MP3 解码，理解压缩音频和 PCM 输出之间的转换。

参考：
- [ESP-IDF v4.4.2 FreeRTOS Ring Buffer 文档](https://docs.espressif.com/projects/esp-idf/en/v4.4.2/esp32/api-reference/system/freertos_additions.html#ring-buffers)
- [阶段二实验手册](stage-2-i2s-dma-pcm.md)
