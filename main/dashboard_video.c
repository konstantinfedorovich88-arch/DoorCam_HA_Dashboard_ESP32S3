#include "dashboard_video.h"
#include "dashboard_usb.h"
#include "doorcam_talk_wire.h"
#include "eez_ui/fonts.h"
#include "dashboard_wifi.h"
#include "dashboard_board.h"
#include "sdkconfig.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <strings.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"
#include "esp_jpeg_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>

#ifndef CONFIG_DASH_VIDEO_URL
#define CONFIG_DASH_VIDEO_URL "http://192.168.0.215:1984/api/stream.mjpeg?src=doorcam_s3"
#endif
#define JPEG_CAP (128 * 1024)
#define PIXEL_CAP (640 * 480 * 2)
static const char *TAG = "DASH_VIDEO";
static lv_obj_t *panel, *image, *status, *back_button;
static lv_obj_t *call_title, *answer_button, *reject_button, *reject_text;
static unsigned call_id, ignored_id;
static bool answered, active_call,call_audio_ready;
static uint32_t call_audio_started;
static lv_obj_t *mic_button,*mic_label;
static unsigned manual_id,manual_seq,manual_ui_state;
static uint32_t manual_started;
static bool manual_active;
static void manual_toggle(lv_event_t *event);
static void manual_stop(bool failed);
static lv_obj_t *call_button(const char *,int,uint32_t,lv_event_cb_t,lv_obj_t **);
extern void dashboard_screen_touch_activity(void);
extern void dashboard_sound_get(unsigned *vol,unsigned *mic);
extern void dashboard_audio_stream_set(unsigned mode,unsigned vol,unsigned mic_gain);
extern int dashboard_audio_stream_state(void);

static lv_timer_t *timer;
static SemaphoreHandle_t lock;
static atomic_bool wanted, running;
static TaskHandle_t rx_handle;
static bool rx_caps;
static atomic_bool rx_finished;
static uint8_t *decoded, *displayed;
static unsigned width, height;
static unsigned canvas_width, canvas_height;
static bool direct_valid, direct_dirty;
static unsigned direct_redraws, direct_errors;
static uint32_t direct_last;
static unsigned direct_max_ms;
static uint32_t refresh_last;
static unsigned refresh_max_ms, refresh_calls, swap_count, copy_count;
static bool pending;
static uint8_t *latest_jpeg;
static unsigned latest_len;
static atomic_bool decoder_running;
static atomic_uint received, replaced, decoded_count, shown, decode_us, copy_us, decode_errors;
static uint32_t perf_last;
static char message[64] = "Connecting...";

static void report(const char *text)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(message, sizeof(message), "%s", text);
    xSemaphoreGive(lock);
}

/* The decoder is owned by exactly one worker per player session. */
static jpeg_dec_handle_t fast_decoder;
static bool fast_disabled;
static unsigned fast_failures;

static void close_fast_decoder(void)
{
    if (fast_decoder) jpeg_dec_close(fast_decoder);
    fast_decoder = NULL;
}

static bool decode_fast(uint8_t *jpeg, unsigned len, unsigned *w, unsigned *h)
{
    if (fast_disabled) return false;
    jpeg_error_t err;
    if (!fast_decoder) {
        jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
        config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        err = jpeg_dec_open(&config, &fast_decoder);
        if (err != JPEG_ERR_OK) {
            ESP_LOGW(TAG, "esp_new_jpeg open failed: %d; using esp_jpeg", (int)err);
            close_fast_decoder();
            fast_disabled = true;
            return false;
        }
    }
    jpeg_dec_io_t io = { .inbuf = jpeg, .inbuf_len = (int)len, .outbuf = decoded };
    jpeg_dec_header_info_t info = {0};
    int out_len = 0;
    err = jpeg_dec_parse_header(fast_decoder, &io, &info);
    if (err == JPEG_ERR_OK && info.width && info.height &&
        info.width <= 640 && info.height <= 420 &&
        jpeg_dec_get_outbuf_len(fast_decoder, &out_len) == JPEG_ERR_OK &&
        out_len > 0 && (size_t)out_len <= PIXEL_CAP &&
        (size_t)out_len == (size_t)info.width * info.height * 2) {
        err = jpeg_dec_process(fast_decoder, &io);
        if (err == JPEG_ERR_OK) {
            *w = info.width;
            *h = info.height;
            fast_failures = 0;
            return true;
        }
    }
    if (++fast_failures >= 3) fast_disabled = true;
    ESP_LOGW(TAG, "esp_new_jpeg frame failed: %d; fallback%s", (int)err,
             fast_disabled ? " for this session" : "");
    close_fast_decoder();
    return false;
}

