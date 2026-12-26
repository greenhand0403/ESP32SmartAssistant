#pragma once

#include <Arduino.h>

// APP 事件类型
enum AppEvent
{
    EVENT_BUTTON_PRESS,
    EVENT_PLAY_FINISHED,
    EVENT_PLAY_FAILED,
    EVENT_REC_FINISHED,
    EVENT_REC_FAILED,
    EVENT_ASR_FINISHED,
    EVENT_ASR_FAILED,
    EVENT_REC_READY // 为避免 REC 和 NET 同时发事件时 APP 先收到 ASR 完成、再收到录音完成，REC 先将 EVENT_REC_READY 放入 APP 的事件队列，再将 PCM 指针交给 NET。转移成功后 REC 不再发 REC_FINISHED，由 NET 负责最终完成事件。APP 只通过事件管理状态，不需要接触裸指针
};

// APP 模块对外接口
bool app_task_init();
bool app_post_event(AppEvent event);