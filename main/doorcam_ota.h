#pragma once
/* Shared application OTA transport. Each board owns its authorization policy. */
#include "sdkconfig.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

static inline esp_err_t dc_ota_upload(httpd_req_t *req)
{
    const esp_partition_t *part=esp_ota_get_next_update_partition(NULL);
    const size_t header=sizeof(esp_image_header_t)+sizeof(esp_image_segment_header_t)+sizeof(esp_app_desc_t);
    if(!part || req->content_len<header || req->content_len>part->size)
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Invalid size or OTA layout");
    uint8_t *buf=heap_caps_malloc(4096,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!buf)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"No upload buffer");
    size_t got=0;
    while(got<header){
        int n=httpd_req_recv(req,(char*)buf+got,header-got);
        if(n<=0){free(buf);return ESP_FAIL;}
        got+=(size_t)n;
    }
    esp_app_desc_t desc;
    memcpy(&desc,buf+sizeof(esp_image_header_t)+sizeof(esp_image_segment_header_t),sizeof(desc));
    if(buf[0]!=ESP_IMAGE_HEADER_MAGIC || desc.magic_word!=ESP_APP_DESC_MAGIC_WORD ||
       strncmp(desc.project_name,esp_app_get_description()->project_name,sizeof(desc.project_name))){
        free(buf);return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Wrong application BIN");
    }
    esp_ota_handle_t h;
    esp_err_t e=esp_ota_begin(part,OTA_WITH_SEQUENTIAL_WRITES,&h);
    if(e!=ESP_OK){free(buf);return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
    e=esp_ota_write(h,buf,got);
    while(e==ESP_OK && got<req->content_len){
        size_t left=req->content_len-got;
        int n=httpd_req_recv(req,(char*)buf,left>4096?4096:left);
        if(n<=0){e=ESP_ERR_TIMEOUT;break;}
        e=esp_ota_write(h,buf,n);got+=(size_t)n;
        /* Yield during flash uploads; no busy polling. */
        vTaskDelay(1);
    }
    free(buf);
    if(e!=ESP_OK){esp_ota_abort(h);return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
    e=esp_ota_end(h);
    if(e==ESP_OK)e=esp_ota_set_boot_partition(part);
    if(e!=ESP_OK)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));
    ESP_LOGI("DOORCAM_OTA","Installed in %s; restarting",part->label);
    esp_err_t reply=httpd_resp_sendstr(req,"Installed. Restarting.");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return reply;
}

/* Implement once per application, from app_main. A pending image must make
 * progress through the real boot path, otherwise reset to let the bootloader
 * select the prior valid image. Factory remains the recovery image. */
#ifdef DC_OTA_BOOT_IMPLEMENTATION
static atomic_bool dc_ota_pending;
static esp_timer_handle_t dc_ota_timer;
static void dc_ota_timeout(void *arg)
{
    (void)arg;
    if(atomic_exchange(&dc_ota_pending,false)){
        ESP_LOGE("DOORCAM_OTA","Boot health timeout; restarting for rollback");
        esp_restart();
    }
}
static void dc_ota_boot_begin(void)
{
    esp_ota_img_states_t state;
    if(esp_ota_get_state_partition(esp_ota_get_running_partition(),&state)!=ESP_OK ||
       state!=ESP_OTA_IMG_PENDING_VERIFY)return;
    atomic_store(&dc_ota_pending,true);
    const esp_timer_create_args_t args={.callback=dc_ota_timeout,.name="ota_health"};
    if(esp_timer_create(&args,&dc_ota_timer)!=ESP_OK ||
       esp_timer_start_once(dc_ota_timer,120000000ULL)!=ESP_OK){
        ESP_LOGE("DOORCAM_OTA","Cannot arm health deadline");esp_restart();
    }
}
static void dc_ota_boot_healthy(void)
{
    if(!atomic_exchange(&dc_ota_pending,false))return;
    esp_err_t e=esp_ota_mark_app_valid_cancel_rollback();
    if(e!=ESP_OK){ESP_LOGE("DOORCAM_OTA","Validation failed: %s",esp_err_to_name(e));esp_restart();}
    if(dc_ota_timer){esp_timer_stop(dc_ota_timer);esp_timer_delete(dc_ota_timer);dc_ota_timer=NULL;}
    ESP_LOGI("DOORCAM_OTA","Boot health passed; image marked valid");
}
#endif
