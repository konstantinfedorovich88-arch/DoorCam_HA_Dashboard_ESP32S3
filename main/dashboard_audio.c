#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "dashboard_usb.h"
#include "doorcam_feedback.h"
#include "doorcam_ringtone.h"

static atomic_int status; /* 0 idle, 1 tone, 2 record, 3 playback, 4 done, 5 error */
static atomic_int peak;
static atomic_int stream_mode; /* 0 stop, 1 listen, 2 ring, 3 duplex */
static atomic_bool stream_running,stream_failed;
/* Actual hardware state: -1 TX/initialization error, -2 RX error,
 * 0 idle, 1 listen, 2 ring, 3 duplex. */
static atomic_int stream_state;
static i2s_chan_handle_t shared_tx,shared_rx;
static atomic_uint stream_volume=80, stream_gain=50;
void dashboard_audio_stream_set(unsigned mode,unsigned vol,unsigned mic_gain);

static unsigned volume, gain;
static bool record_test, preview_test;
#define RATE 16000
#define BLOCK 160
_Static_assert(BLOCK==DC_FB_BLOCK,"Feedback block size must match USB speech");
#define SAMPLES (RATE * 5)
#define DMA_FRAME 80
#define DMA_DESC 4
static int16_t clip(int32_t x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : x; }
int dashboard_audio_status(void) { return atomic_load(&status); }
int dashboard_audio_peak(void) { return atomic_load(&peak); }
int dashboard_audio_stream_state(void) { return atomic_load(&stream_state); }

static void audio_heap(const char *stage)
{
    unsigned caps=MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA;
    ESP_LOGI("DASH_AUDIO","DMA %s free=%u largest=%u internal=%u",
        stage,(unsigned)heap_caps_get_free_size(caps),
        (unsigned)heap_caps_get_largest_free_block(caps),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
}

/* Reserve the full-duplex channels while SRAM is still contiguous, then keep
 * them in READY (disabled) between sessions. Only one audio worker uses these
 * handles at a time. Tests and USB playback share the same reservation. */
static esp_err_t audio_prepare(void)
{
    if(shared_tx && shared_rx)return ESP_OK;
    i2s_chan_handle_t tx=NULL,rx=NULL;
    audio_heap("before init");
    i2s_chan_config_t ch=I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0,I2S_ROLE_MASTER);
    ch.dma_desc_num=DMA_DESC;
    ch.dma_frame_num=DMA_FRAME;
    ch.auto_clear=true; /* Send silence instead of repeating an old DMA buffer. */
    i2s_std_config_t cfg={
        .clk_cfg=I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg=I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,I2S_SLOT_MODE_STEREO),
        .gpio_cfg={.mclk=I2S_GPIO_UNUSED,.bclk=12,.ws=11,.dout=6,.din=13},
    };
    esp_err_t err=i2s_new_channel(&ch,&tx,&rx);
    if(err==ESP_OK)err=i2s_channel_init_std_mode(tx,&cfg);
    if(err==ESP_OK)err=i2s_channel_init_std_mode(rx,&cfg);
    if(err!=ESP_OK){
        if(rx)i2s_del_channel(rx);
        if(tx)i2s_del_channel(tx);
        ESP_LOGE("DASH_AUDIO","I2S reservation failed: %s",esp_err_to_name(err));
    }else{
        shared_tx=tx;shared_rx=rx;
        ESP_LOGI("DASH_AUDIO","I2S reserved: %u buffers x %u frames per direction; channels idle",
            DMA_DESC,DMA_FRAME);
    }
    audio_heap("after init");
    return err;
}

