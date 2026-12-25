#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

constexpr uint32_t PCM_SAMPLE_RATE = 16000;
constexpr uint32_t PCM_CHANNELS = 2;
constexpr uint32_t PCM_BLOCK_FRAMES = 160;// PCM是16kHz的，所以160帧恰好代表10ms
constexpr uint32_t PCM_RING_BLOCKS = 24;// 缓冲块，总共缓冲24*10=240ms
constexpr uint16_t PCM_STREAM_ERROR = UINT16_MAX; // 告知消费者本次会话处理失败

struct PcmBlock
{
    uint16_t frames; // 0 表示 EOF（本次音频数据结束）
    int16_t samples[PCM_BLOCK_FRAMES * PCM_CHANNELS];
};

bool pcm_buffer_init();
bool pcm_send_block(const PcmBlock &block, TickType_t wait);
bool pcm_receive_block(PcmBlock &block, TickType_t wait);
UBaseType_t pcm_waiting_blocks();