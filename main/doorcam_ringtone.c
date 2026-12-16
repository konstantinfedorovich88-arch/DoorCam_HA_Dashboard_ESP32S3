#include "doorcam_ringtone.h"
#include "doorcam_wav.h"
#include "esp_partition.h"
#include "nvs.h"
#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define BANK_SIZE 0x80000
static const esp_partition_t *part;
static atomic_uint custom; /* upper bit bank; lower bits PCM byte length */
static atomic_uint settings=80u<<8; /* melody and volume committed together */
static SemaphoreHandle_t lock;
static bool valid_custom(uint32_t v){return part && (v&0x7fffffff)>0 && (v&0x7fffffff)<=DC_RING_MAX_BYTES && !(v&1);}
void dc_ring_init(void)
{
    part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"ringtone");
    if(part && part->size<2*BANK_SIZE)part=NULL;
    lock=xSemaphoreCreateMutex();
    nvs_handle_t h;
    if(nvs_open("dc_ring",NVS_READONLY,&h)==ESP_OK){
        uint32_t v=0;
        if(nvs_get_u32(h,"custom",&v)==ESP_OK&&valid_custom(v))atomic_store(&custom,v);
        if(nvs_get_u32(h,"settings",&v)==ESP_OK&&(v&255)<DC_RING_COUNT&&(v>>8)<=100)atomic_store(&settings,v);
        nvs_close(h);
    }
}
unsigned dc_ring_choice(void){unsigned m=atomic_load(&settings)&255;return m==4&&!dc_ring_custom_available()?0:m;}
unsigned dc_ring_volume(void){return atomic_load(&settings)>>8;}
bool dc_ring_custom_available(void){return valid_custom(atomic_load(&custom));}
esp_err_t dc_ring_settings(unsigned melody,unsigned volume)
{
    if(melody>=DC_RING_COUNT||volume>100||(melody==4&&!dc_ring_custom_available()))return ESP_ERR_INVALID_ARG;
    if(!lock || xSemaphoreTake(lock,pdMS_TO_TICKS(100))!=pdTRUE)return ESP_ERR_INVALID_STATE;
    uint32_t v=melody|(volume<<8);
    if(v==atomic_load(&settings)){xSemaphoreGive(lock);return ESP_OK;}
    nvs_handle_t h;esp_err_t e=nvs_open("dc_ring",NVS_READWRITE,&h);
    if(e==ESP_OK){e=nvs_set_u32(h,"settings",v);if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);}
    if(e==ESP_OK)atomic_store(&settings,v);
    xSemaphoreGive(lock);return e;
}
esp_err_t dc_ring_upload(const uint8_t *wav,size_t len)
{
    const uint8_t *data;size_t bytes;
    if(!part||!lock)return ESP_ERR_INVALID_STATE;
    if(!dc_wav_pcm(wav,len,&data,&bytes)||bytes>DC_RING_MAX_BYTES)return ESP_ERR_INVALID_ARG;
    if(xSemaphoreTake(lock,pdMS_TO_TICKS(100))!=pdTRUE)return ESP_ERR_INVALID_STATE;
    /* New PCM is always written to the inactive bank. Commit its selector
     * only after successful write, keeping the previous sound on power loss. */
    unsigned bank=(atomic_load(&custom)>>31)^1;
    size_t base=bank*BANK_SIZE,erase=(bytes+4095)&~(size_t)4095;
    esp_err_t e=esp_partition_erase_range(part,base,erase);
    if(e==ESP_OK)e=esp_partition_write(part,base,data,bytes);
    if(e==ESP_OK){
        nvs_handle_t h;e=nvs_open("dc_ring",NVS_READWRITE,&h);
        if(e==ESP_OK){uint32_t v=(bank<<31)|(uint32_t)bytes;e=nvs_set_u32(h,"custom",v);if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);if(e==ESP_OK)atomic_store(&custom,v);}
    }
    xSemaphoreGive(lock);return e;
}
void dc_ring_fill(unsigned phase,unsigned melody,int16_t out[DC_RING_BLOCK])
{
    memset(out,0,DC_RING_BLOCK*sizeof(*out));
    if(melody==4){
        uint32_t v=atomic_load(&custom);
        if(valid_custom(v)){
            size_t bytes=v&0x7fffffff,blocks=(bytes+319)/320;
            size_t index=phase%(blocks+100);
            if(index>=blocks)return;
            size_t off=index*320,n=bytes-off;if(n>320)n=320;
            if(esp_partition_read(part,(v>>31)*BANK_SIZE+off,out,n)==ESP_OK)return;
            memset(out,0,DC_RING_BLOCK*sizeof(*out));return;
        }
        melody=0;
    }
    static const unsigned notes[4][6]={{500,500,500,500,0,0},{660,880,660,880,0,0},{784,659,523,0,0,0},{440,523,659,523,0,0}};
    unsigned t=phase%150,note=t/12;
    if(note>=6)return;
    unsigned hz=notes[melody<4?melody:0][note];
    if(!hz)return;
    unsigned tick=t%12;
    /* 10ms attack/release, continuous phase inside each note. */
    unsigned env=tick==0?1:tick==11?1:4;
    for(unsigned i=0;i<DC_RING_BLOCK;i++){
        unsigned w=((t*DC_RING_BLOCK+i)*hz*64/16000)%64;
        int32_t tri=w<32?(int32_t)w*1600-25600:76800-(int32_t)w*1600;
        out[i]=(int16_t)(tri*(int32_t)env/4);
    }
}
