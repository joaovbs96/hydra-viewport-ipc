// One channel of a picture in 8 bits, as every way of a frame to the main process has it.
#pragma once
#include <cstdint>

inline uint8_t EightBits(float v) { return (uint8_t)(v > 0 ? v < 1 ? v * 255.0f + 0.5f : 255.0f : 0.0f); }  // NaN: 0
