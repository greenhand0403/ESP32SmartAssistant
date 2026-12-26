#pragma once
#include <Arduino.h>
bool asr_recognize(const int16_t *pcm, size_t samples, String &text);