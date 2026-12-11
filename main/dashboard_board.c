#include "dashboard_board.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "DASH_BOARD";
static esp_lcd_panel_handle_t s_panel;
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_backlight_dev;
static uint8_t s_expander_output = 0x06;

/* Waveshare ESP32-S3-Touch-LCD-7 (not 7B). Verify PCB revision against
 * Waveshare schematic before relying on this provisional pin map. */
#define LCD_W 800
#define LCD_H 480

/* All framebuffer writes and submissions run on the LVGL task. The RGB
 * ISR only advances the completion sequence; a submitted buffer is never
 * modified before the driver signals that the preceding scanout is done. */
static void *s_fb[2];
static unsigned s_back = 1;
static volatile uint32_t s_frame_seq;
static uint32_t s_submit_seq;
static bool s_inflight, s_dirty;
static int64_t s_submit_time;
static bool s_wait_warned;
static uint16_t s_ui_left[LCD_H], s_ui_right[LCD_H];

static bool IRAM_ATTR rgb_frame_done(esp_lcd_panel_handle_t panel,
                                    const esp_lcd_rgb_panel_event_data_t *event,
                                    void *ctx)
{
    (void)panel; (void)event; (void)ctx;
    ++s_frame_seq;
    return false;
}

static void clear_ui_dirty(void)
{
    for (unsigned y = 0; y < LCD_H; ++y) {
        s_ui_left[y] = LCD_W;
        s_ui_right[y] = 0;
    }
}

/* Return false while the previous scanout owns both framebuffers. The
 * caller must not run LVGL flushes or submit video until this returns true. */
bool dashboard_board_frame_begin(void)
{
    if (!s_inflight) return true;
    if (s_frame_seq == s_submit_seq) {
        if (!s_wait_warned && esp_timer_get_time() - s_submit_time > 200000) {
            ESP_LOGW(TAG, "RGB frame completion delayed; preserving buffer ownership");
            s_wait_warned = true;
        }
        return false;
    }
    unsigned front = s_back;
    s_back ^= 1;
    /* Mirror only changed UI spans. Video spans need not be copied:
     * each direct video presentation supplies the latest full rectangle. */
    for (unsigned y = 0; y < LCD_H;) {
        unsigned x = s_ui_left[y], end = s_ui_right[y];
        if (x >= end) { ++y; continue; }
        unsigned rows = 1;
        if (x == 0 && end == LCD_W) {
            while (y + rows < LCD_H && s_ui_left[y + rows] == 0 &&
                   s_ui_right[y + rows] == LCD_W) ++rows;
        }
        size_t off = ((size_t)y * LCD_W + x) * 2;
        memcpy((uint8_t *)s_fb[s_back] + off,
               (uint8_t *)s_fb[front] + off, (size_t)(end - x) * 2 * rows);
        y += rows;
    }
    clear_ui_dirty();
    s_inflight = false;
    return true;
}

esp_err_t dashboard_board_frame_write(int x1, int y1, int x2, int y2,
                                       const void *pixels, bool ui)
{
    if (s_inflight || !s_fb[s_back]) return ESP_ERR_INVALID_STATE;
    if (!pixels || x1 < 0 || y1 < 0 || x2 > LCD_W || y2 > LCD_H ||
        x1 >= x2 || y1 >= y2) return ESP_ERR_INVALID_ARG;
    size_t row = (size_t)(x2 - x1) * 2;
    const uint8_t *src = pixels;
    if (x1 == 0 && x2 == LCD_W) {
        memcpy((uint8_t *)s_fb[s_back] + (size_t)y1 * LCD_W * 2,
               src, row * (y2 - y1));
    }
    for (int y = y1; y < y2; ++y) {
        if (x1 != 0 || x2 != LCD_W) {
            memcpy((uint8_t *)s_fb[s_back] + ((size_t)y * LCD_W + x1) * 2,
                   src, row);
            src += row;
        }
        if (ui) {
            if (x1 < s_ui_left[y]) s_ui_left[y] = x1;
            if (x2 > s_ui_right[y]) s_ui_right[y] = x2;
        }
    }
    s_dirty = true;
    return ESP_OK;
}

