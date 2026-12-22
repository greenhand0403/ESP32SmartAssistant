#include "app_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

enum AppState
{
    STATE_IDLE,
    STATE_RECORDING
};

static QueueHandle_t app_event_queue = NULL;

static void app_task(void *pvParameters)
{
    AppEvent event;
    AppState state = STATE_IDLE;

    while (1)
    {
        if (xQueueReceive(app_event_queue,
                          &event,
                          portMAX_DELAY) == pdTRUE)
        {
            switch (state)
            {
            case STATE_IDLE:
                if (event == EVENT_BUTTON_PRESS)
                {
                    Serial.println("[APP] Start recording");
                    state = STATE_RECORDING;
                }
                break;

            case STATE_RECORDING:
                if (event == EVENT_BUTTON_PRESS)
                {
                    Serial.println("[APP] Stop recording");
                    state = STATE_IDLE;
                }
                break;

            default:
                state = STATE_IDLE;
                break;
            }
        }
    }
}

bool app_task_init()
{
    app_event_queue = xQueueCreate(10, sizeof(AppEvent));

    if (app_event_queue == NULL)
        return false;

    if (xTaskCreatePinnedToCore(
            app_task, "APP",
            3072, NULL, 3, NULL, 1) != pdPASS)
    {
        vQueueDelete(app_event_queue);
        app_event_queue = NULL;
        return false;
    }

    return true;
}

bool app_post_event(AppEvent event)
{
    if (app_event_queue == NULL)
        return false;

    return xQueueSend(app_event_queue, &event, 0) == pdTRUE;
}