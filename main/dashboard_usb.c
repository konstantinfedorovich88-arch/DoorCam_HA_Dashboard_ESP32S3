#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "dashboard_usb.h"
#include "doorcam_talk_wire.h"
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"

static const char *TAG = "DASH_USB";
static char line[128];
static size_t used;
static bool overflow;
static atomic_bool person;
#define USB_JPEG_CAP (128*1024)
static uint8_t *jpeg_buf;
static atomic_bool video_wanted;
static atomic_int jpeg_state; /* 0 idle, 1 assembling, 2 ready, 3 reader */
static size_t jpeg_used;
void dashboard_usb_video_request(bool enable)
{
    if(enable && !jpeg_buf) jpeg_buf=heap_caps_malloc(USB_JPEG_CAP,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    atomic_store(&video_wanted,enable && jpeg_buf!=NULL);
    if(!enable)dashboard_usb_audio_clear();
}
size_t dashboard_usb_video_read(uint8_t *dst,size_t cap)
{
    int expected=2;
    if(!atomic_compare_exchange_strong(&jpeg_state,&expected,3)) return 0;
    size_t n=jpeg_used;
    if(n<=cap) memcpy(dst,jpeg_buf,n); else n=0;
    atomic_store(&jpeg_state,0);
    return n;
}
static QueueHandle_t audio_in, audio_out;
static StaticQueue_t audio_in_ctrl,audio_out_ctrl;
static atomic_bool attached, pong_pending, test_reply;
static atomic_int ack_pending = -1;
/* Packed id/state: low 2 bits state, upper bits id. */
static atomic_uint call_state, call_tick, call_reply, reply_tick;
static atomic_uint manual_request,manual_request_tick,manual_reply,manual_reply_tick;
bool dashboard_usb_call_connected(void) { return atomic_load(&attached); }
uint32_t dashboard_usb_call_state(void)
{
    if (!atomic_load(&attached) ||
        (TickType_t)(xTaskGetTickCount()-atomic_load(&call_tick)) >= pdMS_TO_TICKS(4000)) return 0;
    return atomic_load(&call_state);
}
void dashboard_usb_call_reply(unsigned id,bool accept)
{
    atomic_store(&reply_tick,xTaskGetTickCount());
    atomic_store(&call_reply,(id<<2)|(accept?1U:2U));
}
void dashboard_usb_manual_talk(unsigned id,bool enable)
{
    if(!id || id>DC_TALK_ID_MAX)return;
    atomic_store(&manual_request_tick,xTaskGetTickCount());
    if(enable)atomic_store(&manual_reply,0);
    atomic_store(&manual_request,dc_talk_pack(id,enable?DC_TALK_ON:DC_TALK_STOPPED));
    if(audio_out)xQueueReset(audio_out);
}
unsigned dashboard_usb_manual_talk_state(unsigned id)
{
    if(!id || !atomic_load(&attached) ||
       atomic_load(&manual_request)!=dc_talk_pack(id,DC_TALK_ON))return DC_TALK_DENIED;
    unsigned reply=atomic_load(&manual_reply);
    if(dc_talk_id(reply)!=id)return DC_TALK_STOPPED;
    if((TickType_t)(xTaskGetTickCount()-atomic_load(&manual_reply_tick))>=pdMS_TO_TICKS(4000))
        return DC_TALK_DENIED;
    return dc_talk_state(reply);
}
static void push_latest(QueueHandle_t q,const void *data)
{
    if(!q)return;
    if(xQueueSend(q,data,0)!=pdTRUE) {
        int16_t discard[DC_AUDIO_SAMPLES];
        xQueueReceive(q,discard,0);
        xQueueSend(q,data,0);
    }
}
bool dashboard_usb_audio_read(int16_t *pcm) { return audio_in && xQueueReceive(audio_in,pcm,0)==pdTRUE; }
unsigned dashboard_usb_audio_buffered(void) { return audio_in?uxQueueMessagesWaiting(audio_in):0; }
void dashboard_usb_audio_clear(void) { if(audio_in)xQueueReset(audio_in); if(audio_out)xQueueReset(audio_out); }
static bool mic_allowed(void)
{
    unsigned s=dashboard_usb_call_state(),r=atomic_load(&call_reply);
    if((s&3)==2 && (r&3)==1 && (s>>2)==(r>>2))return true;
    if(s&3)return false; /* A physical call always overrides manual talk. */
    unsigned manual=atomic_load(&manual_request);
    return atomic_load(&video_wanted) && dc_talk_state(manual)==DC_TALK_ON &&
           dashboard_usb_manual_talk_state(dc_talk_id(manual))==DC_TALK_ON;
}
void dashboard_usb_audio_send(const int16_t *pcm) { if(mic_allowed())push_latest(audio_out,pcm); }

/* Only this task writes CDC, preserving line boundaries even with short writes.
 * RX callbacks never wait for a transmit or for audio playback. */
static void tx_worker(void *arg)
{
    (void)arg;
    uint8_t packet[128]; size_t pos=0,len=0;
    TickType_t last_video=0,last_call=0,last_manual=0;
    bool last_wanted=false;
    unsigned last_reply=0,last_manual_request=0;
    for(;;) {
        if (!atomic_load(&attached)) {
            pos=len=0;last_reply=last_manual_request=0;last_wanted=false;last_video=last_call=last_manual=0;
            vTaskDelay(pdMS_TO_TICKS(20));continue;
        }
        TickType_t now=xTaskGetTickCount();
        for(unsigned batch=0;batch<4;batch++){
        if(pos==len) {
            pos=len=0;
            bool video=atomic_load(&video_wanted);
            unsigned reply=atomic_load(&call_reply);
            if((reply&3)==2 && now-atomic_load(&reply_tick)>=pdMS_TO_TICKS(4000)){
                atomic_compare_exchange_strong(&call_reply,&reply,0);
                reply=atomic_load(&call_reply);
            }
            unsigned manual=atomic_load(&manual_request);
            if(dc_talk_id(manual) && dc_talk_state(manual)==DC_TALK_STOPPED &&
               now-atomic_load(&manual_request_tick)>=pdMS_TO_TICKS(4000)){
                atomic_compare_exchange_strong(&manual_request,&manual,0);
                manual=atomic_load(&manual_request);
            }
            int ack=-1;
            if(atomic_exchange(&pong_pending,false)) {
                memcpy(packet,"PONG\n",5);len=5;
            } else if((ack=atomic_exchange(&ack_pending,-1))>=0) {
                len=snprintf((char*)packet,sizeof(packet),"ACK:%d\n",ack);
            } else if(reply && (reply!=last_reply || now-last_call>=pdMS_TO_TICKS(500)) &&
                ((reply&3)==1 || now-atomic_load(&reply_tick)<pdMS_TO_TICKS(4000))) {
                len=snprintf((char*)packet,sizeof(packet),"%s:%u\n",(reply&3)==1?"ANSWER":"REJECT",reply>>2);
                last_call=now;last_reply=reply;
            } else if(video!=last_wanted || (video && now-last_video>=pdMS_TO_TICKS(500))) {
                len=snprintf((char*)packet,sizeof(packet),"VIDEO:%d\n",video?1:0);
                last_wanted=video;last_video=now;
            } else if(dc_talk_id(manual) &&
                (manual!=last_manual_request || now-last_manual>=pdMS_TO_TICKS(500))) {
                len=snprintf((char*)packet,sizeof(packet),"TALK:%u:%u\n",
                    dc_talk_id(manual),dc_talk_state(manual));
                last_manual=now;last_manual_request=manual;
            } else if(atomic_exchange(&test_reply,false)) {
                memcpy(packet,"TEST:DONE\n",10);len=10;
            } else {
                int16_t pcm[DC_AUDIO_SAMPLES];
                if(mic_allowed() && audio_out && xQueueReceive(audio_out,pcm,0)==pdTRUE){
                    dc_audio_encode(pcm,packet);len=DC_AUDIO_LINE;
                } else if(audio_out && uxQueueMessagesWaiting(audio_out) && !mic_allowed()) xQueueReset(audio_out);
            }
        }
        if(pos<len) {
            pos+=tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0,packet+pos,len-pos);
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0,0);
        }
        if(pos<len || !len)break;
        }
        vTaskDelay(atomic_load(&video_wanted) || atomic_load(&call_reply) ? 1 : pdMS_TO_TICKS(20));
    }
}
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
        atomic_store(&attached,event->id==TINYUSB_EVENT_ATTACHED);
        atomic_store(&call_state,0); atomic_store(&call_reply,0);
        atomic_store(&manual_request,0);atomic_store(&manual_reply,0);
        dashboard_usb_audio_clear();
        int assembling=1; atomic_compare_exchange_strong(&jpeg_state,&assembling,0);
        test_packets = test_errors = 0;
        used = 0;
        overflow = false;
        ESP_LOGI(TAG, "USB %s", event->id == TINYUSB_EVENT_ATTACHED ? "attached" : "detached");
    }
}

