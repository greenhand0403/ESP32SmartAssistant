#include <Arduino.h>
#include "app_task.h"
#include "input_task.h"
#include "play_task.h"
#include "pcm_buffer.h"
#include "audio_task.h"
#include <SPIFFS.h>

void setup()
{
    Serial.begin(115200);
    delay(500);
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