bool dashboard_audio_init(void)
{
    return audio_prepare()==ESP_OK;
}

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
    err=audio_prepare();
    if(err!=ESP_OK)goto done;
    tx=shared_tx;rx=shared_rx;
    if (record_test) {
        record = heap_caps_malloc(SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!record) { err = ESP_ERR_NO_MEM; goto done; }
        if ((err = i2s_channel_enable(rx)) != ESP_OK) goto done;
        rx_on = true;
        if ((err = i2s_channel_enable(tx)) != ESP_OK) goto done;
        tx_on = true;
        for (unsigned pos = 0; pos < SAMPLES; pos += BLOCK) {
            if(atomic_load(&stream_mode)) goto done;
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
    for (unsigned pos = 0; pos < (preview_test ? RATE*10 : record_test ? SAMPLES : RATE); pos += BLOCK) {
        if(atomic_load(&stream_mode)) goto done;
        if(preview_test){
            int16_t wave[BLOCK];dc_ring_fill(pos/BLOCK,dc_ring_choice(),wave);
            unsigned level=dc_ring_volume();
            for(unsigned i=0;i<BLOCK;i++)block[2*i]=block[2*i+1]=(int32_t)wave[i]*(int32_t)level/100*65536;
        } else for (unsigned i = 0; i < BLOCK; ++i) {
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
    free(record);
    ESP_LOGI("DASH_AUDIO", "test=%s result=%s peak=%d", record_test?"record":"tone", esp_err_to_name(err), max_peak);
    atomic_store(&status, err == ESP_OK ? 4 : 5);
    vTaskDelete(NULL);
}
bool dashboard_audio_start(bool mic, unsigned vol, unsigned mic_gain)
{
    int old = atomic_load(&status);
    if ((old >= 1 && old <= 3) || atomic_load(&stream_mode) || atomic_load(&stream_running)) return false;
    atomic_store(&status, mic ? 2 : 1);
    atomic_store(&peak, 0);
    volume = vol > 100 ? 100 : vol;
    gain = mic_gain > 100 ? 100 : mic_gain;
    record_test = mic; preview_test=false;
    if (xTaskCreatePinnedToCore(audio_task, "dash_audio", 4096, NULL, 4, NULL, 0) != pdPASS) {
        atomic_store(&status, 5); return false;
    }
    return true;
}



bool dashboard_audio_busy(void)
{
    int st=atomic_load(&status);return (st>=1&&st<=3)||atomic_load(&stream_mode)||atomic_load(&stream_running);
}
bool dashboard_audio_preview(void)
{
    if(dashboard_audio_busy())return false;
    atomic_store(&status,1);record_test=false;preview_test=true;
    if(xTaskCreatePinnedToCore(audio_task,"dash_ring_test",4096,NULL,4,NULL,0)!=pdPASS){atomic_store(&status,5);return false;}
    return true;
}

static void stream_task(void *arg)
{
    (void)arg;
    i2s_chan_handle_t tx=NULL,rx=NULL;
    bool tx_on=false,rx_on=false,buffered=false;
    int32_t block[BLOCK*2];
    int16_t pcm[BLOCK];
    unsigned previous=0, phase=0, underruns=0, capture_clips=0, played=0, sent=0;
    int32_t prev=0,hp=0,env=0;
    unsigned agc=256,ramp_q8=0;
    dc_feedback_t feedback;dc_feedback_init(&feedback);
    esp_err_t err=ESP_OK;
    if(!atomic_load(&stream_mode))goto done;
    err=audio_prepare();
    if(err!=ESP_OK)goto done;
    tx=shared_tx;rx=shared_rx;
    if((err=i2s_channel_enable(tx))!=ESP_OK)goto done;
    tx_on=true;
    atomic_store(&stream_state,1);
    ESP_LOGI("DASH_AUDIO","USB speech started");
    audio_heap("stream started");
    while(atomic_load(&stream_mode)) {
        unsigned mode=atomic_load(&stream_mode);
        if(mode!=previous) {
            if(rx_on){i2s_channel_disable(rx);rx_on=false;}
            if(mode==3) {
                esp_err_t rx_err=i2s_channel_enable(rx);
                if(rx_err==ESP_OK)rx_on=true;
                else ESP_LOGE("DASH_AUDIO","USB mic enable: %s",esp_err_to_name(rx_err));
            }
            atomic_store(&stream_state,mode==3&&!rx_on?-2:(int)mode);
            previous=mode;phase=0;
        }
        if(!buffered && dashboard_usb_audio_buffered()>=4)buffered=true;
        bool got=buffered && dashboard_usb_audio_read(pcm);
        if(!got){memset(pcm,0,sizeof(pcm));if(buffered){underruns++;buffered=false;}}
        else played++;
        unsigned vol=atomic_load(&stream_volume);
        unsigned old_notches=feedback.notch_count,old_ceiling=feedback.ceiling_q8;
        unsigned cut=dc_feedback_update(&feedback,pcm,got&&vol>0&&mode!=2);
        if(feedback.notch_count!=old_notches || feedback.ceiling_q8!=old_ceiling)
            ESP_LOGW("DASH_AUDIO","Acoustic feedback: hz=%u gain_pct=%u ceiling_pct=%u notches=%u recurrences=%u",
                feedback.last_bin*100,cut*100/DC_FB_FULL,feedback.ceiling_q8*100/DC_FB_FULL,
                feedback.notch_count,feedback.recurrences);
        if(ramp_q8<256)ramp_q8+=16; /* Soft start, 160 ms. */
        unsigned output_gain=cut<ramp_q8?cut:ramp_q8;
        if(mode==2){
            dc_ring_fill(phase,dc_ring_choice(),pcm);vol=dc_ring_volume();
            for(unsigned i=0;i<BLOCK;i++){
                (void)dc_feedback_filter(&feedback,0);
                int32_t v=(int32_t)pcm[i]*(int32_t)vol/100*(int32_t)ramp_q8/256;
                block[2*i]=block[2*i+1]=v*65536;
            }
        } else for(unsigned i=0;i<BLOCK;i++){
            int32_t in=pcm[i];
            hp=in-prev+hp*248/256;prev=in;
            int32_t mag=abs(hp);
            if(mag>env)env=mag;else env-=(env+1023)/1024;
            unsigned target=env>256?(unsigned)(4096*256/env):256;
            if(target<256)target=256;
            if(target>1024)target=1024;
            if(target<agc)agc-=(agc-target+15)/16;else agc+=(target-agc+1023)/1024;
            int32_t drive=hp*(int32_t)agc/256*6;
            /* Ring competes neither with UI nor the capture task. */
            mag=abs(drive);
            if(mag>16384)mag=16384+(mag-16384)/4;
            if(mag>30000)mag=30000;
            int32_t v=(drive<0?-mag:mag)*(int32_t)vol/100;
            /* Apply the guard after compression: AGC must not cancel its cut.
             * The locally generated ringing signal is not a feedback sample. */
            v=dc_feedback_filter(&feedback,v);
            v=v*(int32_t)output_gain/256;
            block[2*i]=block[2*i+1]=v*65536;
        }
        phase++;
        size_t n=0;
        if((err=i2s_channel_write(tx,block,sizeof(block),&n,100))!=ESP_OK || n!=sizeof(block)){if(err==ESP_OK)err=ESP_FAIL;goto done;}
        if(rx_on && atomic_load(&stream_mode)==3) {
            n=0;
            esp_err_t rx_err=i2s_channel_read(rx,block,sizeof(block),&n,100);
            if(rx_err!=ESP_OK || n!=sizeof(block)){
                i2s_channel_disable(rx);rx_on=false;
                atomic_store(&stream_state,-2);
                ESP_LOGE("DASH_AUDIO","USB mic read result=%s bytes=%u",esp_err_to_name(rx_err),(unsigned)n);
                continue; /* Continue listening; UI cancels the reverse link. */
            }
            unsigned g=atomic_load(&stream_gain);
            int32_t highest=1;
            for(unsigned i=0;i<BLOCK;i++){int32_t a=abs(block[i*2]/65536);if(a>highest)highest=a;}
            /* Limit gain before quantizing: the local mic test hit PCM16 full scale. */
            unsigned requested=g*256/50;
            unsigned max_gain=28000U*256/(unsigned)highest;
            if(requested>max_gain){requested=max_gain;capture_clips++;}
            for(unsigned i=0;i<BLOCK;i++)pcm[i]=clip((block[i*2]/65536)*(int32_t)requested/256);
            dashboard_usb_audio_send(pcm);sent++;
        }
    }
done:
    if(rx_on)i2s_channel_disable(rx);
    if(tx_on)i2s_channel_disable(tx);
    dashboard_usb_audio_clear();
    if(err!=ESP_OK && atomic_load(&stream_mode)){
        atomic_store(&stream_failed,true);
        atomic_store(&stream_state,-1);
        audio_heap("stream failed");
    }else atomic_store(&stream_state,0);
    ESP_LOGI("DASH_AUDIO","USB speech stopped result=%s played=%u sent=%u underruns=%u gain_limited=%u feedback_cuts=%u feedback_min_pct=%u feedback_ceiling_pct=%u notches=%u recurrences=%u",
        esp_err_to_name(err),played,sent,underruns,capture_clips,feedback.events,feedback.min_gain_q8*100/DC_FB_FULL,
        feedback.ceiling_q8*100/DC_FB_FULL,feedback.notch_count,feedback.recurrences);
    atomic_store(&stream_running,false);
    vTaskDelete(NULL);
}
void dashboard_audio_stream_set(unsigned mode,unsigned vol,unsigned mic_gain)
{
    atomic_store(&stream_volume,vol>100?100:vol);
    atomic_store(&stream_gain,mic_gain>100?100:mic_gain);
    atomic_store(&stream_mode,mode);
    if(!mode){
        atomic_store(&stream_failed,false);
        if(!atomic_load(&stream_running))atomic_store(&stream_state,0);
        return;
    }
    if(atomic_load(&stream_running)||atomic_load(&stream_failed))return;
    int st=atomic_load(&status);
    if(st>=1&&st<=3)return;
    if(atomic_exchange(&stream_running,true))return;
    if(xTaskCreatePinnedToCore(stream_task,"dash_speech",4096,NULL,6,NULL,0)!=pdPASS){
        atomic_store(&stream_failed,true);
        atomic_store(&stream_state,-1);
        atomic_store(&stream_running,false);
        ESP_LOGE("DASH_AUDIO","USB speech worker allocation failed");
        audio_heap("worker failed");
    }
}
