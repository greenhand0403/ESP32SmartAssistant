#include <Arduino.h>
#include "app_task.h"
#include "input_task.h"
#include "play_task.h"
void setup()
{
    Serial.begin(115200);
    
    if (!app_task_init())
    {
        Serial.println("[MAIN] APP init failed");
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