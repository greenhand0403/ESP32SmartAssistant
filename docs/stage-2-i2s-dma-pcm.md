# ESP32 AI 语音助手重构 · 阶段二：I2S DMA 播放 PCM

> 学习目标：不用任何音频播放库，从一个数学正弦波出发，亲手完成 PCM → I2S DMA → MAX98357A → 喇叭的完整链路。理解每一步为什么这样设计，而不只是复制代码。

## 0. 起点与边界

本教程以 [ESP32SmartAssistant](https://github.com/greenhand0403/ESP32SmartAssistant) 的阶段一 main 分支为基础（已检查 README、platformio.ini 和 src/include 中的代码）。

| 项目 | 当前配置 |
| --- | --- |
| PlatformIO 环境 | esp32dev |
| Espressif32 平台 | 6.4.0 |
| Arduino Core | 2.0.11（ESP-IDF 4.4 系列） |
| APP / INPUT 任务 | 优先级 3 / 2，绑定 Core 1 |
| 按键 | GPIO0，低电平有效 |
| 串口 | 115200 |
| APP 模块 | app_task_init()、app_post_event() |
| INPUT 模块 | input_task_init() |

保持 platformio.ini 不变。仓库已经声明 ArduinoJson、ESP32-audioI2S、ArduinoWebsockets 依赖，但本阶段不调用它们，也不新增库。使用旧版原生驱动 `driver/i2s.h`，不要混用 Arduino Core 3.x / ESP-IDF 5.x 的新 I2S API。

本阶段的实验顺序：

- 2.1：生成 PCM，理解采样率、位深、频率与数据量。
- 2.2：配置 I2S TX 和 DMA，理解硬件输出。
- 2.3：创建 play_task，独立播放一秒正弦波。
- 2.4：将播放任务接入 APP 状态机，按键播放，播放结束反馈事件。

暂时不做录音、MP3 解码、网络、Ring Buffer。第三阶段才把 PCM 生产和播放拆成两个任务，本阶段有意先让 play_task 自己生成测试数据。

建议开始前确认 git 工作区干净，可创建学习分支：

```bash
git switch -c stage-2-pcm
```

## 1. 实验 2.1：从数学函数到 PCM 音频

### 1.1 PCM 是什么？

PCM 记录的是数字音频在每一个采样时刻的幅度值，而不是音频文件中的文字、频率列表或压缩数据。

一个 400 Hz 正弦波每秒振荡 400 次。如果采样率为 16,000 Hz，则每周期有 40 个采样点。

```text
时间：        0     1/Fs    2/Fs    3/Fs ...
连续波形：    0      /       /       /
离散采样：    0     313     618     908 ...（幅度 2000）
```

公式：

$$
x[n] = A\sin(2\pi f n/F_s)
$$

- Fs：采样率，16,000 Hz。
- f：音调频率，初次实验取 400 Hz。
- A：振幅，初次实验取 2,000（远低于 int16_t 最大正值 32,767，避免突然大音量）。
- n：采样序号，从 0 开始。

16 位有符号 PCM 使用 int16_t，范围 -32768 ~ 32767。每个元素占 2 字节。振幅决定数字信号大小；实际喇叭响度还取决于功放增益、电源和负载。

### 1.2 在现有工程尝试打印前 40 个采样点

临时在 src/main.cpp 中添加：

```cpp
#include <math.h>
```

在 setup() 的 Serial.begin(115200) 后、创建任务前加入下面的实验代码：

```cpp
for (uint32_t n = 0; n < 40; ++n)
{
    int16_t sample = static_cast<int16_t>(
        2000.0f * sinf(2.0f * 3.14159265f * 400.0f * n / 16000.0f));
    Serial.println(sample);
}
```

串口监视器观察数值，也可以用 Plotter 查看波形。前几个值约为 0、312、618、907；n=10 接近 2000，n=20 接近 0，n=30 接近 -2000。浮点舍入可能造成 1 个单位的误差。

尝试把 400 改成 800，观察相同 40 个采样点中周期数的变化；把 2000 改成 1000，观察振幅变化。

这些串口数字的打印间隔不是音频采样时钟！真正输出时，I2S 硬件会以固定采样率消耗样本。

验证完毕后删除这段临时打印代码，本阶段后续不逐点打印音频数据。

### 1.3 算出数据量

| 参数 | 单声道 PCM | I2S 双声道传输（左右复制） |
| --- | ---: | ---: |
| 每秒采样帧 | 16000 | 16000 |
| 每帧字节数 | 2 | 4 |
| 每秒字节数 | 32000 B | 64000 B |
| 10 ms 帧数 | 160 | 160 |
| 10 ms 字节数 | 320 B | 640 B |

初学时容易混淆 sample（单个声道的采样值）和 frame（同一个采样时刻所有声道的值）。单声道的一帧是一个 sample；双声道的一帧由 L、R 两个 sample 组成。

MAX98357A 为单个扬声器的数字输入功放，但本实验使用标准 I2S 双声道帧，将同一个 PCM 样本填入左右声道。这使功放无论选择左、右还是混合声道，都能收到相同的测试音，也便于避免经典 ESP32 的部分单声道排列问题。

## 2. 实验 2.2：I2S 与 DMA

### 2.1 硬件接口

| ESP32 引脚 | MAX98357A | 作用 |
| --- | --- | --- |
| GPIO25 | DIN | 数字音频数据 |
| GPIO26 / GPIO27 | BCLK | 位时钟 |
| GPIO27 / GPIO26 | LRC / WS | 左右声道时钟 |
| GND | GND | 共地 |
| 板上合适的供电端 | VIN | 按你的模块与供电设计接线 |

**BCLK、LRC 必须根据实际 PCB/连线确认。** 你旧的 SmartAssistant-LocalAccess 仓库中 BCLK=27、LRC=26，而此前项目记录中也有 BCLK=26、LRC=27 的接法。本文代码先采用旧仓库的 BCLK=27、LRC=26，如果板子实际相反，只交换两个常量。

MAX98357A 不需要 MCLK。其裸芯片电源允许 2.5–5.5 V；实际模块按模块规格供电，保证供电有足够电流。断电后接线；8 Ω 3W 喇叭的两端接功放 SPK+ / SPK-（或 OUT+ / OUT-），不要把任一喇叭输出端直接接地。音量从低开始。GPIO0 是当前按键，也是 ESP32 启动配置引脚，不要在复位/上电时持续按住。

### 2.2 三根 I2S 信号线意味着什么？

```text
WS / LRC：  ________|‾‾‾‾‾‾‾‾|________
                  左声道       右声道（示意）
BCLK：     _|‾|_|‾|_|‾|_|‾|_|‾|_|‾|_ ...
DIN：        MSB ... LSB   MSB ... LSB
```

标准 Philips I2S 中，WS 区分左右声道，MSB 在 WS 跳变后一个 BCLK 周期开始传输。上述示意省略了实际位数与一位延迟。

本实验 16 kHz、16 bit、双声道、每槽 16 bit：

- WS 理论频率 = 16 kHz。
- BCLK 理论频率 = 16,000 × 16 × 2 = 512 kHz。
- 每个 WS 完整周期发送一个双声道帧。

不要用 GPIO 软件翻转模拟这些信号。ESP32 I2S 外设负责串行时序，DMA 负责持续搬运数据。

### 2.3 为什么要使用 DMA？

```text
play_task（CPU）
    │ 生成 PCM 数组：每次 160 帧
    │ i2s_write()
    ▼
I2S 驱动的 DMA TX 缓冲区
    │ DMA 持续将数据搬运给外设
    ▼
I2S TX 硬件 ── BCLK / WS / DIN ──► MAX98357A ──► 喇叭
```

CPU 不需要每隔 62.5 μs 手动发送一个采样帧。它只需及时把一批 PCM 写进驱动缓冲区，硬件就按稳定时钟自动播放。

本次设置 dma_buf_count=8，dma_buf_len=128（每个 DMA 缓冲区 128 帧）。

| 参数 | 计算 | 结果 |
| --- | --- | ---: |
| 每 DMA 块字节数 | 128 × 4 | 512 B |
| 每 DMA 块音频时长 | 128 / 16000 | 8 ms |
| 8 块理论数据容量 | 8 × 512 | 4096 B |
| 理论总缓存时长 | 8 × 8 | 64 ms |

上述是 DMA 音频数据的理论容量，驱动还会有描述符等内存开销；可填充空间和实际延迟也取决于 DMA 当前读写位置。

注意：本阶段的 160 帧应用数组与每块 128 帧的 DMA 缓冲区是两种不同的缓冲，它们不要求尺寸相同。i2s_write() 负责写入驱动缓冲区。

## 3. 实验 2.3：创建独立的 play_task

### 3.1 文件结构

在原工程基础上只增加：

```text
include/
  app_task.h
  input_task.h
  play_task.h      ← 新建
src/
  main.cpp
  app_task.cpp
  input_task.cpp
  play_task.cpp    ← 新建
```

先完成电路与播放验证，不改 APP、INPUT 的逻辑。

### 3.2 新建 include/play_task.h

```cpp
#pragma once

bool play_task_init();
bool play_request_tone();
```

第一步由 main 初始化后发出一次测试请求。后续按钮逻辑只需复用 play_request_tone()，不直接调用 I2S。

### 3.3 新建 src/play_task.cpp

建议分段阅读：先读初始化，再读 PCM 计算，最后理解任务的阻塞机制。以下是实验 2.3 的完整新模块，不需要替换任何旧文件。

```cpp
#include "play_task.h"
#include <Arduino.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"

static constexpr i2s_port_t I2S_PORT = I2S_NUM_1;
static constexpr int PIN_BCLK = 27; // 按实际硬件确认
static constexpr int PIN_LRC  = 26;
static constexpr int PIN_DOUT = 25;

static constexpr uint32_t SAMPLE_RATE = 16000;
static constexpr float TONE_HZ = 400.0f;
static constexpr float AMPLITUDE = 2000.0f;
static constexpr uint32_t BLOCK_FRAMES = 160;
static constexpr uint32_t DMA_COUNT = 8;
static constexpr uint32_t DMA_FRAMES = 128;

static TaskHandle_t play_handle = NULL;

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

static bool play_tone()
{
    // 160 帧 × 2 声道，每次写 640 B
    int16_t pcm[BLOCK_FRAMES * 2];
    const uint32_t total_frames = SAMPLE_RATE; // 一秒

    for (uint32_t base = 0; base < total_frames; base += BLOCK_FRAMES)
    {
        for (uint32_t i = 0; i < BLOCK_FRAMES; ++i)
        {
            uint32_t n = base + i;
            float angle = 2.0f * 3.14159265f * TONE_HZ * n / SAMPLE_RATE;
            int16_t s = static_cast<int16_t>(AMPLITUDE * sinf(angle));
            pcm[i * 2]     = s; // 左声道
            pcm[i * 2 + 1] = s; // 右声道
        }

        if (!write_pcm(pcm, sizeof(pcm)))
            return false;
    }

    // 追加 80 ms 静音，超过当前约 64 ms 的 DMA 理论容量，
    // 让最后的有效音频获得输出时间，再报告完成。
    // 这不是所有格式/配置通用的精确硬件 drain API。
    for (uint32_t i = 0; i < BLOCK_FRAMES * 2; ++i)
        pcm[i] = 0;

    for (int block = 0; block < 8; ++block)
    {
        if (!write_pcm(pcm, sizeof(pcm)))
            return false;
    }

    return true;
}

static void play_task(void *pvParameters)
{
    while (1)
    {
        // 等待播放请求；没有请求时不占用 CPU
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        Serial.println("[PLAY] Start tone");
        bool ok = play_tone();
        if (!ok)
            i2s_zero_dma_buffer(I2S_PORT);

        Serial.println(ok ? "[PLAY] Finish tone" : "[PLAY] Tone failed");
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
```

几点说明：

- I2S_NUM_1 沿用旧项目的播放外设，预留 I2S_NUM_0 给后续麦克风 RX。
- 所有参数采用字段赋值，避免 C++ 聚合初始化的字段顺序问题；`cfg = {}` 会先清零结构体。
- DMA 只接受 PCM 采样字节，绝不需要 WAV 的 RIFF 文件头。
- application 的 pcm 数组在 play_tone 的栈上（640 B），i2s_write 会把数据交给驱动 DMA 缓冲区，而非要求这个普通数组本身作为 DMA 描述符。
- sample 的序号 n 使用 base+i，不是每一块都重新从 0 开始。这样改变到 440 Hz 等频率时也能保持波形跨块连续。
- 目前播放时长固定一秒，16000 恰好整除 160。以后若时长不是整数块，应在末块按剩余帧数写入。
- 任务通知适合这个单接收任务、简单启动信号。pdTRUE 表示接收时清掉累积通知数；因此暂不支持多次请求排队、停止/切歌或多个播放命令。
- 本阶段只允许一次播放请求在执行；实验 2.4 由 APP 状态机保证这一点。
- i2s_write 在没有足够 DMA 空间时等待，允许低优先级任务获得运行机会。不需要按照每块 10 ms 额外人为延时。
- 本阶段 I2S 初始化在 setup 的执行上下文中，之后只有 play_task 写入音频。后续可以把初始化和关闭也移交给该任务管理。

### 3.4 修改 src/main.cpp（只改两处）

1. 在原头文件中添加：

```cpp
#include "play_task.h"
```

2. 在 setup() 中，先保留现有 APP、INPUT 初始化，然后在原来的 "[MAIN] System initialized" 日志之前添加：

```cpp
if (!play_task_init())
{
    Serial.println("[MAIN] PLAY init failed");
    return;
}
```

在 "[MAIN] System initialized" 那一行之后，临时增加：

```cpp
play_request_tone(); // 仅用于实验 2.3 的上电自检
```

无需修改 input_task.cpp、app_task.cpp。复位后应听到约 1 秒测试音，之后安静，原按键仍可输出阶段一的状态日志：

```text
[MAIN] System initialized
[PLAY] Start tone
[PLAY] Finish tone
```

验证目标不是精确计时串口日志，而是实际听到持续、音量适中的声音，且结束后不会循环发出异常声响或重启。

## 4. 实验 2.4：接入 APP 状态机（按键触发）

先确认上电测试音成功，再开始本实验。

不复用 STATE_RECORDING 这个名字冒充录音，临时添加播放状态，将 APP 按键行为切换成“开始测试音”。原录音模拟状态先从当前可达路径撤出，阶段一 Git 记录已保留。

```text
INPUT ── EVENT_BUTTON_PRESS ──► APP / IDLE
                                    │
                                    │ play_request_tone()
                                    ▼
                               PLAYING
                                    │ PLAY 任务独立执行
                 EVENT_PLAY_FINISHED / EVENT_PLAY_FAILED
                                    │
                                    ▼
                                  IDLE
```

### 4.1 在 include/app_task.h 的 AppEvent 枚举中增加两种事件

```cpp
enum AppEvent
{
    EVENT_BUTTON_PRESS,
    EVENT_PLAY_FINISHED,
    EVENT_PLAY_FAILED
};
```

### 4.2 修改 src/app_task.cpp

新增头文件：

```cpp
#include "play_task.h"
```

将本次实验的状态枚举改为：

```cpp
enum AppState
{
    STATE_IDLE,
    STATE_PLAYING
};
```

只替换 app_task() 内部 switch(state) 的内容：

```cpp
switch (state)
{
    case STATE_IDLE:
        if (event == EVENT_BUTTON_PRESS)
        {
            if (play_request_tone())
            {
                state = STATE_PLAYING;
                Serial.println("[APP] Playing");
            }
            else
            {
                Serial.println("[APP] Play request failed");
            }
        }
        break;

    case STATE_PLAYING:
        if (event == EVENT_PLAY_FINISHED ||
            event == EVENT_PLAY_FAILED)
        {
            state = STATE_IDLE;
            Serial.println("[APP] IDLE");
        }
        // 播放期间忽略重复按钮事件
        break;

    default:
        state = STATE_IDLE;
        break;
}
```

播放开始后，APP 再次调用 xQueueReceive 并阻塞，不需要等待一秒，也不需要自己执行录音/播放函数。注意：play_request_tone 可能立即唤醒高优先级 PLAY 任务，使 APP 的 Playing 日志晚于 PLAY 的 Start tone，但 APP 仍是唯一的状态管理者。

### 4.3 修改 src/play_task.cpp：反馈播放结果

在顶部增加：

```cpp
#include "app_task.h"
```

在 play_task 循环中的 Finish tone / Tone failed 日志之后添加：

```cpp
AppEvent event = ok ? EVENT_PLAY_FINISHED : EVENT_PLAY_FAILED;
while (!app_post_event(event))
{
    // 队列满时暂时等待再重试，防止完成事件丢失，
    // 让 APP 有机会消费队列。
    vTaskDelay(pdMS_TO_TICKS(10));
}
```

这是本阶段简化的可靠事件反馈方式，假定 APP 任务已经正常启动并一直存在。正式产品还需要有限超时、错误恢复或专门的反馈机制，避免 APP 停止时无限重试。这里只重试控制事件，不在队列中传输 PCM 数据。

### 4.4 修改 main.cpp：调整初始化顺序，取消上电自检

删除刚才临时增加的 play_request_tone()。

将 play_task_init() 的初始化判断移到 input_task_init() 前面，确保在 INPUT 开始发送按键事件以前，APP 队列和 PLAY 任务均已准备完毕。顺序：

1. Serial.begin
2. app_task_init()（创建事件队列）
3. play_task_init()（播放任务等待通知）
4. input_task_init()（开始扫描按键）
5. 输出系统初始化完成日志

保留每个初始化函数的失败判断。

### 4.5 预期现象

空闲时没有测试音，按下按键播放约一秒，自动返回空闲，再次按键可以重新播放。

```text
[INPUT] Button pressed
[PLAY] Start tone
[APP] Playing
[PLAY] Finish tone
[APP] IDLE
```

[APP] Playing 与 [PLAY] Start tone 的前后顺序不固定；播放期间再次按键只要 APP 在 PLAYING 状态处理该事件，就会被忽略。

## 5. 进阶观察：理解任务调度和时间

| 实验 | 操作 | 应观察的现象 |
| --- | --- | --- |
| 改变音调 | TONE_HZ 从 400 改为 800 | 音调升高，时长仍约一秒 |
| 改变振幅 | AMPLITUDE 从 2000 改为 1000 | 数字幅度减半，响度通常下降 |
| 改变 DMA 块长度 | DMA_FRAMES 从 128 改为 64 | 总 DMA 理论缓存减半，采样率和音调不变 |
| 模拟上游慢 | 临时在每次 write_pcm 成功后 vTaskDelay(pdMS_TO_TICKS(20)) | 每块仅提供 10 ms 音频而任务等待约 20 ms，持续输出可能断续、插入静音 |
| 观察执行时间 | 用 millis() 记录 play_tone 前后时间 | 与播放时长同量级，但受预填充、静音尾、任务调度影响，不等同最后一个采样输出时刻 |

建议一次只改一个参数，记录现象后恢复正常值。尤其注意不要调大振幅接近 int16_t 上限、不要频繁在高优先级播放循环中打印串口日志。

## 6. 常见问题排查

| 现象 | 优先检查 |
| --- | --- |
| 找不到旧版 I2S 类型或接口 | 确认 espressif32@6.4.0 / Arduino Core 2.0.11；不要复制新版驱动示例 |
| 串口显示 I2S 初始化失败 | 打印错误码；检查 I2S 端口是否重复初始化 |
| 正常打印但没有声音 | BCLK/LRC 是否接反，DIN 是否正确，功放使能/供电、喇叭接线 |
| 持续出现异常声响 | 核对标准 I2S 模式、16 位槽、左右声道、缓存欠载；确认供电 |
| 音调异常 | 检查生成样本的 Fs 与 I2S sample_rate 是否一致 |
| 播放突然中断 | 检查 i2s_write 返回值、实际写入字节数、任务阻塞及供电 |
| APP 无法再次播放 | 检查 PLAY 是否发出完成/失败事件，APP 是否回到 IDLE |
| GPIO0 按键上电进下载模式 | 松开 GPIO0 后重新复位；运行时才按键 |
| 开机复位、WiFi/功放异常 | 优先排查供电压降、接地、功放的启动电流与电源能力 |

## 7. 思考题（完成实验后再回答）

1. 为什么 16 位单声道的 PCM 一秒是 32,000 字节，而本实验 I2S 双声道传输是 64,000 字节？
2. 为什么生成 160 帧的数据不用正好等于 DMA 缓冲区的 128 帧？
3. i2s_write 成功返回是否表示喇叭已经播放完这些 PCM？为什么？
4. play_task 优先级为 6，但 INPUT 优先级仅为 2；为什么播放时按键仍能扫描？
5. 如果 play_task 每 20 ms 只能生产 10 ms PCM，单纯把 DMA 缓冲区调大，能否根治卡顿？
6. 下一阶段我们将把 PCM 生成逻辑搬到 audio_task，这时 play_task 应如何取得 PCM？当数据不足或者缓冲已满时，两者分别该怎么办？

## 8. 阶段二验收与 Git 提交

- [ ] 理解 PCM 采样值及采样率、位深、声道含义。
- [ ] 确认 BCLK/WS/DIN 和功放接线。
- [ ] 不借助第三方音频库成功播放正弦波。
- [ ] 修改频率和振幅后，听到符合预期的变化。
- [ ] 计算出 PCM 数据量和 DMA 缓存理论时长。
- [ ] 按键播放一次，结束后 APP 自动回到 IDLE，可以重新触发。
- [ ] 播放期间其他任务仍能执行，播放结束没有持续异常音。
- [ ] 恢复正常实验参数，检查编译及烧录结果。

完成后，提交阶段二：

```bash
git add .
git commit -m "feat: add native I2S DMA PCM tone playback task"
git tag stage-2
```

下一阶段：把 PCM 生产和消费职责独立出来，增加先入先出的 PCM Ring Buffer，观察缓冲水位与音频卡顿。现在不要急着往 play_task 塞 MP3 或网络请求。

## 参考资料与说明

- [Espressif ESP-IDF 4.4.2：I2S legacy driver](https://docs.espressif.com/projects/esp-idf/en/v4.4.2/esp32/api-reference/peripherals/i2s.html)
- [Analog Devices MAX98357A 产品页及数据手册](https://www.analog.com/en/products/max98357a.html)
- [当前阶段一仓库](https://github.com/greenhand0403/ESP32SmartAssistant)

本指导依据仓库中的现有工程和旧版 I2S 驱动文档编写。未在你的实物板上编译、烧录或实测；GPIO 的实际映射、供电和听感请以你的硬件为准。本文只是独立的学习指导，不会修改 GitHub 仓库。
