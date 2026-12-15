#include <string.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"

static const char *TAG = "DASH_USB";
static char line[128];
static size_t used;
static bool overflow;
static atomic_bool person;
static unsigned test_packets, test_errors;
static uint32_t test_hash;
static TickType_t test_start;
static atomic_uint last_ai_tick;
bool dashboard_usb_person_detected(void)
{
    return atomic_load(&person) && (TickType_t)(xTaskGetTickCount()-atomic_load(&last_ai_tick)) < pdMS_TO_TICKS(6000);
}

static void usb_event(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (event->id == TINYUSB_EVENT_ATTACHED || event->id == TINYUSB_EVENT_DETACHED) {
        atomic_store(&person, false);
        test_packets = test_errors = 0;
        used = 0;
        overflow = false;
        ESP_LOGI(TAG, "USB %s", event->id == TINYUSB_EVENT_ATTACHED ? "attached" : "detached");
    }
}

static void rx(int itf, cdcacm_event_t *event)
{
    (void)event;
    uint8_t buf[64];
    size_t n = 0;
    while (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n) {
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                line[used] = 0;
                if (!overflow && strcmp(line, "PING") == 0) {
                    static const uint8_t pong[] = "PONG\n";
                    size_t queued = tinyusb_cdcacm_write_queue(itf, pong, sizeof(pong)-1);
                    tinyusb_cdcacm_write_flush(itf, 0);
                    ESP_LOGI(TAG, "PING received; PONG queued=%u", (unsigned)queued);
                }
                else if (!overflow && !strcmp(line, "TEST:BEGIN")) {
                    test_packets = test_errors = 0;
                    test_hash = 0;
                    test_start = xTaskGetTickCount();
                } else if (!overflow && !strcmp(line, "TEST:END")) {
                    unsigned ms = (unsigned)((xTaskGetTickCount()-test_start)*portTICK_PERIOD_MS);
                    ESP_LOGI(TAG, "USB TEST packets=%u errors=%u hash=%08lx elapsed_ms=%u", test_packets, test_errors, (unsigned long)test_hash, ms);
                    static const uint8_t done[] = "TEST:DONE\n";
                    tinyusb_cdcacm_write_queue(itf, done, sizeof(done)-1);
                    tinyusb_cdcacm_write_flush(itf, 0);
                } else if (!overflow && !strncmp(line, "T:", 2)) {
                    unsigned seq = test_packets++;
                    if (used != 127) test_errors++;
                    else {
                        for (unsigned j=2; j<127; j++) {
                            unsigned char expected = 'A'+((seq+j)%26);
                            if ((unsigned char)line[j] != expected) test_errors++;
                            test_hash = test_hash*31u+(unsigned char)line[j];
                        }
                    }
                }
                else if (!overflow && (!strcmp(line, "AI:1") || !strcmp(line, "AI:0"))) {
                    bool detected = line[3] == '1';
                    atomic_store(&last_ai_tick, xTaskGetTickCount());
                    if (atomic_exchange(&person, detected) != detected)
                        ESP_LOGI(TAG, "USB AI person=%d", detected);
                    const uint8_t *ack = (const uint8_t *)(detected ? "ACK:1\n" : "ACK:0\n");
                    tinyusb_cdcacm_write_queue(itf, ack, 6);
                    tinyusb_cdcacm_write_flush(itf, 0);
                }
                used = 0;
                overflow = false;
            } else if (used < sizeof(line)-1) {
                line[used++] = (char)buf[i];
            } else {
                overflow = true;
            }
        }
    }
}

void dashboard_usb_start(void)
{
    const tinyusb_config_t cfg = {
        .port = TINYUSB_PORT_FULL_SPEED_0,
        .phy = {.skip_setup = false, .self_powered = false},
        .task = {.size = 4096, .priority = 5, .xCoreID = 0},
        .event_cb = usb_event,
    };
    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB install: %s", esp_err_to_name(err));
        return;
    }
    const tinyusb_config_cdcacm_t cdc = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = rx,
    };
    err = tinyusb_cdcacm_init(&cdc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CDC init: %s", esp_err_to_name(err));
        tinyusb_driver_uninstall();
        return;
    }
    ESP_LOGI(TAG, "CDC device ready");
}
