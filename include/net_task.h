#pragma once
#include <Arduino.h>
// 返回 true 后指针交给 NET，REC 不再访问或释放；false 仍由 REC 释放
bool net_request_asr(int16_t *pcm, size_t samples);
bool net_task_init();
bool net_request_mp3();