static void rx(int itf, cdcacm_event_t *event)
{
    (void)event;
    atomic_store(&attached,true);
    uint8_t buf[64];
    size_t n = 0;
    while (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n) {
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                line[used] = 0;
                if (!overflow && used==114 && line[0]=='A' && line[1]==':') {
                    int16_t pcm[DC_AUDIO_SAMPLES];
                    if(atomic_load(&video_wanted) && dc_audio_decode(line,used,pcm))push_latest(audio_in,pcm);
                } else if(!overflow && !strncmp(line,"TALK:",5)){
                    unsigned reply;
                    if(dc_talk_parse(line,DC_TALK_DENIED,&reply) &&
                       dc_talk_id(reply)==dc_talk_id(atomic_load(&manual_request))){
                        atomic_store(&manual_reply_tick,xTaskGetTickCount());
                        atomic_store(&manual_reply,reply);
                    }
                } else if(!overflow && (!strncmp(line,"RING:",5) || !strncmp(line,"ACTIVE:",7) || !strncmp(line,"END:",4))) {
                    unsigned st=line[0]=='R'?1:line[0]=='A'?2:0;
                    char *end=NULL;
                    unsigned long id=strtoul(strchr(line,':')+1,&end,10);
                    if(id && id<=0x3fffffff && end && !*end) {
                        atomic_store(&call_tick,xTaskGetTickCount());
                        atomic_store(&call_state,((unsigned)id<<2)|st);
                        if(st){
                            unsigned manual=atomic_load(&manual_request);
                            if(dc_talk_state(manual)==DC_TALK_ON)
                                dashboard_usb_manual_talk(dc_talk_id(manual),false);
                        }
                    }
                } else if (!overflow && !strcmp(line,"JBEGIN")) {
                    int state=atomic_load(&jpeg_state);
                    if(atomic_load(&video_wanted) && (state==0 || state==1 || state==2) &&
                       atomic_compare_exchange_strong(&jpeg_state,&state,1)) jpeg_used=0;
                } else if (!overflow && used>=2 && line[0]=='J' && line[1]==':') {
                    if(atomic_load(&jpeg_state)==1) {
                        for(size_t j=2;j<used;j++) {
                            uint8_t b=(uint8_t)line[j];
                            if(b==125) {
                                if(++j>=used) {atomic_store(&jpeg_state,0);break;}
                                b=(uint8_t)line[j]^32;
                            }
                            if(jpeg_used>=USB_JPEG_CAP) {atomic_store(&jpeg_state,0);break;}
                            jpeg_buf[jpeg_used++]=b;
                        }
                    }
                } else if (!overflow && !strcmp(line,"JEND")) {
                    if(atomic_load(&jpeg_state)==1) {
                        if(jpeg_used>=4 && jpeg_buf[0]==255 && jpeg_buf[1]==216 &&
                           jpeg_buf[jpeg_used-2]==255 && jpeg_buf[jpeg_used-1]==217)
                            atomic_store(&jpeg_state,2);
                        else atomic_store(&jpeg_state,0);
                    }
                } else if (!overflow && strcmp(line, "PING") == 0) {
                    atomic_store(&pong_pending,true);
                }
                else if (!overflow && !strcmp(line, "TEST:BEGIN")) {
                    test_packets = test_errors = 0;
                    test_hash = 0;
                    test_start = xTaskGetTickCount();
                } else if (!overflow && !strcmp(line, "TEST:END")) {
                    unsigned ms = (unsigned)((xTaskGetTickCount()-test_start)*portTICK_PERIOD_MS);
                    ESP_LOGI(TAG, "USB TEST packets=%u errors=%u hash=%08lx elapsed_ms=%u", test_packets, test_errors, (unsigned long)test_hash, ms);
                    atomic_store(&test_reply,true);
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
                    atomic_store(&ack_pending,detected?1:0);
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
    /* Keep the bulk audio queue storage out of DMA-capable internal SRAM. */
    uint8_t *in_storage=heap_caps_malloc(16*DC_AUDIO_SAMPLES*sizeof(int16_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    uint8_t *out_storage=heap_caps_malloc(8*DC_AUDIO_SAMPLES*sizeof(int16_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(in_storage)audio_in=xQueueCreateStatic(16,DC_AUDIO_SAMPLES*sizeof(int16_t),in_storage,&audio_in_ctrl);
    if(out_storage)audio_out=xQueueCreateStatic(8,DC_AUDIO_SAMPLES*sizeof(int16_t),out_storage,&audio_out_ctrl);
    if(!audio_in || !audio_out) ESP_LOGE(TAG,"USB audio queues unavailable");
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
    if(xTaskCreatePinnedToCore(tx_worker,"dash_usb_tx",3072,NULL,5,NULL,0)!=pdPASS)
        ESP_LOGE(TAG,"USB TX worker unavailable");
    ESP_LOGI(TAG, "CDC device ready");
}

