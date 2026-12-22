#include <Arduino.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "input_task.h"
#include "app_task.h"

#define BUTTON_PIN 0

static void input_task(void *pvParameters)
{
    bool lastState = HIGH;

    while (1)
    {
        bool currentState = digitalRead(BUTTON_PIN);

        if (lastState == HIGH && currentState == LOW)
        {
            Serial.println("[INPUT] Button pressed");

            if (!app_post_event(EVENT_BUTTON_PRESS))
            {
                Serial.println("[INPUT] Event send failed");
            }
        }

        lastState = currentState;

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool input_task_init()
{
    pinMode(BUTTON_PIN, INPUT_PULLUP);

    return xTaskCreatePinnedToCore(
               input_task, "INPUT",
               3072, NULL, 2, NULL, 1) == pdPASS;
}