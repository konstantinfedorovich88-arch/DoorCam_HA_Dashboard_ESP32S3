#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

static atomic_int status; /* 0 idle, 1 tone, 2 record, 3 playback, 4 done, 5 error */
static atomic_int peak;
static unsigned volume, gain;
static bool record_test;
#define RATE 16000
#define BLOCK 160
#define SAMPLES (RATE * 5)
static int16_t clip(int32_t x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : x; }
int dashboard_audio_status(void) { return atomic_load(&status); }
int dashboard_audio_peak(void) { return atomic_load(&peak); }

static void audio_task(void *arg)
{
    (void)arg;
    i2s_chan_handle_t tx = NULL, rx = NULL;
    bool tx_on = false, rx_on = false;
    int16_t *record = NULL;
    int32_t block[BLOCK * 2];
    int max_peak = 0;
    static const int32_t silence[BLOCK * 2] = {0};
    esp_err_t err;
    i2s_chan_config_t ch = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ch.dma_desc_num = 3;
    ch.dma_frame_num = BLOCK;
    err = i2s_new_channel(&ch, &tx, &rx);
    if (err != ESP_OK) goto done;
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = 12, .ws = 11, .dout = 6, .din = 13},
    };
    if ((err = i2s_channel_init_std_mode(tx, &cfg)) != ESP_OK) goto done;
    if ((err = i2s_channel_init_std_mode(rx, &cfg)) != ESP_OK) goto done;
    if (record_test) {
        record = heap_caps_malloc(SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!record) { err = ESP_ERR_NO_MEM; goto done; }
        if ((err = i2s_channel_enable(rx)) != ESP_OK) goto done;
        rx_on = true;
        if ((err = i2s_channel_enable(tx)) != ESP_OK) goto done;
        tx_on = true;
        for (unsigned pos = 0; pos < SAMPLES; pos += BLOCK) {
            size_t n = 0;
            err = i2s_channel_write(tx, silence, sizeof(silence), &n, 500);
            if (err != ESP_OK || n != sizeof(silence)) { if (err == ESP_OK) err = ESP_FAIL; goto done; }
            n = 0;
            err = i2s_channel_read(rx, block, sizeof(block), &n, 500);
            if (err != ESP_OK || n != sizeof(block)) { if (err == ESP_OK) err = ESP_FAIL; goto done; }
            int p = 0;
            for (unsigned i = 0; i < BLOCK; ++i) {
                int16_t v = clip((block[2*i] / 65536) * (int)gain / 10);
                record[pos+i] = v;
                int a = abs((int)v); if (a > p) p = a;
            }
            atomic_store(&peak, p);
            if (p > max_peak) max_peak = p;
        }
        i2s_channel_disable(rx); rx_on = false;
        atomic_store(&status, 3);
        ESP_LOGI("DASH_AUDIO", "recorded=%u max_peak=%d", (unsigned)SAMPLES, max_peak);
    }
    if (!tx_on) {
        if ((err = i2s_channel_enable(tx)) != ESP_OK) goto done;
        tx_on = true;
    }
    int32_t prev_in = 0, hp = 0;
    int32_t envelope = 0;
    unsigned agc_q8 = 256;
    for (unsigned pos = 0; pos < (record_test ? SAMPLES : RATE); pos += BLOCK) {
        for (unsigned i = 0; i < BLOCK; ++i) {
            unsigned phase = (pos+i) % 32;
            int32_t tone = phase < 16 ? (int32_t)phase*1024-8192 : 24576-(int32_t)phase*1024;
            int32_t sample = tone;
            if (record_test) {
                int32_t in = record[pos+i];
                hp = in - prev_in + hp * 248 / 256;
                prev_in = in;
                sample = hp;
                int32_t mag = abs(sample);
                if (mag > envelope) envelope = mag;
                else envelope -= (envelope + 1023) / 1024;
                unsigned target = envelope > 256 ? (unsigned)(4096 * 256 / envelope) : 256;
                if (target < 256) target = 256;
                if (target > 1024) target = 1024;
                if (target < agc_q8) agc_q8 -= (agc_q8 - target + 15) / 16;
                else agc_q8 += (target - agc_q8 + 1023) / 1024;
                sample = sample * (int32_t)agc_q8 / 256;
            }
            int32_t driven = sample * 6;
            int32_t mag = abs(driven);
            /* Soft knee above 50% full scale; 4:1 compression. */
            if (mag > 16384) mag = 16384 + (mag - 16384) / 4;
            if (mag > 30000) mag = 30000;
            int32_t v = (driven < 0 ? -mag : mag) * (int)volume / 100;
            block[2*i] = block[2*i+1] = v * 65536;
        }
        size_t n = 0;
        err = i2s_channel_write(tx, block, sizeof(block), &n, 500);
        if (err != ESP_OK || n != sizeof(block)) { if (err == ESP_OK) err = ESP_FAIL; goto done; }
    }
    for (unsigned i=0;i<BLOCK*2;++i) block[i]=0;
    for (unsigned i=0;i<4;++i) { size_t n; i2s_channel_write(tx,block,sizeof(block),&n,500); }
done:
    if (rx_on) i2s_channel_disable(rx);
    if (tx_on) i2s_channel_disable(tx);
    if (rx) i2s_del_channel(rx);
    if (tx) i2s_del_channel(tx);
    free(record);
    ESP_LOGI("DASH_AUDIO", "test=%s result=%s peak=%d", record_test?"record":"tone", esp_err_to_name(err), max_peak);
    atomic_store(&status, err == ESP_OK ? 4 : 5);
    vTaskDelete(NULL);
}
bool dashboard_audio_start(bool mic, unsigned vol, unsigned mic_gain)
{
    int old = atomic_load(&status);
    if (old >= 1 && old <= 3) return false;
    atomic_store(&status, mic ? 2 : 1);
    atomic_store(&peak, 0);
    volume = vol > 100 ? 100 : vol;
    gain = mic_gain > 100 ? 100 : mic_gain;
    record_test = mic;
    if (xTaskCreatePinnedToCore(audio_task, "dash_audio", 4096, NULL, 4, NULL, 0) != pdPASS) {
        atomic_store(&status, 5); return false;
    }
    return true;
}