void dashboard_board_frame_present(void)
{
    if (!s_dirty || s_inflight) return;
    /* Passing an actual driver framebuffer selects it for the next frame. */
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H,
                                               s_fb[s_back]);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RGB present failed: %s", esp_err_to_name(err));
        return;
    }
    /* Wait for a completion strictly after submission, even if an ISR
     * occurred during draw_bitmap/cache maintenance. */
    s_submit_seq = s_frame_seq;
    s_submit_time = esp_timer_get_time();
    s_wait_warned = false;
    s_inflight = true;
    s_dirty = false;
}

static esp_err_t enable_backlight(void)
{
    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = 8,
        .scl_io_num = 9,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_i2c_bus), TAG, "I2C bus");
    /* CH422G: 0x24 mode register, 0x38 output latch.
       EXIO1 touch reset; EXIO2 backlight enable (provisional). */
    i2c_device_config_t sys_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
                                   .device_address = 0x24, .scl_speed_hz = 100000};
    i2c_device_config_t out_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
                                   .device_address = 0x38, .scl_speed_hz = 100000};
    i2c_master_dev_handle_t sys, out;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &sys_cfg, &sys), TAG, "CH422G mode");
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &out_cfg, &out), TAG, "CH422G output");
    uint8_t mode = 0x01;
    ESP_RETURN_ON_ERROR(i2c_master_transmit(sys, &mode, 1, 100), TAG, "CH422G configure");
    s_backlight_dev = out;
    ESP_RETURN_ON_ERROR(i2c_master_transmit(out, &s_expander_output, 1, 100), TAG, "backlight");
    return ESP_OK;
}

esp_err_t dashboard_board_init(void)
{
    ESP_LOGI(TAG, "Initializing provisional Waveshare 7-inch RGB panel");
    const esp_lcd_rgb_panel_config_t cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = 12000000,
            .h_res = LCD_W, .v_res = LCD_H,
            .hsync_pulse_width = 4, .hsync_back_porch = 8, .hsync_front_porch = 8,
            .vsync_pulse_width = 4, .vsync_back_porch = 16, .vsync_front_porch = 16,
            .flags.pclk_active_neg = true,
        },
        .data_width = 16,
        .num_fbs = 2,
        /* Reduce RGB DMA pressure on PSRAM during Wi-Fi and UI redraws. */
        .bounce_buffer_size_px = LCD_W * 20,
        .hsync_gpio_num = 46, .vsync_gpio_num = 3,
        .de_gpio_num = 5, .pclk_gpio_num = 7,
        .disp_gpio_num = -1,
        .data_gpio_nums = {14, 38, 18, 17, 10, 39, 0, 45,
                          48, 47, 21, 1, 2, 42, 41, 40},
        .flags.fb_in_psram = true,
    };
    ESP_LOGI(TAG, "RGB diagnostic: PCLK=12MHz, bounce=%u lines, 2 PSRAM framebuffers", 20U);
    ESP_RETURN_ON_ERROR(esp_lcd_new_rgb_panel(&cfg, &s_panel), TAG, "RGB panel create");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "RGB reset");
    ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &s_fb[0], &s_fb[1]),
                        TAG, "RGB framebuffers");
    clear_ui_dirty();
    for (unsigned n = 0; n < 2; ++n) {
        uint16_t *pixels = s_fb[n];
        for (unsigned p = 0; p < LCD_W * LCD_H; ++p) pixels[p] = 0x10c4;
    }
    const esp_lcd_rgb_panel_event_callbacks_t callbacks = {
        .on_frame_buf_complete = rgb_frame_done,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_register_event_callbacks(s_panel, &callbacks, NULL),
                        TAG, "RGB completion callback");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "RGB init");
    ESP_LOGI(TAG, "RGB synchronized double framebuffer enabled");
    esp_err_t err = enable_backlight();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Backlight control failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "RGB startup background ready");
    return ESP_OK;
}

