#include "dashboard_ha.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define HA_WS_TOKEN_CAP 512
#define HA_WS_MESSAGE_CAP 131072
static const char *TAG = "DASH_HA_LIVE";
static esp_websocket_client_handle_t s_ws;
static SemaphoreHandle_t s_mutex;
static dashboard_ha_snapshot_t s_snapshot;
#define HA_CATALOG_MAX 256
static dashboard_ha_entity_t *s_catalog;
static unsigned s_catalog_count;
unsigned dashboard_ha_catalog_get(unsigned offset, dashboard_ha_entity_t *out, unsigned cap)
{
    if (!s_mutex || !out) return 0;
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    unsigned n=0;
    if (s_snapshot.connected && s_catalog)
        while (n<cap && offset+n<s_catalog_count) { out[n]=s_catalog[offset+n]; n++; }
    xSemaphoreGive(s_mutex);
    return n;
}
static char *s_message;
static int s_received, s_expected;
static bool s_started;
static unsigned s_next_id, s_forecast_id, s_panel_id, s_states_id;
static bool s_refresh_pending, s_initial_pending, s_panel_pending;
static TaskHandle_t s_tx_task;
static char s_control[80];
static bool s_control_on;
static int s_control_pct=-1;
static int s_brightness[HA_CATALOG_MAX];
int dashboard_ha_brightness(const char *id){int v=-1;if(!s_mutex)return v;xSemaphoreTake(s_mutex,portMAX_DELAY);if(s_snapshot.connected)for(unsigned i=0;i<s_catalog_count;i++)if(!strcmp(id,s_catalog[i].entity_id)){v=s_brightness[i];break;}xSemaphoreGive(s_mutex);return v;}
static bool control_request(const char *entity,bool on,int pct){
 if(!entity||!s_mutex||strlen(entity)>=sizeof(s_control)|| (strncmp(entity,"switch.",7)&&strncmp(entity,"light.",6)))return false;
 for(const char *p=entity;*p;p++)if(!((*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||*p=='_'||*p=='.'))return false;
 xSemaphoreTake(s_mutex,portMAX_DELAY);bool ok=s_snapshot.connected&&!s_control[0];if(ok){snprintf(s_control,sizeof(s_control),"%s",entity);s_control_on=on;s_control_pct=pct;}xSemaphoreGive(s_mutex);if(ok&&s_tx_task)xTaskNotifyGive(s_tx_task);return ok;
}

bool dashboard_ha_control(const char *entity,bool on){return control_request(entity,on,-1);}
bool dashboard_ha_set_brightness(const char *entity,int pct){return entity&&!strncmp(entity,"light.",6)&&pct>=0&&pct<=100&&control_request(entity,pct>0,pct);}

/* Only the TX task sends authenticated commands. The event callback never
 * waits for it, and the snapshot mutex is never held during network I/O. */
static void ha_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        for (;;) {
            const char *body = NULL;
            char control_body[256];
            unsigned id = 0;
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            if (s_snapshot.connected) {
                if (s_initial_pending) {
                    s_initial_pending = false;
                    body = "\"type\":\"subscribe_events\",\"event_type\":\"state_changed\"";
                } else if (s_control[0]) {
                    snprintf(control_body,sizeof(control_body),"\"type\":\"call_service\",\"domain\":\"%s\",\"service\":\"%s\",\"target\":{\"entity_id\":\"%s\"}",!strncmp(s_control,"light.",6)?"light":"switch",s_control_on?"turn_on":"turn_off",s_control);
                    if(s_control_pct>0){size_t n=strlen(control_body);snprintf(control_body+n,sizeof(control_body)-n,",\"service_data\":{\"brightness_pct\":%d}",s_control_pct);}
                    s_control[0]=0;body=control_body;
                } else if (!s_forecast_id) {
                    body = "\"type\":\"call_service\",\"domain\":\"weather\",\"service\":\"get_forecasts\",\"service_data\":{\"type\":\"daily\"},\"target\":{\"entity_id\":\"weather.home_assistant\"},\"return_response\":true";
                    s_forecast_id = s_next_id + 1;
                } else if (!s_panel_id) {
                    body = "\"type\":\"lovelace/config\",\"url_path\":\"doorcam-panel\"";
                    s_panel_id = s_next_id + 1;
                    s_panel_pending = true;
                } else if (!s_panel_pending && !s_states_id && s_refresh_pending) {
                    body = "\"type\":\"get_states\"";
                    s_refresh_pending = false;
                    s_states_id = s_next_id + 1;
                }
                if (body) id = ++s_next_id;
            }
            xSemaphoreGive(s_mutex);
            if (!body) break;
            char payload[384];
            int len = snprintf(payload, sizeof(payload), "{\"id\":%u,%s}", id, body);
            ESP_LOGI(TAG, "HA WS TX id=%u %s", id, body);
            if (len <= 0 || len >= sizeof(payload) ||
                esp_websocket_client_send_text(s_ws, payload, len, pdMS_TO_TICKS(1000)) != len) {
                ESP_LOGW(TAG, "HA WS send failed id=%u", id);
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                if (s_states_id == id) { s_states_id = 0; s_refresh_pending = true; }
                if (s_panel_id == id) { s_panel_pending = false; s_refresh_pending = true; }
                xSemaphoreGive(s_mutex);
                break;
            }
        }
    }
}
static bool s_person_detected;
static char s_weather[96];
static char s_forecast[64];
static char s_daily[7][64];
static char s_daily_condition[7][32];
bool dashboard_ha_daily_get(unsigned i, char *out, unsigned cap, char *condition, unsigned condition_cap)
{
    if (!s_mutex || i >= 7 || !out || !cap || !condition || !condition_cap) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(out,cap,"%s",s_daily[i]);
    snprintf(condition,condition_cap,"%s",s_daily_condition[i]);
    bool ok=s_snapshot.connected && s_daily[i][0];
    xSemaphoreGive(s_mutex);
    return ok;
}

