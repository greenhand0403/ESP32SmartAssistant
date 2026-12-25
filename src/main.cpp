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

void setup()
{
    Serial.begin(115200);
    delay(500);

    WiFi.onEvent(wifi_event);

    WiFi.mode(WIFI_STA);
    WiFi.begin(NET_WIFI_SSID, NET_WIFI_PASSWORD);
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000)
        delay(200);
    Serial.printf("[WIFI] status=%d IP=%s\n",
                  WiFi.status(), WiFi.localIP().toString().c_str());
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