esp_err_t dashboard_board_backlight_set(bool enabled)
{
    if (!s_backlight_dev) return ESP_ERR_INVALID_STATE;
    uint8_t output = enabled ? (s_expander_output | 0x04) : (s_expander_output & (uint8_t)~0x04);
    esp_err_t err = i2c_master_transmit(s_backlight_dev, &output, 1, 100);
    if (err == ESP_OK) s_expander_output = output;
    return err;
}

esp_lcd_panel_handle_t dashboard_board_panel(void)
{
    return s_panel;
}

/* GT911: 16-bit register address, high byte first. Polling avoids an
 * unverified interrupt GPIO and leaves the proven RGB wiring untouched. */
static i2c_master_dev_handle_t s_touch;
static bool s_touch_pressed;
static uint16_t s_touch_x, s_touch_y;
static int64_t s_touch_sample_us;

static esp_err_t gt911_read(uint16_t reg, uint8_t *data, size_t len)
{
    uint8_t addr[] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    return i2c_master_transmit_receive(s_touch, addr, sizeof(addr), data, len, 10);
}

static esp_err_t gt911_write(uint16_t reg, uint8_t value)
{
    uint8_t data[] = {(uint8_t)(reg >> 8), (uint8_t)reg, value};
    return i2c_master_transmit(s_touch, data, sizeof(data), 10);
}

esp_err_t dashboard_board_touch_init(void)
{
    const uint8_t addresses[] = {0x5d, 0x14};
    for (size_t i = 0; i < sizeof(addresses); ++i) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addresses[i],
            .scl_speed_hz = 400000,
        };
        i2c_master_dev_handle_t dev = NULL;
        esp_err_t err = i2c_master_bus_add_device(s_i2c_bus, &cfg, &dev);
        if (err != ESP_OK) continue;
        s_touch = dev;
        uint8_t id[4] = {0};
        err = gt911_read(0x8140, id, sizeof(id));
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "GT911 detected at 0x%02x, product ID: %c%c%c%c",
                     addresses[i], id[0], id[1], id[2], id[3]);
            return ESP_OK;
        }
        s_touch = NULL;
        i2c_master_bus_rm_device(dev);
    }
    ESP_LOGW(TAG, "GT911 not detected at 0x5d or 0x14");
    return ESP_ERR_NOT_FOUND;
}

bool dashboard_board_touch_read(uint16_t *x, uint16_t *y)
{
    if (!s_touch) return false;
    uint8_t status = 0;
    int64_t now = esp_timer_get_time();
    if (gt911_read(0x814e, &status, 1) == ESP_OK && (status & 0x80)) {
        unsigned count = status & 0x0f;
        if (!count) {
            s_touch_pressed = false;
            s_touch_sample_us = now;
        } else if (count <= 5) {
            uint8_t point[8] = {0};
            if (gt911_read(0x814f, point, sizeof(point)) == ESP_OK) {
                uint16_t px = (uint16_t)point[1] | ((uint16_t)point[2] << 8);
                uint16_t py = (uint16_t)point[3] | ((uint16_t)point[4] << 8);
                if (px < LCD_W && py < LCD_H) {
                    s_touch_x = px;
                    s_touch_y = py;
                    s_touch_pressed = true;
                    s_touch_sample_us = now;
                }
            }
        }
        (void)gt911_write(0x814e, 0);
    }
    /* No new GT911 sample is not a finger-up event. Preserve a held
     * coordinate between reports, with a bounded lost-report timeout. */
    if (s_touch_pressed && now - s_touch_sample_us > 120000)
        s_touch_pressed = false;
    *x = s_touch_x;
    *y = s_touch_y;
    return s_touch_pressed;
}

esp_err_t dashboard_board_rgb_restart(void)
{
    return s_panel ? esp_lcd_rgb_panel_restart(s_panel) : ESP_ERR_INVALID_STATE;
}
