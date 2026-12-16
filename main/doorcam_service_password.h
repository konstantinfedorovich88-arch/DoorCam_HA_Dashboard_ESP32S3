#pragma once
#include "nvs.h"
#include "esp_http_server.h"
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
/* HTTP server is single-task. Never return or log the stored password.
 * Existing setup credentials are used only until a service password is set. */
static esp_err_t dc_password_read(char out[64])
{
    nvs_handle_t h;size_t n=64;
    esp_err_t e=nvs_open("dc_service",NVS_READONLY,&h);if(e!=ESP_OK)return e;
    e=nvs_get_str(h,"password",out,&n);nvs_close(h);
    return e==ESP_OK && (n<9||n>64)?ESP_ERR_INVALID_SIZE:e;
}
static bool dc_password_match(httpd_req_t *req,const char *header,const char *fallback)
{
    char expected[64]={0},actual[64]={0};
    esp_err_t read=dc_password_read(expected);
    if(read!=ESP_OK){
        if(read!=ESP_ERR_NVS_NOT_FOUND)return false;
        if(!fallback || !*fallback || strlen(fallback)>63)return false;
        strcpy(expected,fallback);
    }
    size_t n=httpd_req_get_hdr_value_len(req,header);
    if(n!=strlen(expected) || httpd_req_get_hdr_value_str(req,header,actual,sizeof(actual))!=ESP_OK)return false;
    unsigned diff=0;
    for(size_t i=0;i<n;i++)diff|=(unsigned char)actual[i]^(unsigned char)expected[i];
    return diff==0;
}
static esp_err_t dc_password_change(httpd_req_t *req)
{
    char pass[64]={0};size_t got=0;
    if(req->content_len<8||req->content_len>63)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Password must be 8-63 printable ASCII characters");
    while(got<req->content_len){int n=httpd_req_recv(req,pass+got,req->content_len-got);if(n<=0)return ESP_FAIL;got+=n;}
    for(size_t i=0;i<got;i++)if((unsigned char)pass[i]<33 || (unsigned char)pass[i]>126)
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Use printable ASCII without spaces");
    if(!strcmp(pass,"DoorCamSetup2026"))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Choose a non-default password");
    nvs_handle_t h;esp_err_t e=nvs_open("dc_service",NVS_READWRITE,&h);
    if(e==ESP_OK){e=nvs_set_str(h,"password",pass);if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);}
    memset(pass,0,sizeof(pass));
    if(e!=ESP_OK)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"Password save failed");
    return httpd_resp_sendstr(req,"Password saved. Use the new password.");
}
