#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board_audio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t board_i2s_init_profile(board_audio_profile_t profile);
esp_err_t board_i2s_deinit(void);
/* DMA transfers use packed signed 16-bit mono samples, including in 32-bit wire slots. */
esp_err_t board_i2s_read_mono_i16(int16_t *dest, size_t max_samples, size_t *samples_read, uint32_t timeout_ms);
esp_err_t board_i2s_write_mono_i16(const int16_t *src, size_t samples, size_t *samples_written, uint32_t timeout_ms);
/* The exclusive TX owner calls this after its final samples and before disabling playback. */
esp_err_t board_i2s_drain_tx(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
