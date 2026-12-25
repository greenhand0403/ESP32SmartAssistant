#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"
// net_task 每次读 1024B 大小的块数据
constexpr size_t MP3_BLOCK_BYTES = 1024;
// 一共有 16 个用于 MP3 网络数据的缓冲块，一共是 16 * 1024B 大小
// 如果是 32kbps 的音频，则速度为 32k/8=4kB/s，16kB 缓冲大小就能缓冲 4s 音频
constexpr size_t MP3_RING_BLOCKS = 16;
constexpr uint16_t MP3_STREAM_ERROR = UINT16_MAX;

struct Mp3Block
{
    uint16_t bytes; // 1..1024 有效数据, 0 EOF, UINT16_MAX ERROR
    uint8_t data[MP3_BLOCK_BYTES];
};

bool mp3_buffer_init();
bool mp3_send_block(const Mp3Block &block, TickType_t wait);
bool mp3_receive_block(Mp3Block &block, TickType_t wait);
UBaseType_t mp3_waiting_blocks();