#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t audio_i2s_init(void);
esp_err_t audio_i2s_write(const int16_t *samples, size_t frame_count,
                          size_t *frames_written, uint32_t timeout_ms);
void audio_i2s_set_volume(unsigned percent);
esp_err_t audio_i2s_play_startup_tone(void);