static dashboard_ha_entity_t s_watched[DASH_HA_WATCH_MAX];
static unsigned s_watched_count;

void dashboard_ha_watch_set(const char ids[DASH_HA_WATCH_MAX][80], unsigned count)
{
    if (!s_mutex) return;
    if (count > DASH_HA_WATCH_MAX) count = DASH_HA_WATCH_MAX;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    dashboard_ha_entity_t previous[DASH_HA_WATCH_MAX];
    memcpy(previous, s_watched, sizeof(previous));
    unsigned old_count = s_watched_count;
    memset(s_watched, 0, sizeof(s_watched));
    s_watched_count = count;
    for (unsigned i = 0; i < count; ++i) {
        snprintf(s_watched[i].entity_id, sizeof(s_watched[i].entity_id), "%s", ids[i]);
        for (unsigned j = 0; j < old_count; ++j)
            if (!strcmp(ids[i], previous[j].entity_id)) {
                snprintf(s_watched[i].state, sizeof(s_watched[i].state), "%s", previous[j].state);
                break;
            }
    }
    s_refresh_pending = true;
    xSemaphoreGive(s_mutex);
    if (s_tx_task) xTaskNotifyGive(s_tx_task);
}

bool dashboard_ha_watch_get(const char *id, char *out, unsigned capacity)
{
    if (!id || !out || !capacity) return false;
    out[0] = 0;
    if (!s_mutex) return false;
    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_snapshot.connected)
        for (unsigned i = 0; i < s_watched_count; ++i)
            if (!strcmp(id, s_watched[i].entity_id) && s_watched[i].state[0]) {
                snprintf(out, capacity, "%s", s_watched[i].state);
                found = true;
                break;
            }
    xSemaphoreGive(s_mutex);
    return found;
}


bool dashboard_ha_person_detected(void)
{
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    bool detected=s_snapshot.connected && s_person_detected;
    xSemaphoreGive(s_mutex);
    return detected;
}

void dashboard_ha_live_snapshot(dashboard_ha_snapshot_t *out)
{
    if (!out) return;
    memset(out,0,sizeof(*out));
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    *out=s_snapshot;
    xSemaphoreGive(s_mutex);
}

