#include <Arduino.h>
#include "app_task.h"
#include "input_task.h"
#include "play_task.h"
#include "pcm_buffer.h"
#include "audio_task.h"

void setup()
{
    Serial.begin(115200);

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

    Serial.println("[MAIN] System initialized");
    
}

void loop()
{
    vTaskDelay(1000 / portTICK_PERIOD_MS);
}