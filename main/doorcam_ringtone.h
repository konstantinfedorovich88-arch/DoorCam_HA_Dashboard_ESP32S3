#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"
#define DC_RING_COUNT 5
#define DC_RING_BLOCK 160
#define DC_RING_MAX_BYTES 320000
void dc_ring_init(void);
unsigned dc_ring_choice(void);
unsigned dc_ring_volume(void);
bool dc_ring_custom_available(void);
esp_err_t dc_ring_settings(unsigned melody,unsigned volume);
esp_err_t dc_ring_upload(const uint8_t *wav,size_t len);
void dc_ring_fill(unsigned phase,unsigned melody,int16_t out[DC_RING_BLOCK]);
bool dashboard_audio_preview(void);
bool dashboard_audio_busy(void);
