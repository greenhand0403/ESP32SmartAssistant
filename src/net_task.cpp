#include "net_task.h"
#include "net_config.h"
#include "mp3_buffer.h"
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "freertos/task.h"
#include <WiFiClientSecure.h>
#include <time.h>
#include "asr_client.h"
#include "app_task.h"
#include "freertos/queue.h"

static TaskHandle_t net_handle = NULL;
static constexpr uint32_t NET_NO_DATA_MS = 10000;
static constexpr uint32_t NET_TEST_DELAY_MS = 0; // 人为降低压缩数据供给速度，用于弱网测试
static constexpr int NET_MAX_FILE = 8 * 1024 * 1024;
// 用于弱网重试，请求失败有 3次重试
enum class NetResult
{
    Ok,
    Retryable,
    Fatal
};
static constexpr unsigned NET_MAX_ATTEMPTS = 3;
static constexpr uint32_t NET_RETRY_DELAY_MS = 500;

// 仅用于后面的可控故障注入，正常使用为 0。
static constexpr unsigned NET_TEST_FAIL_FIRST_ATTEMPTS = 0;
static constexpr size_t NET_TEST_FAIL_AFTER_BYTES = 0;
// 用于语音识别
enum class NetKind
{
    MP3,
    ASR
};
struct NetJob
{
    NetKind kind;
    int16_t *pcm;
    size_t samples;
};
static QueueHandle_t net_jobs = nullptr;

