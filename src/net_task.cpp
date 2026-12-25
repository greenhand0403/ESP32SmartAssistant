#include "net_task.h"
#include "net_config.h"
#include "mp3_buffer.h"
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "freertos/task.h"
#include <WiFiClientSecure.h>
#include <time.h>

static TaskHandle_t net_handle = NULL;
static constexpr uint32_t NET_NO_DATA_MS = 10000;
static constexpr uint32_t NET_TEST_DELAY_MS = 0; // 人为降低压缩数据供给速度，用于弱网测试
static constexpr int NET_MAX_FILE = 8 * 1024 * 1024;

static bool ensure_wifi()
{
    Serial.printf("[%lu][NET] WiFi check status=%d RSSI=%d IP=%s\n",
                  (unsigned long)millis(), (int)WiFi.status(),
                  (int)WiFi.RSSI(), WiFi.localIP().toString().c_str());

    if (WiFi.status() == WL_CONNECTED)
        return true;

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
static bool download_body(HTTPClient &http)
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
        return false;
    }

    if (length <= 0)
    {
        Serial.println("[NET] Invalid Content-Length");
        return false;
    }

    if (length > NET_MAX_FILE)
    {
        Serial.printf("[NET] File too large: %d > %d\n",
                      length, NET_MAX_FILE);
        return false;
    }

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
            Serial.printf("[%lu][NET] Disconnected before Content-Length reached wifi=%d\n", (unsigned long)millis(), (int)WiFi.status());
            return false;
        }

        if (millis() - last_data >= NET_NO_DATA_MS)
        {
            Serial.printf("[%lu][NET] No data timeout wifi=%d\n", (unsigned long)millis(), (int)WiFi.status());
            return false;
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

    Serial.printf("[NET] complete=%d B, elapsed=%u ms, max gap~%u ms\n",
                  length, (unsigned)(millis() - start), (unsigned)max_gap);
    return true;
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

static bool download_mp3()
{
    if (!ensure_wifi())
        return false;
    // 同步时间
    if (!ensure_clock())
        return false;
    // HTTP
    // WiFiClient client;
    // HTTPClient http;
    // if (!http.begin(client, NET_MP3_URL))
    //     return false;
    // HTTPS
    // WiFi 成功后，在 NET 上执行一次：

    WiFiClientSecure client;
    client.setCACert(NET_ROOT_CA);
    HTTPClient http;
    if (!http.begin(client, NET_MP3_URL))
    {
        Serial.println("[NET] HTTP begin failed");
        return false;
    }
    // 下载音乐文件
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