static atomic_uint fast_count, legacy_count;

static void decode(uint8_t *jpeg, unsigned len)
{
    int64_t start = esp_timer_get_time();
    unsigned w = 0, h = 0;
    if (decode_fast(jpeg, len, &w, &h)) {
        atomic_fetch_add(&fast_count, 1);
    } else {
        esp_jpeg_image_cfg_t cfg = {
            .indata = jpeg, .indata_size = len,
            .outbuf = decoded, .outbuf_size = PIXEL_CAP,
            .out_format = JPEG_IMAGE_FORMAT_RGB565,
            .out_scale = JPEG_IMAGE_SCALE_0,
        };
        esp_jpeg_image_output_t info = {0};
        if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK ||
            !info.width || !info.height || info.width > 640 || info.height > 420 ||
            (size_t)info.width * info.height * 2 > PIXEL_CAP ||
            esp_jpeg_decode(&cfg, &info) != ESP_OK) {
            atomic_fetch_add(&decode_errors, 1);
            return;
        }
        w = info.width;
        h = info.height;
        atomic_fetch_add(&legacy_count, 1);
    }
    atomic_fetch_add(&decode_us, (unsigned)(esp_timer_get_time() - start));
    atomic_fetch_add(&decoded_count, 1);
    xSemaphoreTake(lock, portMAX_DELAY);
    width = w;
    height = h;
    pending = true;
    message[0] = 0;
    xSemaphoreGive(lock);
}

/* Nonblocking connect with bounded timeout. */
static int tcp_connect(const char *host, unsigned port)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { ESP_LOGW(TAG, "TCP probe socket: errno=%d", errno); return -1; }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        ESP_LOGW(TAG, "TCP probe setup failed: errno=%d", errno);
        close(fd);
        return -1;
    }
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    int error = rc == 0 ? 0 : errno;
    if (rc < 0 && error == EINPROGRESS) {
        fd_set writes;
        FD_ZERO(&writes);
        FD_SET(fd, &writes);
        struct timeval timeout = { .tv_sec = 5 };
        rc = select(fd + 1, NULL, &writes, NULL, &timeout);
        if (rc > 0) {
            socklen_t len = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0)
                error = errno;
        } else error = rc == 0 ? ETIMEDOUT : errno;
    }
    ESP_LOGI(TAG, "TCP connect %s:%u: errno=%d (%s)", host, port, error, strerror(error));
    if (error || fcntl(fd, F_SETFL, 0) < 0) { close(fd); return -1; }
    struct timeval timeout = { .tv_sec = 5 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
        close(fd); return -1;
    }
    return fd;
}

