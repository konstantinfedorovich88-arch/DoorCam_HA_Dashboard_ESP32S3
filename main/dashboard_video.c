#include "dashboard_video.h"
#include "dashboard_wifi.h"
#include "sdkconfig.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
static lv_obj_t *panel, *image, *status;
static lv_timer_t *timer;
static SemaphoreHandle_t lock;
static atomic_bool wanted, running;
static uint8_t *decoded, *displayed;
static unsigned width, height;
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

static void decode(uint8_t *jpeg, unsigned len)
{
    esp_jpeg_image_cfg_t cfg = {
        .indata = jpeg, .indata_size = len,
        .outbuf = decoded, .outbuf_size = PIXEL_CAP,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
    };
    esp_jpeg_image_output_t info = {0};
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK ||
        !info.width || !info.height || info.width > 640 || info.height > 420 ||
        (size_t)info.width * info.height * 2 > PIXEL_CAP) return;
    /* Only the decoder writes decoded; UI reads it only when pending. */
    int64_t start = esp_timer_get_time();
    if (esp_jpeg_decode(&cfg, &info) != ESP_OK) {
        atomic_fetch_add(&decode_errors, 1);
        return;
    }
    atomic_fetch_add(&decode_us, (unsigned)(esp_timer_get_time() - start));
    atomic_fetch_add(&decoded_count, 1);
    xSemaphoreTake(lock, portMAX_DELAY);
    width = info.width;
    height = info.height;
    pending = true;
    message[0] = 0;
    xSemaphoreGive(lock);
}

/* Compare new TCP connections independently of esp_http_client.
 * Nonblocking connect keeps the worker bounded even on a filtered port. */
static void tcp_probe(const char *host, unsigned port)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { ESP_LOGW(TAG, "TCP probe socket: errno=%d", errno); return; }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        ESP_LOGW(TAG, "TCP probe setup failed: errno=%d", errno);
        close(fd);
        return;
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
    ESP_LOGI(TAG, "TCP probe %s:%u: errno=%d (%s)", host, port, error, strerror(error));
    close(fd);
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
    heap_caps_free(local);
    atomic_store(&decoder_running, false);
    vTaskDelete(NULL);
}

