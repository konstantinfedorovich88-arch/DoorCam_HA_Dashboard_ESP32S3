#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "doorcam_adpcm.h"
void dashboard_usb_video_request(bool enable);
size_t dashboard_usb_video_read(uint8_t *dst,size_t cap);
bool dashboard_usb_audio_read(int16_t *pcm);
void dashboard_usb_audio_send(const int16_t *pcm);
unsigned dashboard_usb_audio_buffered(void);
void dashboard_usb_audio_clear(void);
/* State 0 idle, 1 ringing, 2 answered by P4. Wire state expires on link loss. */
uint32_t dashboard_usb_call_state(void);
void dashboard_usb_call_reply(unsigned id,bool accept);
bool dashboard_usb_call_connected(void);
/* Manual talk, independent of a physical incoming call. */
void dashboard_usb_manual_talk(unsigned id,bool enable);
unsigned dashboard_usb_manual_talk_state(unsigned id); /* 0 pending/off, 1 confirmed, 2 denied/lost */