/* Local IPv4 HTTP/1.0 stream: no chunk framing in JPEG payload. */
static int open_mjpeg(void)
{
    const char *url = CONFIG_DASH_VIDEO_URL;
    char host[16], request[512], line[512];
    unsigned port = 80;
    if (strncmp(url, "http://", 7) != 0) return -1;
    const char *authority = url + 7;
    const char *path = strchr(authority, '/');
    if (!path) return -1;
    const char *colon = memchr(authority, ':', path - authority);
    size_t len = (colon ? colon : path) - authority;
    if (!len || len >= sizeof(host)) return -1;
    memcpy(host, authority, len);
    host[len] = 0;
    if (colon) {
        char *end;
        unsigned long value = strtoul(colon + 1, &end, 10);
        if (end != path || value == 0 || value > 65535) return -1;
        port = (unsigned)value;
    }
    int n = snprintf(request, sizeof(request),
                     "GET %s HTTP/1.0\r\nHost: %s:%u\r\nUser-Agent: DoorCam-S3\r\nConnection: close\r\n\r\n",
                     path, host, port);
    if (n <= 0 || (size_t)n >= sizeof(request)) return -1;
    int fd = tcp_connect(host, port);
    if (fd < 0) return -1;
    for (int sent = 0; sent < n;) {
        int count = send(fd, request + sent, n - sent, 0);
        if (count <= 0) goto fail;
        sent += count;
    }
    unsigned used = 0, total = 0;
    bool first = true;
    int code = 0;
    int64_t deadline = esp_timer_get_time() + 5000000;
    while (atomic_load(&wanted) && total++ < 8192 && esp_timer_get_time() < deadline) {
        char c;
        if (recv(fd, &c, 1, 0) != 1) goto fail;
        if (c != '\n') {
            if (used >= sizeof(line) - 1) goto fail;
            line[used++] = c;
            continue;
        }
        if (used && line[used - 1] == '\r') --used;
        line[used] = 0;
        if (first) {
            first = false;
            if (sscanf(line, "HTTP/%*s %d", &code) != 1 || code != 200) {
                ESP_LOGW(TAG, "HTTP response: %s", line);
                goto fail;
            }
        } else if (!used) {
            ESP_LOGI(TAG, "HTTP status=%d (raw TCP)", code);
            return fd;
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            ESP_LOGW(TAG, "Unsupported HTTP transfer encoding: %s", line);
            goto fail;
        }
        used = 0;
    }
fail:
    ESP_LOGW(TAG, "Raw HTTP setup failed: errno=%d", errno);
    close(fd);
    return -1;
}

/* Three compressed buffers: network assembly, latest complete frame,
 * and decoder-owned frame. Ownership swaps under the short mutex. */
static void decoder_task(void *arg)
{
    uint8_t *local = arg;
    while (atomic_load(&wanted)) {
        unsigned len = 0;
        xSemaphoreTake(lock, portMAX_DELAY);
        if (!pending && latest_len) {
            uint8_t *old = local;
            local = latest_jpeg;
            latest_jpeg = old;
            len = latest_len;
            latest_len = 0;
        }
        xSemaphoreGive(lock);
        if (len) decode(local, len);
        else vTaskDelay(pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1);
    }
    close_fast_decoder();
    heap_caps_free(local);
    atomic_store(&decoder_running, false);
    /* RX owns the task handle and deletes it after the decoder releases its frame.
     * Both tasks are pinned to core 0; RX has higher priority. */
    for (;;) vTaskSuspend(NULL);
}