static bool ensure_wifi()
{
    Serial.printf("[%lu][NET] WiFi check status=%d RSSI=%d IP=%s\n",
                  (unsigned long)millis(), (int)WiFi.status(),
                  (int)WiFi.RSSI(), WiFi.localIP().toString().c_str());

    if (WiFi.status() == WL_CONNECTED)
        return true;

    // 尝试重连 WiFi
    WiFi.mode(WIFI_STA);
    WiFi.begin(NET_WIFI_SSID, NET_WIFI_PASSWORD);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED)
    {
        if (millis() - start >= 15000)
        {
            Serial.printf("[NET] WiFi timeout check status=%d\n", (int)WiFi.status());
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
static NetResult download_body(HTTPClient &http, size_t &published)
{
    const char *headers[] = {"Transfer-Encoding", "Content-Encoding"};
    http.collectHeaders(headers, 2);
    http.useHTTP10(false);
    http.setReuse(false);
    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    uint32_t get_start = millis();

    Serial.printf("[%lu][NET] GET begin\n", millis());
    int code = http.GET();
    int length = http.getSize();

    Serial.printf(
        "[%lu][NET] HTTP=%d length=%d "
        "GET elapsed=%lu ms wifi=%d RSSI=%d\n",
        millis(),
        code,
        length,
        millis() - get_start,
        (int)WiFi.status(),
        (int)WiFi.RSSI());

    if (code < 0)
    {
        Serial.printf("[NET] GET error=%s\n",
                      HTTPClient::errorToString(code).c_str());
    }

    if (code != HTTP_CODE_OK)
    {
        Serial.printf("[NET] HTTP request failed: %d\n", code);
        return (code == -11 || code == 502 || code == 503 || code == 504)
                   ? NetResult::Retryable
                   : NetResult::Fatal;
    }

    if (length <= 0)
    {
        Serial.println("[NET] Invalid Content-Length");
        return NetResult::Fatal;
    }

    if (length > NET_MAX_FILE)
    {
        Serial.printf("[NET] File too large: %d > %d\n",
                      length, NET_MAX_FILE);
        return NetResult::Fatal;
    }

    // 本阶段只处理已知 Content-Length 的 identity 响应体。
    // getStreamPtr() 直接访问底层流，不能假定它会去掉 chunk framing。
    String transfer = http.header("Transfer-Encoding");
    String encoding = http.header("Content-Encoding");
    if ((transfer.length() && !transfer.equalsIgnoreCase("identity")) ||
        (encoding.length() && !encoding.equalsIgnoreCase("identity")))
    {
        Serial.println("[NET] Unsupported HTTP body encoding");
        return NetResult::Fatal;
    }

    WiFiClient *stream = http.getStreamPtr();
    if (!stream)
        return NetResult::Fatal;

    Mp3Block block = {};
    int remaining = length;
    uint32_t last_data = millis();
    uint32_t start = last_data;
    uint32_t last_log = start;
    uint32_t max_gap = 0;

    while (remaining > 0)
    {
        int available = stream->available();
        int n = -999;
        if (available > 0)
        {
            size_t want = MP3_BLOCK_BYTES - block.bytes;
            if ((int)want > available)
                want = available;
            if ((int)want > remaining)
                want = remaining;

            n = stream->read(block.data + block.bytes, want);
            if (n > 0)
            {
                uint32_t gap = millis() - last_data;
                if (gap > max_gap)
                    max_gap = gap;
                last_data = millis();

                block.bytes += n;
                remaining -= n;
                // 接收到的有效数据块发到 MP3 Ring Buffer 缓冲区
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
            }
        }
        else if (!http.connected())
        {
            // 提前断开，则重试
            Serial.printf("[%lu][NET] Disconnected before Content-Length reached wifi=%d\n", (unsigned long)millis(), (int)WiFi.status());
            return NetResult::Retryable;
        }

        if (millis() - last_data >= NET_NO_DATA_MS)
        {
            // 长时间未收到数据，则重试
            Serial.printf("[%lu][NET] No data timeout wifi=%d\n", (unsigned long)millis(), (int)WiFi.status());
            return NetResult::Retryable;
        }

        if (millis() - last_log >= 1000)
        {
            last_log = millis();
            Serial.printf("[%lu][NET] rx=%d/%d ring=%u avail=%d read=%d conn=%d wifi=%d RSSI=%d noData=%lu ms pending=%u\n",
                          (unsigned long)millis(), length - remaining, length,
                          (unsigned)mp3_waiting_blocks(), available, n,
                          (int)http.connected(), (int)WiFi.status(), (int)WiFi.RSSI(),
                          (unsigned long)(millis() - last_data), (unsigned)block.bytes);
        }

        // available=0 时表示此刻没有可读字节，必须让出 CPU；此处也给低优先级任务让路。
        if (available <= 0 || n <= 0)
            vTaskDelay(1);
    }
    // 正常接收完成
    Serial.printf("[NET] complete=%d B, elapsed=%u ms, max gap~%u ms\n",
                  length, (unsigned)(millis() - start), (unsigned)max_gap);
    return NetResult::Ok;
}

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
// 单次下载音频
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
// 调用单次下载音频函数，有重试逻辑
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
static void net_task(void *)
{
    NetJob job;
    while (true)
    {
        if (xQueueReceive(net_jobs, &job, portMAX_DELAY) != pdTRUE)
            continue;
        if (job.kind == NetKind::MP3)
        {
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
        else if (job.kind == NetKind::ASR)
        {
            String result;
            bool ok = ensure_wifi() && ensure_clock() &&
                      asr_recognize(job.pcm, job.samples, result);
            free(job.pcm); // 不论鉴权、连接、识别成功还是失败
            if (ok)
                Serial.printf("[ASR] Text: %s\n", result.c_str());
            Serial.printf("[NET] ASR done=%d heap=%u stackMin=%u\n",
                          (int)ok, ESP.getFreeHeap(),
                          (unsigned)uxTaskGetStackHighWaterMark(nullptr));
            AppEvent e = ok ? EVENT_ASR_FINISHED : EVENT_ASR_FAILED;
            while (!app_post_event(e))
                vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}
bool net_task_init()
{
    net_jobs = xQueueCreate(2, sizeof(NetJob));
    if (!net_jobs)
        return false;
    if (xTaskCreatePinnedToCore(net_task, "NET", 8192, nullptr,
                                4, &net_handle, 1) != pdPASS)
    {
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