static void save_entity(const char *id, const char *state, const char *friendly, const char *unit)
{
    if (!id || !state) return;
    if (strncmp(id,"light.",6) && strncmp(id,"switch.",7) &&
        strncmp(id,"sensor.",7) && strncmp(id,"binary_sensor.",14) &&
        strncmp(id,"climate.",8) && strncmp(id,"weather.",8)) return;
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    if (!strcmp(id,"binary_sensor.doorcam_person_occupancy")) {
        bool detected=!strcmp(state,"on");
        if (detected!=s_person_detected)
            ESP_LOGI(TAG,"DoorCam person: %s",state);
        s_person_detected=detected;
    }
    for (unsigned k = 0; k < s_watched_count; ++k)
        if (!strcmp(s_watched[k].entity_id, id))
            snprintf(s_watched[k].state, sizeof(s_watched[k].state),
                     "%s%s", state, unit ? unit : "");
    for (unsigned k=0;k<s_snapshot.panel_count;k++) {
        dashboard_ha_entity_t *card=&s_snapshot.panel_cards[k];
        if (!strcmp(card->entity_id,id)) {
            snprintf(card->state,sizeof(card->state),"%s%s",state,unit?unit:"");
            if (friendly && (!card->title[0] || !strcmp(card->title,id)))
                snprintf(card->title,sizeof(card->title),"%s",friendly);
        }
    }
    if (!s_catalog) s_catalog=heap_caps_calloc(HA_CATALOG_MAX,sizeof(*s_catalog),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (s_catalog && strlen(id)<sizeof(s_catalog[0].entity_id)) {
        unsigned k=0;
        while (k<s_catalog_count && strcmp(s_catalog[k].entity_id,id)) k++;
        if (k<HA_CATALOG_MAX) {
            if (k==s_catalog_count) s_catalog_count++;
            snprintf(s_catalog[k].entity_id,sizeof(s_catalog[k].entity_id),"%s",id);
            snprintf(s_catalog[k].title,sizeof(s_catalog[k].title),"%s",friendly?friendly:id);
            snprintf(s_catalog[k].state,sizeof(s_catalog[k].state),"%s%s",state,unit?unit:"");
        }
    }
    unsigned index=0;
    for (;index<s_snapshot.count;index++)
        if (!strcmp(s_snapshot.entities[index].entity_id,id)) break;
    if (index==s_snapshot.count) {
        if (s_snapshot.count<DASH_HA_MAX_ENTITIES) s_snapshot.count++;
        else {
            /* Keep the initial eight cards stable. Never rotate the whole
             * grid when HA reports another entity or a state changes. */
            xSemaphoreGive(s_mutex);
            return;
        }
    }
    if (strcmp(s_snapshot.entities[index].entity_id,id) != 0)
        snprintf(s_snapshot.entities[index].entity_id,sizeof(s_snapshot.entities[index].entity_id),"%s",id);
    if (strcmp(s_snapshot.entities[index].state,state) != 0)
        snprintf(s_snapshot.entities[index].state,sizeof(s_snapshot.entities[index].state),"%s%s",state,unit?unit:"");
    if (friendly)
        snprintf(s_snapshot.entities[index].title,sizeof(s_snapshot.entities[index].title),"%s",friendly);
    xSemaphoreGive(s_mutex);
}

bool dashboard_ha_weather_get(char *out, unsigned capacity)
{
    if (!s_mutex || !out || !capacity) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(out, capacity, "%s%s%s", s_weather, s_forecast[0] ? "\n" : "", s_forecast);
    bool ok = s_snapshot.connected && s_weather[0];
    xSemaphoreGive(s_mutex);
    return ok;
}

static void parse_state(cJSON *item)
{
    if (!cJSON_IsObject(item)) return;
    cJSON *id=cJSON_GetObjectItemCaseSensitive(item,"entity_id");
    cJSON *state=cJSON_GetObjectItemCaseSensitive(item,"state");
    cJSON *attrs=cJSON_GetObjectItemCaseSensitive(item,"attributes");
    cJSON *friendly=cJSON_GetObjectItemCaseSensitive(attrs,"friendly_name");
    cJSON *unit=cJSON_GetObjectItemCaseSensitive(attrs,"unit_of_measurement");
    if (cJSON_IsString(id) && !strcmp(id->valuestring,"weather.home_assistant")) {
        cJSON *t=cJSON_GetObjectItemCaseSensitive(attrs,"temperature");
        cJSON *h=cJSON_GetObjectItemCaseSensitive(attrs,"humidity");
        cJSON *u=cJSON_GetObjectItemCaseSensitive(attrs,"temperature_unit");
        xSemaphoreTake(s_mutex,portMAX_DELAY);
        s_weather[0]=0;
        if (cJSON_IsNumber(t)) snprintf(s_weather,sizeof(s_weather),"%.1f %s",t->valuedouble,cJSON_IsString(u)?u->valuestring:"");
        if (cJSON_IsNumber(h)) { size_t n=strlen(s_weather); snprintf(s_weather+n,sizeof(s_weather)-n,"\nВлажность: %.0f%%",h->valuedouble); }
        xSemaphoreGive(s_mutex);
    }
    if (cJSON_IsString(id) && cJSON_IsString(state))
        save_entity(id->valuestring,state->valuestring,
                    cJSON_IsString(friendly)?friendly->valuestring:NULL,
                    cJSON_IsString(unit)?unit->valuestring:NULL);
    if(cJSON_IsString(id)&&cJSON_IsString(state)&&!strncmp(id->valuestring,"light.",6)){
        cJSON *b=cJSON_GetObjectItemCaseSensitive(attrs,"brightness");
        int pct=!strcmp(state->valuestring,"off")?0:cJSON_IsNumber(b)?(b->valueint*100+127)/255:-1;
        xSemaphoreTake(s_mutex,portMAX_DELAY);for(unsigned i=0;i<s_catalog_count;i++)if(!strcmp(id->valuestring,s_catalog[i].entity_id)){s_brightness[i]=pct;break;}xSemaphoreGive(s_mutex);
    }
}


static void panel_add(cJSON *card, dashboard_ha_snapshot_t *panel)
{
    if (!cJSON_IsObject(card) || panel->panel_count >= DASH_HA_MAX_ENTITIES) return;
    cJSON *type=cJSON_GetObjectItemCaseSensitive(card,"type");
    cJSON *entity=cJSON_GetObjectItemCaseSensitive(card,"entity");
    cJSON *title=cJSON_GetObjectItemCaseSensitive(card,"name");
    if (!cJSON_IsString(title)) title=cJSON_GetObjectItemCaseSensitive(card,"title");
    if (cJSON_IsString(type) && !strcmp(type->valuestring,"entities")) {
        cJSON *items=cJSON_GetObjectItemCaseSensitive(card,"entities");
        cJSON *entry=NULL;
        cJSON_ArrayForEach(entry,items) {
            if (panel->panel_count>=DASH_HA_MAX_ENTITIES) break;
            cJSON *eid=cJSON_IsString(entry)?entry:cJSON_GetObjectItemCaseSensitive(entry,"entity");
            cJSON *ename=cJSON_IsObject(entry)?cJSON_GetObjectItemCaseSensitive(entry,"name"):NULL;
            if (!cJSON_IsString(eid)) continue;
            dashboard_ha_entity_t *dst=&panel->panel_cards[panel->panel_count++];
            snprintf(dst->entity_id,sizeof(dst->entity_id),"%s",eid->valuestring);
            snprintf(dst->title,sizeof(dst->title),"%s",cJSON_IsString(ename)?ename->valuestring:eid->valuestring);
        }
    } else if (cJSON_IsString(type) && cJSON_IsString(entity) &&
               (!strcmp(type->valuestring,"tile") || !strcmp(type->valuestring,"sensor") ||
                !strcmp(type->valuestring,"button") || !strcmp(type->valuestring,"weather-forecast") || !strcmp(type->valuestring,"entity"))) {
        dashboard_ha_entity_t *dst=&panel->panel_cards[panel->panel_count++];
        snprintf(dst->entity_id,sizeof(dst->entity_id),"%s",entity->valuestring);
        snprintf(dst->title,sizeof(dst->title),"%s",cJSON_IsString(title)?title->valuestring:entity->valuestring);
    }
}

static void panel_collect(cJSON *node, dashboard_ha_snapshot_t *panel, int depth)
{
    if (depth>5 || panel->panel_count>=DASH_HA_MAX_ENTITIES || !cJSON_IsObject(node)) return;
    cJSON *cards=cJSON_GetObjectItemCaseSensitive(node,"cards");
    cJSON *item=NULL;
    cJSON_ArrayForEach(item,cards) {
        panel_add(item,panel);
        panel_collect(item,panel,depth+1);
    }
    cJSON *sections=cJSON_GetObjectItemCaseSensitive(node,"sections");
    cJSON_ArrayForEach(item,sections) panel_collect(item,panel,depth+1);
}

static void parse_panel_config(cJSON *config)
{
    if (!cJSON_IsObject(config)) return;
    dashboard_ha_snapshot_t panel={0};
    cJSON *views=cJSON_GetObjectItemCaseSensitive(config,"views");
    cJSON *first=cJSON_GetArrayItem(views,0);
    panel_collect(first,&panel,0);
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    for (unsigned i=0;i<panel.panel_count;i++) {
        for (unsigned j=0;j<s_snapshot.panel_count;j++) {
            if (!strcmp(panel.panel_cards[i].entity_id,s_snapshot.panel_cards[j].entity_id)) {
                snprintf(panel.panel_cards[i].state,sizeof(panel.panel_cards[i].state),"%s",s_snapshot.panel_cards[j].state);
                if (!strcmp(panel.panel_cards[i].title,panel.panel_cards[i].entity_id))
                    snprintf(panel.panel_cards[i].title,sizeof(panel.panel_cards[i].title),"%s",s_snapshot.panel_cards[j].title);
                break;
            }
        }
    }
    s_snapshot.panel_count=panel.panel_count;
    memcpy(s_snapshot.panel_cards,panel.panel_cards,sizeof(panel.panel_cards));
    s_snapshot.panel_loaded=true;
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG,"DoorCam Panel config: %u supported entities",panel.panel_count);
}

