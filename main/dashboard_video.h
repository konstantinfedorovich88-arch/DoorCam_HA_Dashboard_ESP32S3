#pragma once
#include "lvgl.h"
#include <stdbool.h>
void dashboard_video_open(lv_event_t *event);
bool dashboard_video_active(void);

void dashboard_video_after_ui(void);
void dashboard_video_ui_flushed(const lv_area_t *area);


void dashboard_video_call_poll(void);
