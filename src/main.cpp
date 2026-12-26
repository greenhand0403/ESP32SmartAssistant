#include <Arduino.h>
#include "app_task.h"
#include "input_task.h"
#include "play_task.h"
#include "pcm_buffer.h"
#include "audio_task.h"
// #include <SPIFFS.h>
#include <WiFi.h>
#include "net_config.h"
#include "mp3_buffer.h"
#include "net_task.h"
#include "mic.h"
#include "record_task.h"

static void wifi_event(WiFiEvent_t event,
                                             WiFiEventInfo_t info)
{
    switch (event)
    {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        Serial.printf("[%lu][WIFI] STA connected\n",
                      millis());
        break;

    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        Serial.printf("[%lu][WIFI] Got IP\n",
                      millis());
        break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        Serial.printf("[%lu][WIFI] Disconnected reason=%u\n",
                      millis(),
                      (unsigned)info.wifi_sta_disconnected.reason);
        break;

    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
        Serial.printf("[%lu][WIFI] Lost IP\n",
                      millis());
        break;

    default:
        break;
    }
}
static void mic_probe()
{
    if (!mic_init())
        return;
    int32_t raw[MIC_FRAMES * 2];
    for (unsigned round = 0; round < 6; ++round)
    {
        int16_t minv[2] = {32767, 32767};
        int16_t maxv[2] = {-32768, -32768};
        uint64_t ss[2] = {};
        size_t samples = 0;
        uint32_t t = millis();
        for (size_t b = 0; b < MIC_RATE / MIC_FRAMES / 2; ++b)
        {
            if (!mic_read_raw(raw))
            {
                Serial.println("[MIC] read failed");
                mic_deinit();
                return;
            }
            for (size_t i = 0; i < MIC_FRAMES; ++i)
            {
                for (unsigned slot = 0; slot < 2; ++slot)
                {
                    int16_t x = (int16_t)(raw[2 * i + slot] >> 16);
                    if (x < minv[slot])
                        minv[slot] = x;
                    if (x > maxv[slot])
                        maxv[slot] = x;
                    ss[slot] += (int64_t)x * x;
                }
            }
            samples += MIC_FRAMES;
        }
        Serial.printf("[MIC] frames=%u ms=%u slot0=[%d,%d] rms=%.1f slot1=[%d,%d] rms=%.1f\n",
                      (unsigned)samples, (unsigned)(millis() - t),
                      minv[0], maxv[0], sqrt((double)ss[0] / samples),
                      minv[1], maxv[1], sqrt((double)ss[1] / samples));
    }
    mic_deinit();
}
void setup()
{
    Serial.begin(115200);
    delay(500);

    // mic_probe();

    WiFi.onEvent(wifi_event);
    // 开机连 WiFi
    // WiFi.mode(WIFI_STA);
    // WiFi.begin(NET_WIFI_SSID, NET_WIFI_PASSWORD);
    // uint32_t start = millis();
    // while (WiFi.status() != WL_CONNECTED && millis() - start < 15000)
    //     delay(200);
    // Serial.printf("[WIFI] status=%d IP=%s\n",
    //               WiFi.status(), WiFi.localIP().toString().c_str());
    WiFi.setSleep(false);
    
    if (!mp3_buffer_init())
    {
        Serial.println("[MAIN] MP3 buffer init failed");
        return;
    }

    if (!pcm_buffer_init())
    {
        Serial.println("[MAIN] PCM buffer init failed");
        return;
    }
    if (!app_task_init())
    {
        Serial.println("[MAIN] APP init failed");
        return;
    }
    if (!net_task_init())
    {
        Serial.println("[MAIN] NET init failed");
        return;
    }
    if (!audio_task_init())
    {
        Serial.println("[MAIN] AUDIO init failed");
        return;
    }
    if (!play_task_init())
    {
        Serial.println("[MAIN] PLAY init failed");
        return;
    }
    if (!record_task_init())
    {
        Serial.println("[MAIN] REC init failed");
        return;
    }
    if (!input_task_init())
    {
        Serial.println("[MAIN] INPUT init failed");
        return;
    }

    Serial.println("[MAIN] System initialized");
    
}

void loop()
{
    vTaskDelay(1000 / portTICK_PERIOD_MS);
}