static void process_message(char *message)
{
    cJSON *root=cJSON_Parse(message);
    if (!root) return;
    cJSON *type=cJSON_GetObjectItemCaseSensitive(root,"type");
    if (!cJSON_IsString(type)) { cJSON_Delete(root); return; }
    if (!strcmp(type->valuestring,"auth_required")) {
        char token[HA_WS_TOKEN_CAP]={0};
        nvs_handle_t h;
        if (nvs_open("doorcam_ha",NVS_READONLY,&h)==ESP_OK) {
            size_t n=sizeof(token);
            if (nvs_get_str(h,"token",token,&n)==ESP_OK) {
                cJSON *auth=cJSON_CreateObject();
                cJSON_AddStringToObject(auth,"type","auth");
                cJSON_AddStringToObject(auth,"access_token",token);
                char *payload=cJSON_PrintUnformatted(auth);
                if (payload) {
                    esp_websocket_client_send_text(s_ws,payload,strlen(payload),pdMS_TO_TICKS(1000));
                    memset(payload,0,strlen(payload)); free(payload);
                }
                cJSON_Delete(auth);
            }
            nvs_close(h);
        }
        memset(token,0,sizeof(token));
    } else if (!strcmp(type->valuestring,"auth_ok")) {
        xSemaphoreTake(s_mutex,portMAX_DELAY);
        s_next_id = s_forecast_id = s_panel_id = s_states_id = 0;
        s_initial_pending = true;
        s_panel_pending = true;
        s_refresh_pending = true;
        s_snapshot.connected=true;
        xSemaphoreGive(s_mutex);
        ESP_LOGI(TAG,"Home Assistant WebSocket authenticated");
        if (s_tx_task) xTaskNotifyGive(s_tx_task);
    } else if (!strcmp(type->valuestring,"auth_invalid")) {
        ESP_LOGW(TAG,"Home Assistant WebSocket authentication rejected");
    } else if (!strcmp(type->valuestring,"result")) {
        cJSON *id=cJSON_GetObjectItemCaseSensitive(root,"id");
        cJSON *success=cJSON_GetObjectItemCaseSensitive(root,"success");
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool forecast_result = cJSON_IsNumber(id) && s_forecast_id && id->valuedouble == s_forecast_id;
        bool panel_result = cJSON_IsNumber(id) && s_panel_id && id->valuedouble == s_panel_id;
        bool states_result = cJSON_IsNumber(id) && s_states_id && id->valuedouble == s_states_id;
        xSemaphoreGive(s_mutex);
        if (forecast_result && !cJSON_IsTrue(success)) {
            char *detail=cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(root,"error"));
            ESP_LOGW(TAG,"Gismeteo forecast request failed: %s",detail?detail:"unknown error");
            cJSON_free(detail);
        }
        if (forecast_result && cJSON_IsTrue(success)) {
            cJSON *response=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root,"result"),"response");
            cJSON *days=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(response,"weather.home_assistant"),"forecast");
            ESP_LOGI(TAG,"Gismeteo forecast received: %d days",cJSON_GetArraySize(days));
            cJSON *day=cJSON_GetArrayItem(days,0);
            cJSON *hi=cJSON_GetObjectItemCaseSensitive(day,"temperature");
            cJSON *lo=cJSON_GetObjectItemCaseSensitive(day,"templow");
            xSemaphoreTake(s_mutex,portMAX_DELAY);
            s_forecast[0]=0;
            memset(s_daily,0,sizeof(s_daily));
            memset(s_daily_condition,0,sizeof(s_daily_condition));
            for (unsigned i=0;i<7;i++) {
                cJSON *d=cJSON_GetArrayItem(days,i);
                cJSON *dt=cJSON_GetObjectItemCaseSensitive(d,"datetime");
                cJSON *h=cJSON_GetObjectItemCaseSensitive(d,"temperature");
                cJSON *l=cJSON_GetObjectItemCaseSensitive(d,"templow");
                cJSON *c=cJSON_GetObjectItemCaseSensitive(d,"condition");
                if (!cJSON_IsNumber(h)) continue;
                const char *date="--";
                if (cJSON_IsString(dt)) {
                    int y,m,day;
                    if (sscanf(dt->valuestring,"%4d-%2d-%2d",&y,&m,&day)==3 &&
                        y>=1900 && m>=1 && m<=12 && day>=1 && day<=31) {
                        static const int offsets[]={0,3,2,5,0,3,5,1,4,6,2,4};
                        static const char *week[]={"Вс","Пн","Вт","Ср","Чт","Пт","Сб"};
                        if (m<3) y--;
                        date=week[(y+y/4-y/100+y/400+offsets[m-1]+day)%7];
                    }
                }
                if (cJSON_IsNumber(l)) snprintf(s_daily[i],sizeof(s_daily[i]),"%s\n%.0f°\n%.0f°",date,h->valuedouble,l->valuedouble);
                else snprintf(s_daily[i],sizeof(s_daily[i]),"%s\n%.0f°\n--",date,h->valuedouble);
                if (cJSON_IsString(c)) snprintf(s_daily_condition[i],sizeof(s_daily_condition[i]),"%s",c->valuestring);
            }
            if (cJSON_IsNumber(hi) && cJSON_IsNumber(lo)) snprintf(s_forecast,sizeof(s_forecast),"%.0f / %.0f",hi->valuedouble,lo->valuedouble);
            xSemaphoreGive(s_mutex);
        }
        if (panel_result) {
            if (cJSON_IsTrue(success)) {
                parse_panel_config(cJSON_GetObjectItemCaseSensitive(root,"result"));
            }
            else {
                cJSON *error=cJSON_GetObjectItemCaseSensitive(root,"error");
                char *detail=cJSON_PrintUnformatted(error);
                ESP_LOGW(TAG,"DoorCam Panel config unavailable: %s",detail?detail:"unknown error");
                cJSON_free(detail);
            }
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_panel_pending = false;
            s_refresh_pending = true;
            xSemaphoreGive(s_mutex);
            if (s_tx_task) xTaskNotifyGive(s_tx_task);
        }
        if (states_result && !cJSON_IsTrue(success)) {
            char *detail=cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(root,"error"));
            ESP_LOGW(TAG,"HA get_states failed: %s",detail?detail:"unknown error");
            cJSON_free(detail);
        }
        if (states_result && cJSON_IsTrue(success)) {
            cJSON *states=cJSON_GetObjectItemCaseSensitive(root,"result");
            if (cJSON_IsArray(states)) {
                int64_t started_us = esp_timer_get_time();
                unsigned processed = 0;
                cJSON *item=NULL;
                cJSON_ArrayForEach(item,states) {
                    parse_state(item);
                    processed++;
                }
                ESP_LOGI(TAG,"HA states processed: %u, elapsed=%lld ms",
                         processed, (long long)((esp_timer_get_time()-started_us)/1000));
            }
        }
        if (states_result) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_states_id = 0;
            xSemaphoreGive(s_mutex);
            if (s_tx_task) xTaskNotifyGive(s_tx_task);
        }
    } else if (!strcmp(type->valuestring,"event")) {
        cJSON *event=cJSON_GetObjectItemCaseSensitive(root,"event");
        cJSON *data=cJSON_GetObjectItemCaseSensitive(event,"data");
        cJSON *next=cJSON_GetObjectItemCaseSensitive(data,"new_state");
        cJSON *eid=cJSON_GetObjectItemCaseSensitive(data,"entity_id");
        if (cJSON_IsNull(next) && cJSON_IsString(eid) &&
            !strcmp(eid->valuestring,"binary_sensor.doorcam_chelovek"))
            save_entity(eid->valuestring,"unavailable",NULL,NULL);
        else parse_state(next);
    }
    cJSON_Delete(root);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_websocket_event_data_t *e=(esp_websocket_event_data_t *)event_data;
    if (event_id==WEBSOCKET_EVENT_DISCONNECTED || event_id==WEBSOCKET_EVENT_ERROR) {
        xSemaphoreTake(s_mutex,portMAX_DELAY);
        s_snapshot.connected=false;
        s_person_detected=false;
        for (unsigned i = 0; i < s_watched_count; ++i) s_watched[i].state[0] = 0;
        xSemaphoreGive(s_mutex);
    } else if (event_id==WEBSOCKET_EVENT_DATA && e && e->op_code==0x1) {
        /* Reassemble text frames, including fragmented TCP/WebSocket delivery. */
        if (e->payload_offset==0) {
            s_received=0; s_expected=e->payload_len;
        }
        if (s_message && e->payload_offset==s_received &&
            s_expected>0 && s_expected<HA_WS_MESSAGE_CAP &&
            e->data_len>=0 && s_received+e->data_len<=s_expected) {
            memcpy(s_message+s_received,e->data_ptr,e->data_len);
            s_received+=e->data_len;
            if (s_received==s_expected) {
                s_message[s_received]=0;
                process_message(s_message);
                s_received=0; s_expected=0;
            }
        }
    }
}

