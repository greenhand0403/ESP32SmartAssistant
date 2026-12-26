#include "app_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "play_task.h"
#include "record_task.h"

enum AppState
{
    STATE_IDLE,
    STATE_PLAYING,
    STATE_RECORDING,
    STATE_RECOGNIZING
};

static QueueHandle_t app_event_queue = NULL;
static constexpr bool TEST_RECORD = true;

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
                    if (TEST_RECORD)
                    {
                        if (record_request())
                        {
                            state = STATE_RECORDING;
                            Serial.println("[APP] Recording");
                        }
                        else
                            Serial.println("[APP] Record request failed");
                    }
                    else
                    {
                        if (play_request_tone())
                        {
                            state = STATE_PLAYING;
                            Serial.println("[APP] Playing");
                        }
                        else
                            Serial.println("[APP] Play request failed");
                    }
                }
                break;
            case STATE_RECORDING:
                if (event == EVENT_REC_READY)
                {
                    state = STATE_RECOGNIZING;
                    Serial.println("[APP] Recognizing");
                }
                else if (event == EVENT_REC_FINISHED || event == EVENT_REC_FAILED)
                {
                    state = STATE_IDLE;
                    Serial.println("[APP] IDLE");
                }
                break;
            case STATE_RECOGNIZING:
                if (event == EVENT_ASR_FINISHED || event == EVENT_ASR_FAILED)
                {
                    state = STATE_IDLE;
                    Serial.println("[APP] IDLE");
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