extern void dashboard_usb_video_request(bool enable);
extern size_t dashboard_usb_video_read(uint8_t *dst,size_t cap);
static void video_task(void *arg)
{
    (void)arg;
    uint8_t *jpeg=heap_caps_malloc(JPEG_CAP,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(jpeg) {
        report("Waiting for USB camera...");
        dashboard_usb_video_request(true);
        while(atomic_load(&wanted)) {
            xSemaphoreTake(lock,portMAX_DELAY);
            bool ready=!pending;
            xSemaphoreGive(lock);
            size_t n=ready?dashboard_usb_video_read(jpeg,JPEG_CAP):0;
            if(n) {
                atomic_fetch_add(&received,1);
                decode(jpeg,n);
            } else vTaskDelay(pdMS_TO_TICKS(10)?pdMS_TO_TICKS(10):1);
        }
    } else report("Not enough USB video memory");
    dashboard_usb_video_request(false);
    close_fast_decoder();
    heap_caps_free(jpeg);
    atomic_store(&wanted,false);
    atomic_store(&rx_finished,true);
    for(;;) vTaskSuspend(NULL);
}

/* Called only by the LVGL task after lv_timer_handler has completed.
 * The LCD driver copies a packed RGB565 rectangle into its RGB framebuffer.
 * No LVGL image draw or intermediate partial-render buffers are needed. */
void dashboard_video_after_ui(void)
{
    if (!panel || !lock || !atomic_load(&wanted)) return;
    bool new_frame = false;
    if (xSemaphoreTake(lock, 0) == pdTRUE) {
        if (pending) {
            if (width == 640 && height == 360) {
                if (canvas_width || canvas_height) lv_obj_set_hidden(image, true);
                uint8_t *old = displayed;
                displayed = decoded;
                decoded = old;
                pending = false;
                new_frame = direct_valid = true;
                ++swap_count;
            } else {
                /* Preserve the existing Canvas path for other resolutions. */
                lv_obj_set_hidden(image, false);
                if (direct_valid) {
                    direct_valid = false;
                    lv_obj_invalidate(panel);
                }
            if (pending) {
                int64_t start = esp_timer_get_time();
                uint32_t stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
                if ((size_t)stride * height <= PIXEL_CAP) {
                    /* LVGL draws synchronously on its own task; the decoder never
                     * writes the displayed buffer. Swap only inside the LVGL timer,
                     * after the preceding draw has returned. For padded rows retain
                     * the existing safe copy path. */
                    if (stride == width * 2) {
                        uint8_t *old = displayed;
                        displayed = decoded;
                        decoded = old;
                        ++swap_count;
                        lv_canvas_set_buffer(image, displayed, width, height, LV_COLOR_FORMAT_RGB565);
                    } else {
                        for (unsigned y = 0; y < height; ++y)
                            memcpy(displayed + y * stride, decoded + y * width * 2, width * 2);
                        ++copy_count;
                        lv_canvas_set_buffer(image, displayed, width, height, LV_COLOR_FORMAT_RGB565);
                    }
                    if (canvas_width != width || canvas_height != height) {
                        canvas_width = width;
                        canvas_height = height;
                        lv_obj_align(image, LV_ALIGN_CENTER, 0, 18);
                    }
                    lv_obj_invalidate(image);
                    atomic_fetch_add(&shown, 1);
                    atomic_fetch_add(&copy_us, (unsigned)(esp_timer_get_time() - start));
                }
                pending = false;
            }
        
            }
        }
        xSemaphoreGive(lock);
    }
    if (!direct_valid || (!new_frame && !direct_dirty)) return;
    if (canvas_width || canvas_height) {
        lv_obj_set_hidden(image, true);
        canvas_width = canvas_height = 0;
    }
    direct_dirty = false;
    int64_t start = esp_timer_get_time();
    esp_err_t err = dashboard_board_frame_write(80, 78, 720, 438, displayed, false);
    if (err == ESP_OK) {
        if (new_frame) {
            uint32_t now = lv_tick_get();
            if (direct_last && now - direct_last > direct_max_ms)
                direct_max_ms = now - direct_last;
            direct_last = now;
            atomic_fetch_add(&shown, 1);
            atomic_fetch_add(&copy_us, (unsigned)(esp_timer_get_time() - start));
        } else ++direct_redraws;
    } else {
        ++direct_errors;
        direct_dirty = true;
        ESP_LOGW(TAG, "Direct LCD draw failed: %s", esp_err_to_name(err));
    }
}

/* LVGL may repaint the opaque player background on UI changes. Restore
 * the last direct frame after any overlapping UI flush. */
void dashboard_video_ui_flushed(const lv_area_t *area)
{
    (void)area;
    /* The alternate LCD buffer may contain an older video frame even if
     * the UI flush does not overlap the video rectangle. */
    if (panel && direct_valid) direct_dirty = true;
}

static void refresh(lv_timer_t *t)
{
    (void)t;
    if (rx_handle && atomic_load(&rx_finished) && eTaskGetState(rx_handle) == eSuspended) {
        if (rx_caps) vTaskDeleteWithCaps(rx_handle);
        else vTaskDelete(rx_handle);
        rx_handle = NULL;
        atomic_store(&running, false);
        ESP_LOGI(TAG, "RX worker stopped");
    }
    if (!panel) {
        if (!atomic_load(&running) && timer) {
            lv_timer_delete(timer);
            timer = NULL;
        }
        return;
    }
    uint32_t tick = lv_tick_get();
    uint32_t interval = tick - refresh_last;
    refresh_last = tick;
    if (interval > refresh_max_ms) refresh_max_ms = interval;
    ++refresh_calls;
    if (xSemaphoreTake(lock, 0) != pdTRUE) return;
    if (strcmp(lv_label_get_text(status), message) != 0) lv_label_set_text(status, message);
    xSemaphoreGive(lock);
    uint32_t now = lv_tick_get();
    uint32_t elapsed = now - perf_last;
    if (elapsed >= 10000) {
        perf_last = now;
        unsigned rx = atomic_exchange(&received, 0), drop = atomic_exchange(&replaced, 0);
        unsigned dec = atomic_exchange(&decoded_count, 0), out = atomic_exchange(&shown, 0);
        unsigned du = atomic_exchange(&decode_us, 0), cu = atomic_exchange(&copy_us, 0);
        ESP_LOGI(TAG, "PERF rx=%u decoded=%u shown=%u dropped=%u errors=%u fps=%.1f decode_avg_us=%u canvas_avg_us=%u fast=%u legacy=%u swaps=%u copies=%u refresh_calls=%u refresh_max_ms=%u direct_redraws=%u lcd_errors=%u frame_max_ms=%u",
                 rx, dec, out, drop, atomic_exchange(&decode_errors, 0), out * 1000.0 / elapsed,
                 dec ? du / dec : 0, out ? cu / out : 0,
                 atomic_exchange(&fast_count, 0), atomic_exchange(&legacy_count, 0),
                 swap_count, copy_count, refresh_calls, refresh_max_ms,
                 direct_redraws, direct_errors, direct_max_ms);
        direct_redraws = direct_errors = direct_max_ms = 0;
        swap_count = copy_count = refresh_calls = refresh_max_ms = 0;
    }
}

bool dashboard_video_active(void) { return panel != NULL; }

static void close_player(lv_event_t *event)
{
    (void)event;
    if(!panel)return;
    manual_stop(false);
    if(call_id){
        dashboard_usb_call_reply(call_id,false);
        ignored_id=call_id;
        ESP_LOGI(TAG,"Call ended id=%u",call_id);
    }
    call_id=0;answered=active_call=call_audio_ready=false;
    dashboard_audio_stream_set(0,0,0);
    dashboard_usb_video_request(false);
    atomic_store(&wanted, false);
    /* Keep the timer alive until the RX worker has been reaped. */
    lv_obj_delete(panel);
    panel = image = status = back_button = NULL;
    call_title=answer_button=reject_button=reject_text=NULL;
    mic_button=mic_label=NULL;
    direct_valid = direct_dirty = false;
    /* Replace the video rectangle in both physical buffers on return. */
    lv_obj_invalidate(lv_screen_active());
}

void dashboard_video_open(lv_event_t *event)
{
    (void)event;
    ESP_LOGI(TAG, "Open requested: panel=%d running=%d", panel != NULL, atomic_load(&running));
    if (panel || atomic_load(&running)) return;
    if (timer) { lv_timer_delete(timer); timer = NULL; }
    if (!lock) lock = xSemaphoreCreateMutex();
    if (!lock) { ESP_LOGE(TAG, "Cannot allocate player mutex"); return; }
    if (!decoded) decoded = heap_caps_aligned_alloc(64, PIXEL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!displayed) displayed = heap_caps_aligned_alloc(64, PIXEL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    panel = lv_obj_create(lv_layer_top());
    lv_obj_set_size(panel, 800, 480);
    lv_obj_center(panel);
    lv_obj_set_scrollable(panel, false);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_radius(panel, 0, 0);
    lv_obj_t *back = back_button = lv_button_create(panel);
    lv_obj_set_size(back, 100, 44);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_obj_add_event_cb(back, close_player, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(back);
    lv_label_set_text(label, LV_SYMBOL_LEFT " Back");
    lv_obj_center(label);
    image = lv_canvas_create(panel);
    lv_obj_set_hidden(image, true);
    status = lv_label_create(panel);
    lv_obj_set_style_text_color(status, lv_color_white(), 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 20);
    if (!decoded || !displayed) {
        ESP_LOGE(TAG, "Cannot allocate RGB565 buffers");
        lv_label_set_text(status, "Not enough PSRAM");
        return;
    }
    mic_button=call_button("Микрофон: выкл",602,0x34465b,manual_toggle,&mic_label);
    lv_obj_set_width(mic_button,190);
    lv_obj_set_width(status,420);
    lv_obj_set_style_text_align(status,LV_TEXT_ALIGN_CENTER,0);
    lv_label_set_long_mode(status,LV_LABEL_LONG_DOT);
    manual_id=0;manual_active=false;manual_ui_state=0;
    pending = false;
    fast_disabled = false;
    fast_failures = 0;
    atomic_store(&fast_count, 0);
    atomic_store(&legacy_count, 0);
    report("Connecting...");
    perf_last = refresh_last = lv_tick_get();
    canvas_width = canvas_height = 0;
    direct_valid = direct_dirty = false;
    direct_redraws = direct_errors = direct_max_ms = direct_last = 0;
    swap_count = copy_count = refresh_calls = refresh_max_ms = 0;
    atomic_store(&received, 0); atomic_store(&replaced, 0);
    atomic_store(&decoded_count, 0); atomic_store(&shown, 0);
    atomic_store(&decode_us, 0); atomic_store(&copy_us, 0); atomic_store(&decode_errors, 0);
    timer = lv_timer_create(refresh, 10, NULL);
    atomic_store(&wanted, true);
    atomic_store(&running, true);
    atomic_store(&rx_finished, false);
    rx_handle = NULL;
    rx_caps = false;
    BaseType_t created = pdFAIL;
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM_XIP_FROM_PSRAM
    created = xTaskCreatePinnedToCoreWithCaps(video_task, "doorcam_video", 8192,
                                             NULL, 4, &rx_handle, 0,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rx_caps = created == pdPASS;
#endif
    if (created != pdPASS) {
        created = xTaskCreatePinnedToCore(video_task, "doorcam_video", 8192,
                                          NULL, 4, &rx_handle, 0);
    }
    if (created != pdPASS) {
        rx_handle = NULL;
        atomic_store(&running, false);
        atomic_store(&wanted, false);
        ESP_LOGE(TAG, "RX task creation failed: internal=%u largest=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        report("Cannot start video task");
    } else {
        ESP_LOGI(TAG, "RX stack: %s", rx_caps ? "PSRAM" : "internal RAM");
    }
    ESP_LOGI(TAG, "Player opened");
}



static void call_answer(lv_event_t *event)
{
    (void)event;
    if(!call_id || answered)return;
    if(dashboard_audio_stream_state()<0){
        lv_label_set_text(call_title,"Ошибка звука");
        return;
    }
    answered=true;
    dashboard_usb_call_reply(call_id,true);
    lv_obj_set_hidden(answer_button,true);
    lv_label_set_text(call_title,"Соединение...");
    lv_label_set_text(reject_text,"Завершить");
    ESP_LOGI(TAG,"Call answer id=%u",call_id);
}
static lv_obj_t *call_button(const char *txt,int x,uint32_t color,lv_event_cb_t cb,lv_obj_t **label_out)
{
    lv_obj_t *b=lv_button_create(panel);
    lv_obj_set_size(b,170,48);
    lv_obj_set_pos(b,x,10);
    lv_obj_set_style_bg_color(b,lv_color_hex(color),0);
    lv_obj_add_event_cb(b,cb,LV_EVENT_CLICKED,NULL);
    lv_obj_t *l=lv_label_create(b);
    lv_obj_set_style_text_font(l,&ui_font_roboto,0);
    lv_label_set_text(l,txt);lv_obj_center(l);
    if(label_out)*label_out=l;
    return b;
}
/* UI task only. Reuse the existing video surface so direct RGB565 writes never
 * cover the controls: all call widgets are above y=78. */
void dashboard_video_call_poll(void)
{
    unsigned wire=dashboard_usb_call_state(),id=wire>>2,st=wire&3;
    if(!dashboard_usb_call_connected())ignored_id=0;
    if(call_id && (id!=call_id || st==0 || (active_call && st!=2))){
        close_player(NULL);
    }
    if(st==1 && id && id!=ignored_id && !call_id) {
        manual_stop(false);
        dashboard_screen_touch_activity();
        if(!panel)dashboard_video_open(NULL);
        if(panel) {
            call_id=id;answered=active_call=call_audio_ready=false;
            lv_obj_set_hidden(back_button,true);
            lv_obj_set_hidden(status,true);
            if(mic_button)lv_obj_set_hidden(mic_button,true);
            call_title=lv_label_create(panel);
            lv_obj_set_style_text_font(call_title,&ui_font_roboto,0);
            lv_obj_set_style_text_color(call_title,lv_color_white(),0);
            lv_obj_set_pos(call_title,16,23);
            lv_label_set_text(call_title,"Входящий вызов");
            answer_button=call_button("Ответить",435,0x16803f,call_answer,NULL);
            reject_button=call_button("Отклонить",615,0xb83232,close_player,&reject_text);
            ESP_LOGI(TAG,"Incoming call id=%u",id);
        }
    }
    int audio_state=dashboard_audio_stream_state();
    if(call_id && answered && st==2 && id==call_id && !active_call){
        active_call=true;
        call_audio_started=lv_tick_get();
        lv_label_set_text(call_title,"Подключение звука");
        ESP_LOGI(TAG,"Call remote connected id=%u",id);
    }
    if(call_id && active_call){
        if(audio_state<0 || (!call_audio_ready && lv_tick_elaps(call_audio_started)>=4000)){
            ESP_LOGE(TAG,"Call audio unavailable id=%u state=%d",call_id,audio_state);
            close_player(NULL);
        }else if(audio_state==3 && !call_audio_ready){
            call_audio_ready=true;
            lv_label_set_text(call_title,"Разговор");
            ESP_LOGI(TAG,"Call duplex ready id=%u",id);
        }
    }
    if(manual_id){
        unsigned state=dashboard_usb_manual_talk_state(manual_id);
        if(!panel || call_id || !atomic_load(&wanted))manual_stop(false);
        else if(audio_state<0)manual_stop(true);
        else if(state==DC_TALK_ON){
            if(!manual_active){
                manual_active=true; /* P4 has accepted; request local duplex next. */
                manual_started=lv_tick_get();
            }
            if(audio_state==3 && manual_ui_state!=2){
                manual_ui_state=2;
                lv_label_set_text(mic_label,"Микрофон: вкл");
                lv_obj_set_style_bg_color(mic_button,lv_color_hex(0x16803f),0);
                ESP_LOGI(TAG,"Manual talk duplex ready id=%u",manual_id);
            }else if(audio_state!=3 && lv_tick_elaps(manual_started)>=4000)manual_stop(true);
        } else if(state==DC_TALK_DENIED || manual_active || lv_tick_elaps(manual_started)>=4000){
            manual_stop(true);
        }
    }else if(panel && !call_id && mic_button && audio_state==-1 && manual_ui_state!=3){
        manual_stop(true);
    }
    unsigned vol,mic;dashboard_sound_get(&vol,&mic);
    unsigned mode=panel?(call_id?(active_call?3:answered?1:2):manual_active?3:1):0;
    dashboard_audio_stream_set(mode,vol,mic);
}

static void manual_stop(bool failed)
{
    if(manual_id){
        dashboard_usb_manual_talk(manual_id,false);
        ESP_LOGI(TAG,"Manual talk stopped id=%u failed=%d",manual_id,failed);
    }
    manual_id=0;manual_active=false;
    unsigned next=failed?3:0;
    if(mic_button && mic_label && manual_ui_state!=next){
        lv_label_set_text(mic_label,failed?"Недоступно":"Микрофон: выкл");
        lv_obj_set_style_bg_color(mic_button,lv_color_hex(failed?0xb83232:0x34465b),0);
    }
    manual_ui_state=next;
}

static void manual_toggle(lv_event_t *event)
{
    (void)event;
    if(!panel || call_id)return;
    if(manual_id){
        manual_stop(false);
        unsigned vol,mic;dashboard_sound_get(&vol,&mic);
        dashboard_audio_stream_set(1,vol,mic);
        return;
    }
    if(!atomic_load(&wanted) || !dashboard_usb_call_connected() || (dashboard_usb_call_state()&3) ||
       dashboard_audio_stream_state()==-1){
        manual_stop(true);return;
    }
    manual_seq=(manual_seq+1)&DC_TALK_ID_MAX;
    if(!manual_seq)manual_seq=1;
    manual_id=manual_seq;
    manual_started=lv_tick_get();
    manual_ui_state=1;
    dashboard_usb_manual_talk(manual_id,true);
    lv_label_set_text(mic_label,"Соединение...");
    lv_obj_set_style_bg_color(mic_button,lv_color_hex(0xb7791f),0);
    ESP_LOGI(TAG,"Manual talk requested id=%u",manual_id);
}