esp_err_t dashboard_ha_live_start(void)
{
    if (s_started) return ESP_OK;
    if (!dashboard_ha_has_token()) return ESP_ERR_NOT_FOUND;
    s_mutex=xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    s_message=heap_caps_malloc(HA_WS_MESSAGE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_message) { vSemaphoreDelete(s_mutex); s_mutex=NULL; return ESP_ERR_NO_MEM; }
    esp_websocket_client_config_t cfg={
        .uri="ws://192.168.0.215:8123/api/websocket",
        .buffer_size=2048,
        .reconnect_timeout_ms=5000,
        .network_timeout_ms=10000,
        .task_stack=8192,
    };
    s_ws=esp_websocket_client_init(&cfg);
    esp_err_t err=ESP_FAIL;
    if (!s_ws) goto fail;
    err=esp_websocket_register_events(s_ws,WEBSOCKET_EVENT_ANY,ws_event,NULL);
    if (err!=ESP_OK) goto fail;
    ESP_LOGI(TAG,"Before WS start: internal=%u largest=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    err=esp_websocket_client_start(s_ws);
    if (err!=ESP_OK) goto fail;
    if (xTaskCreate(ha_tx_task, "ha_tx", 4096, NULL, 5, &s_tx_task) != pdPASS) {
        esp_websocket_client_stop(s_ws);
        err=ESP_ERR_NO_MEM;
        goto fail;
    }
    s_started=true;
    xTaskNotifyGive(s_tx_task);
    return ESP_OK;
fail:
    if (s_ws) { esp_websocket_client_destroy(s_ws); s_ws=NULL; }
    free(s_message); s_message=NULL;
    /* Keep the mutex alive: UI readers may already have observed it. */
    return err;
}


bool dashboard_ha_is_connected(void)
{
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex,portMAX_DELAY);
    bool connected=s_snapshot.connected;
    xSemaphoreGive(s_mutex);
    return connected;
}