static void video_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "RX worker started: internal=%u largest=%u PSRAM=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    uint8_t *jpeg = heap_caps_malloc(JPEG_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *chunk = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *decoder_buffer = heap_caps_malloc(JPEG_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    latest_jpeg = heap_caps_malloc(JPEG_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    latest_len = 0;
    if (!jpeg || !chunk) {
        ESP_LOGE(TAG, "RX buffers failed: jpeg=%p chunk=%p", jpeg, chunk);
        report("Not enough RX memory");
        goto done;
    }
    bool async_decode = false;
    if (decoder_buffer && latest_jpeg) {
        atomic_store(&decoder_running, true);
        if (xTaskCreatePinnedToCore(decoder_task, "video_decode", 8192, decoder_buffer, 3, NULL, 0) == pdPASS) {
            decoder_buffer = NULL;
            async_decode = true;
        } else atomic_store(&decoder_running, false);
    }
    if (!async_decode) {
        ESP_LOGW(TAG, "Decoder task unavailable: internal=%u largest=%u; using inline decode", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        heap_caps_free(decoder_buffer);
        heap_caps_free(latest_jpeg);
        decoder_buffer = latest_jpeg = NULL;
    }
    ESP_LOGI(TAG, "Decode mode: %s", async_decode ? "latest-frame mailbox" : "inline fallback");
    bool probed = false;
    while (atomic_load(&wanted)) {
        dash_wifi_snapshot_t wifi;
        dash_wifi_snapshot(&wifi);
        if (!wifi.connected || !wifi.ip[0]) {
            report("Waiting for Wi-Fi IPv4");
            ESP_LOGW(TAG, "No Wi-Fi IPv4: %s", wifi.status);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (wifi.scanning) {
            report("Waiting for Wi-Fi scan");
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!probed) {
            probed = true;
            ESP_LOGI(TAG, "Configured video URL: %s", CONFIG_DASH_VIDEO_URL);
            tcp_probe("192.168.0.215", 8123);
            if (atomic_load(&wanted)) tcp_probe("192.168.0.215", 1984);
        }
        if (!atomic_load(&wanted)) break;
        ESP_LOGI(TAG, "HTTP connect attempt from STA %s", wifi.ip);
        report("Connecting...");
        esp_http_client_config_t cfg = {
            .url = CONFIG_DASH_VIDEO_URL, .timeout_ms = 5000, .buffer_size = 4096,
        };
        esp_http_client_handle_t http = esp_http_client_init(&cfg);
        if (http) {
            esp_err_t open_err = esp_http_client_open(http, 0);
            if (open_err == ESP_OK) {
                esp_http_client_fetch_headers(http);
                ESP_LOGI(TAG, "HTTP status=%d", esp_http_client_get_status_code(http));
                if (esp_http_client_get_status_code(http) == 200) {
                    unsigned used = 0;
                    uint8_t prev = 0;
                    while (atomic_load(&wanted)) {
                        int n = esp_http_client_read(http, (char *)chunk, 4096);
                        if (n <= 0) break;
                        for (int i = 0; i < n && atomic_load(&wanted); ++i) {
                            uint8_t b = chunk[i];
                            if (!used) {
                                if (prev == 0xff && b == 0xd8) {
                                    jpeg[0] = 0xff; jpeg[1] = 0xd8; used = 2;
                                }
                            } else if (used >= JPEG_CAP) {
                                used = 0;
                            } else {
                                jpeg[used++] = b;
                                if (prev == 0xff && b == 0xd9) {
                                    atomic_fetch_add(&received, 1);
                                    if (!async_decode) {
                                        xSemaphoreTake(lock, portMAX_DELAY);
                                        bool ready = !pending;
                                        xSemaphoreGive(lock);
                                        if (ready) decode(jpeg, used);
                                        else atomic_fetch_add(&replaced, 1);
                                        used = 0;
                                        prev = b;
                                        continue;
                                    }
                                    xSemaphoreTake(lock, portMAX_DELAY);
                                    if (latest_len) atomic_fetch_add(&replaced, 1);
                                    uint8_t *old = latest_jpeg;
                                    latest_jpeg = jpeg;
                                    jpeg = old;
                                    latest_len = used;
                                    xSemaphoreGive(lock);
                                    used = 0;
                                }
                            }
                            prev = b;
                        }
                    }
                }
                esp_http_client_close(http);
            } else {
                ESP_LOGW(TAG, "HTTP open failed: %s", esp_err_to_name(open_err));
            }
            esp_http_client_cleanup(http);
        }
        if (!atomic_load(&wanted)) break;
        report("Stream unavailable - reconnecting");
        for (int i = 0; i < 10 && atomic_load(&wanted); ++i)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
done:
    atomic_store(&wanted, false);
    while (atomic_load(&decoder_running)) vTaskDelay(1);
    heap_caps_free(decoder_buffer);
    heap_caps_free(latest_jpeg);
    latest_jpeg = NULL;
    heap_caps_free(chunk);
    heap_caps_free(jpeg);
    atomic_store(&running, false);
    vTaskDelete(NULL);
}

static void refresh(lv_timer_t *t)
{
    (void)t;
    if (xSemaphoreTake(lock, 0) != pdTRUE) return;
    if (pending) {
        int64_t start = esp_timer_get_time();
        uint32_t stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
        if ((size_t)stride * height <= PIXEL_CAP) {
            for (unsigned y = 0; y < height; ++y)
                memcpy(displayed + y * stride, decoded + y * width * 2, width * 2);
            lv_canvas_set_buffer(image, displayed, width, height, LV_COLOR_FORMAT_RGB565);
            atomic_fetch_add(&shown, 1);
            atomic_fetch_add(&copy_us, (unsigned)(esp_timer_get_time() - start));
        }
        lv_obj_align(image, LV_ALIGN_CENTER, 0, 18);
        lv_obj_invalidate(image);
        pending = false;
    }
    if (strcmp(lv_label_get_text(status), message) != 0) lv_label_set_text(status, message);
    xSemaphoreGive(lock);
    uint32_t now = lv_tick_get();
    uint32_t elapsed = now - perf_last;
    if (elapsed >= 10000) {
        perf_last = now;
        unsigned rx = atomic_exchange(&received, 0), drop = atomic_exchange(&replaced, 0);
        unsigned dec = atomic_exchange(&decoded_count, 0), out = atomic_exchange(&shown, 0);
        unsigned du = atomic_exchange(&decode_us, 0), cu = atomic_exchange(&copy_us, 0);
        ESP_LOGI(TAG, "PERF rx=%u decoded=%u shown=%u dropped=%u errors=%u fps=%.1f decode_avg_us=%u canvas_avg_us=%u",
                 rx, dec, out, drop, atomic_exchange(&decode_errors, 0), out * 1000.0 / elapsed,
                 dec ? du / dec : 0, out ? cu / out : 0);
    }
}

bool dashboard_video_active(void) { return panel != NULL; }

static void close_player(lv_event_t *event)
{
    (void)event;
    atomic_store(&wanted, false);
    if (timer) { lv_timer_delete(timer); timer = NULL; }
    lv_obj_delete(panel);
    panel = image = status = NULL;
}

void dashboard_video_open(lv_event_t *event)
{
    (void)event;
    ESP_LOGI(TAG, "Open requested: panel=%d running=%d", panel != NULL, atomic_load(&running));
    if (panel || atomic_load(&running)) return;
    if (!lock) lock = xSemaphoreCreateMutex();
    if (!lock) { ESP_LOGE(TAG, "Cannot allocate player mutex"); return; }
    if (!decoded) decoded = heap_caps_malloc(PIXEL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    lv_obj_t *back = lv_button_create(panel);
    lv_obj_set_size(back, 100, 44);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_obj_add_event_cb(back, close_player, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(back);
    lv_label_set_text(label, LV_SYMBOL_LEFT " Back");
    lv_obj_center(label);
    image = lv_canvas_create(panel);
    status = lv_label_create(panel);
    lv_obj_set_style_text_color(status, lv_color_white(), 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 30, 20);
    if (!decoded || !displayed) {
        ESP_LOGE(TAG, "Cannot allocate RGB565 buffers");
        lv_label_set_text(status, "Not enough PSRAM");
        return;
    }
    pending = false;
    report("Connecting...");
    perf_last = lv_tick_get();
    atomic_store(&received, 0); atomic_store(&replaced, 0);
    atomic_store(&decoded_count, 0); atomic_store(&shown, 0);
    atomic_store(&decode_us, 0); atomic_store(&copy_us, 0); atomic_store(&decode_errors, 0);
    timer = lv_timer_create(refresh, 10, NULL);
    atomic_store(&wanted, true);
    atomic_store(&running, true);
    if (xTaskCreatePinnedToCore(video_task, "doorcam_video", 8192, NULL, 4, NULL, 0) != pdPASS) {
        atomic_store(&running, false);
        atomic_store(&wanted, false);
        ESP_LOGE(TAG, "RX task creation failed: internal=%u largest=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        report("Cannot start video task");
    }
    ESP_LOGI(TAG, "Player opened");
}
