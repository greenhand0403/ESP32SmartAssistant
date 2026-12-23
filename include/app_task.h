#pragma once

#include <Arduino.h>

// APP 事件类型
enum AppEvent
{
    EVENT_BUTTON_PRESS,
    EVENT_PLAY_FINISHED,
    EVENT_PLAY_FAILED
};

// APP 模块对外接口
bool app_task_init();
bool app_post_event(AppEvent event);