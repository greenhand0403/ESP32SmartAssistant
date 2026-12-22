#pragma once

#include <Arduino.h>

// APP 事件类型
enum AppEvent
{
    EVENT_BUTTON_PRESS
};

// APP 模块对外接口
bool app_task_init();
bool app_post_event(AppEvent event);