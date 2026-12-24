#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

constexpr size_t MP3_BLOCK_BYTES = 1024;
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