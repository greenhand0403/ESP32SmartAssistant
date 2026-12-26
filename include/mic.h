#pragma once
#include <Arduino.h>
static constexpr uint32_t MIC_RATE = 16000;
static constexpr size_t MIC_FRAMES = 160;
bool mic_init();
void mic_deinit();
bool mic_read_raw(int32_t *interleaved); // MIC_FRAMES × 2 个槽