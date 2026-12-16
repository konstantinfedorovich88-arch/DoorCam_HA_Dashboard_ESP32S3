#include "doorcam_ota.h"
#include "doorcam_service_password.h"
#include "doorcam_ringtone.h"
#include "dashboard_video.h"
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "dashboard_ha.h"
#include "esp_http_server.h"
#include "esp_random.h"
#include "esp_log.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/portmacro.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static const char *TAG = "DASH_HA_WEB";
static httpd_handle_t s_server;
static char s_code[13];
static unsigned s_failures;
static portMUX_TYPE layout_lock=portMUX_INITIALIZER_UNLOCKED;
static char live_layout[2048];
void dashboard_web_publish_layout(const char *json)
{
    portENTER_CRITICAL(&layout_lock);
    snprintf(live_layout,sizeof(live_layout),"%s",json);
    portEXIT_CRITICAL(&layout_lock);
}

static const char PAGE[] =
"<!doctype html><html lang='en'><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>DoorCam Home Assistant setup</title>"
"<style>body{font:16px system-ui;background:#142033;color:#fff;max-width:520px;margin:5vh auto;padding:20px}"
"input,button{box-sizing:border-box;width:100%;padding:13px;margin:8px 0 18px;border-radius:8px;border:1px solid #778}"
"button{background:#2585d0;color:white;border:0}small{color:#ccc}</style>"
"<h2>DoorCam - Home Assistant</h2><p><a style='color:#7fc8f8' href='/dashboard'>Редактор карточек</a> · <a href='/firmware'>Прошивка</a> · <a href='/ringtone'>Мелодия</a></p>"
"<p>Server: http://192.168.0.215:8123</p>"
"<form action='/ha/save' method='POST'>"
"<label>Setup code (shown on dashboard display)</label>"
"<input name='code' autocomplete='off' required maxlength='12'>"
"<label>Long-Lived Access Token</label>"
"<input name='token' type='password' autocomplete='off' required maxlength='511'>"
"<button type='submit'>Save token</button></form>"
"<small>Local HTTP is not encrypted. Use only on a trusted private Wi-Fi network."
" Never expose this setup page to the internet.</small></html>";

static esp_err_t page_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_form_value(const char *body, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (*p) {
        const char *end = strchr(p, '&');
        if (!end) end = p + strlen(p);
        if ((size_t)(end-p) > klen && !memcmp(p,key,klen) && p[klen]=='=') {
            p += klen+1;
            size_t n = 0;
            while (p < end) {
                unsigned char c = (unsigned char)*p++;
                if (c == '+') c = ' ';
                else if (c == '%') {
                    if (end-p < 2) return false;
                    int a=hexval(p[0]),b=hexval(p[1]);
                    if (a<0 || b<0) return false;
                    c = (unsigned char)((a<<4)|b);
                    p+=2;
                }
                if (!c || n+1 >= cap) return false;
                out[n++] = (char)c;
            }
            out[n]=0;
            return true;
        }
        p = *end ? end+1 : end;
    }
    return false;
}

static esp_err_t save_post(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (s_failures >= 5) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_sendstr(req, "Setup locked until reboot");
    }
    if (req->content_len <= 0 || req->content_len > 1200) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        return httpd_resp_sendstr(req, "Invalid request size");
    }
    char *body = calloc((size_t)req->content_len + 1,1);
    if (!body) return httpd_resp_send_500(req);
    int total=0;
    while (total < req->content_len) {
        int n = httpd_req_recv(req,body+total,req->content_len-total);
        if (n <= 0) { free(body); return ESP_FAIL; }
        total += n;
    }
    char code[16]={0};
    char token[512]={0};
    bool valid = decode_form_value(body,"code",code,sizeof(code)) &&
                 decode_form_value(body,"token",token,sizeof(token)) &&
                 strlen(code)==12 && strcmp(code,s_code)==0;
    memset(body,0,(size_t)req->content_len);
    free(body);
    if (!valid) {
        s_failures++;
        memset(token,0,sizeof(token));
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Incorrect setup code or invalid form");
    }
    esp_err_t err = dashboard_ha_save_token(token);
    memset(token,0,sizeof(token));
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Could not save token; check its length");
    }
    /* One successful provisioning per boot: reboot to replace the token. */
    s_failures=5;
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    return httpd_resp_sendstr(req, "<h2>Token saved</h2><p>Use Test auth on the dashboard.</p>");
}


static const char EDITOR[] =
"<!doctype html><html lang='ru'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>DoorCam — карточки</title><style>body{font:16px system-ui;background:#101827;color:#fff;max-width:1250px;margin:auto;padding:20px}"
"input,select,button{box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #61718a;background:#24354b;color:white}"
"input{width:100%}button{cursor:pointer;background:#2563eb}button:disabled{opacity:.5}"
".workspace{display:grid;grid-template-columns:minmax(0,800px) minmax(250px,1fr);gap:20px;align-items:start}.screen{background:#101827;border:1px solid #475569;border-radius:12px;padding:1.5%;aspect-ratio:800/480;display:flex;flex-direction:column;box-sizing:border-box;container-type:inline-size}.head{display:grid;grid-template-columns:1fr 1fr 1fr;align-items:center;height:12%;border-bottom:1px solid #334155}.head b{color:#6ee7a0;font-size:3.6cqw}.head strong{text-align:center;font-size:5.5cqw}.head small{text-align:right;font-size:2.2cqw}.viewport{flex:1;overflow:auto;min-height:0;margin:1% 0}.grid{position:relative}.card{position:absolute;box-sizing:border-box;background:#1d3044;padding:1.5%;border-radius:8px;cursor:pointer;overflow:hidden;font-size:2.4cqw}.card strong{display:block;font-size:4cqw;margin-top:1%}.card small{display:block;color:#7fc8f8;font-size:2cqw}.footer{display:flex;gap:2%;height:15%;align-items:stretch}.footer span{background:#24354b;border-radius:8px;flex:1;display:grid;place-items:center;font-size:2.4cqw}.addcard{border:1px dashed #7fc8f8;background:transparent;color:#7fc8f8;display:grid;place-items:center}.props{background:#172335;padding:16px;border-radius:12px}@media(max-width:900px){.workspace{grid-template-columns:1fr}}"
".card.sel{outline:2px solid #60a5fa}.card[draggable=true]{cursor:grab}.card.dragover{outline:2px dashed #6ee7a0}.grid.dragging{background:linear-gradient(90deg,#29466455 49%,transparent 49%,transparent 51%,#29466455 51%)}.wide{grid-column:span 2}.tools{display:flex;flex-wrap:wrap;gap:8px;margin:12px 0}"
"label{display:block;margin:10px 0 5px}small{color:#cbd5e1}</style>"
"<a href='/firmware' style='color:#7fc8f8'>Обновление прошивки</a><h2>DoorCam — главный экран</h2><p>Редактор карточек Home Assistant</p>"
"<label>Код настройки с дисплея</label><input id='code' maxlength='12' autocomplete='off' placeholder='12 символов'>"
"<div class='tools'><button onclick='load()'>Загрузить</button><button onclick='save()'>Сохранить в панели</button>"
"</div><p><small>Перетащите карточку в нужную колонку или на другую карточку. Для применения нажмите Сохранить.</small></p><div class='workspace'><div class='screen'><div class='head'><b>Мой дом</b><strong id='clock'>--:--</strong><small id='date'></small></div><div class='viewport'><div id='grid' class='grid'></div></div><div class='footer'><span>Мастер выключатель</span><span>Просмотр камеры</span></div></div><section class='props'><dialog id='picker' style='background:#172335;color:white;border:1px solid #61718a;border-radius:12px;width:min(90vw,600px)'><h3>Сущности Home Assistant</h3><input id='search' placeholder='Поиск по названию или Entity ID' oninput='filterCatalog()'><select id='domain' onchange='filterCatalog()'><option value=''>Все типы</option><option>sensor</option><option>binary_sensor</option><option>light</option><option>switch</option><option>climate</option><option>weather</option></select><div id='results' style='max-height:45vh;overflow:auto'></div><div class='tools'><button onclick='manualAdd()'>Вручную</button><button onclick=\"$('picker').close()\">Закрыть</button></div></dialog>"
"<h3>Выбранная карточка</h3><label>Название</label><input id='title' maxlength='63' oninput='edit()'>"
"<label>Entity ID Home Assistant</label><input id='entity' maxlength='79' oninput='edit()' placeholder='sensor.temperature'>"
"<label>Второй датчик (влажность) <button onclick='pickSecondary()'>Выбрать из HA</button></label><input id='entity2' maxlength='79' oninput='edit()' placeholder='sensor.humidity'>"
"<label>Размер</label><select id='size' onchange='edit()'><option value='half'>Половина</option><option value='wide'>Широкая</option></select>"
"<label>Колонка</label><select id='column' onchange='edit()'><option value='auto'>Авто</option><option value='left'>Слева</option><option value='right'>Справа</option></select>"
"<div id='controlbox' hidden><label><input type='checkbox' style='width:auto' id='control' onchange='edit()'> Управление нажатием на панели</label><div id='controlstyle'><label>Вид управления</label><select id='controlmode' onchange='controlStyle()'><option value='button'>Кнопка ON/OFF</option><option value='slider'>Ползунок яркости</option></select><label>Фон ON <input type='color' id='on_bg' onchange='controlStyle()'></label><label>Фон OFF <input type='color' id='off_bg' onchange='controlStyle()'></label><label>Текст ON <input type='color' id='on_fg' onchange='controlStyle()'></label><label>Текст OFF <input type='color' id='off_fg' onchange='controlStyle()'></label><label>Иконка ON <input type='color' id='on_ic' onchange='controlStyle()'></label><label>Иконка OFF <input type='color' id='off_ic' onchange='controlStyle()'></label></div></div><h3>Оформление</h3><label>Иконка</label><select id='icon' onchange='iconEdit()'><option value=''>Без иконки</option><option value='power'>Питание</option><option value='light'>Изображение</option><option value='wifi'>Wi-Fi</option><option value='battery'>Батарея</option><option value='home'>Дом</option><option value='audio'>Звук</option><option value='settings'>Настройки</option><option value='check'>Галочка</option></select><label>Цвет иконки <input type='color' id='ic' onchange='iconEdit()'></label><label>Фон <input type='color' id='bg' onchange='appearance()'></label><label>Цвет показаний <input type='color' id='fg' onchange='appearance()'></label><label><input type='checkbox' style='width:auto' id='showtitle' onchange='appearance()'> Показывать название</label><label><input type='checkbox' style='width:auto' id='smalltext' onchange='appearance()'> Компактный текст</label><button onclick='resetAppearance()'>Стандартное оформление</button><div id='weather'><label><input style='width:auto' type='checkbox' id='current' onchange='edit()'> Текущая погода</label><label><input style='width:auto' type='checkbox' id='forecast' onchange='edit()'> Прогноз на 7 дней</label></div>"
"<div class='tools'><button onclick='move(-1)'>↑ Выше</button><button onclick='move(1)'>↓ Ниже</button>"
"<button onclick='removeCard()'>Удалить</button></div></section></div><p id='status'></p>"
"<small>Только локальная сеть. HTTP не шифрует данные. Код настройки не сохраняется в браузере.</small>"
"<script>let cards=[],selected=-1,loaded=false;"
"const $=id=>document.getElementById(id);"
"function status(t){$('status').textContent=t}"
"let dragging=-1;function dropCard(e,target){e.preventDefault();e.stopPropagation();if(dragging<0||dragging>=cards.length)return;const g=$('grid'),rect=g.getBoundingClientRect(),col=e.clientX<rect.left+rect.width/2?'left':'right',from=dragging;const c=cards[from];c.column=col;let to=target;if(target>=0&&target!==from){const t=e.currentTarget.getBoundingClientRect();to=target+(e.clientY>t.top+t.height/2?1:0)}else if(target<0)to=cards.length;else to=from;cards.splice(from,1);if(to>from)to--;to=Math.max(0,Math.min(to,cards.length));cards.splice(to,0,c);selected=to;dragging=-1;g.classList.remove('dragging');draw();status('Расположение изменено. Сохраните в панели')}"
"function drawGrid(){const g=$('grid');g.replaceChildren();g.ondragover=e=>{if(dragging>=0)e.preventDefault()};g.ondrop=e=>dropCard(e,-1);const y=[0,0],split=cards.some(c=>c.entity_id?.startsWith('weather.'));let forecast=false;function tile(i,col,wide,title,kind,c){const top=wide?Math.max(...y):y[col];if(wide)y[0]=y[1]=top+132;else y[col]+=132;const d=document.createElement('div');d.className='card '+(i===selected?'sel':'');d.style.left=(wide?0:col*394/776*100)+'%';d.style.top=top/776*100+'cqw';d.style.width=(wide?100:382/776*100)+'%';d.style.height=128/776*100+'cqw';const b=document.createElement('b');b.textContent=title;if(kind==='forecast'||c.show_title!==false)d.append(b);if(kind!=='forecast'&&c.icon){const ico=document.createElement('span');ico.style.cssText='position:absolute;right:4%;top:9%;font-size:3cqw;color:'+(c.ic||'#7fc8f8');ico.textContent=({power:'⏻',light:'▧',wifi:'◔',battery:'▰',home:'⌂',audio:'♪',settings:'⚙',check:'✓'})[c.icon]||'';d.append(ico)}if(kind!=='forecast'&&c.bg)d.style.background=c.bg;if(kind==='forecast'){const days=document.createElement('small');days.textContent='Вс   Пн   Вт   Ср   Чт   Пт   Сб';const v=document.createElement('strong');v.textContent='☁  ☀  ☁  ☂  ☁  ☀  ☁';d.append(days,v)}else{const v=document.createElement('strong');if(c.fg)v.style.color=c.fg;if(c.small_text)v.style.fontSize='2.4cqw';v.textContent=catalog.find(e=>e.entity_id===c.entity_id)?.state||'--';d.append(v);if(c.entity_id_2||kind==='weather'){const h=document.createElement('small');h.textContent=c.entity_id_2?(catalog.find(e=>e.entity_id===c.entity_id_2)?.state||'--'): 'Влажность: --%';d.append(h)}}d.draggable=true;d.ondragstart=e=>{dragging=i;e.dataTransfer.effectAllowed='move';e.dataTransfer.setData('text/plain',String(i));g.classList.add('dragging')};d.ondragend=()=>{dragging=-1;g.classList.remove('dragging');g.querySelectorAll('.dragover').forEach(x=>x.classList.remove('dragover'))};d.ondragover=e=>{if(dragging>=0){e.preventDefault();d.classList.add('dragover')}};d.ondragleave=()=>d.classList.remove('dragover');d.ondrop=e=>dropCard(e,i);if(c.control&&kind!=='forecast'){const tag=document.createElement('small');const item=catalog.find(e=>e.entity_id===c.entity_id),state=item?.state,k=state==='on'?'on':'off';if(state==='on'||state==='off'){d.style.background=c[k+'_bg']||(k==='on'?'#14532d':'#452329');const v=d.querySelector('strong');if(v){v.textContent=k==='on'?'Включено':'Выключено';v.style.color=c[k+'_fg']||(k==='on'?'#6ee7a0':'#f87171')}const ico=d.querySelector('span');if(ico)ico.style.color=c[k+'_ic']||(k==='on'?'#facc15':'#94a3b8')}if(c.control_mode==='slider'&&c.entity_id.startsWith('light.')){const bar=document.createElement('input');bar.type='range';bar.disabled=true;bar.value=Math.max(0,item?.brightness??0);bar.style.cssText='width:95%;padding:0;height:12px';d.append(bar)}else{tag.textContent='ON / OFF';d.append(tag)}}d.onclick=()=>{selected=i;draw()};g.append(d)}cards.forEach((c,i)=>{const weather=c.entity_id?.startsWith('weather.'),special=c.entity_id==='weather.home_assistant',col=c.column==='left'?0:c.column==='right'?1:split?(weather?1:0):(y[0]<=y[1]?0:1);if(!special||c.show_current!==false)tile(i,col,c.size==='wide',c.title==='0xa4c13884c062e7b9'?'Климат':c.title||'Без названия',weather?'weather':'sensor',c);if(special&&c.show_forecast!==false&&!forecast){tile(i,col,false,'Прогноз на 7 дней','forecast',c);forecast=true}});const col=y[0]<=y[1]?0:1;const d=document.createElement('button');d.className='card addcard';d.textContent='+ Добавить карточку';d.style.left=col*394/776*100+'%';d.style.top=y[col]/776*100+'cqw';d.style.width=382/776*100+'%';d.style.height=128/776*100+'cqw';d.onclick=add;d.disabled=cards.length>=8;g.append(d);y[col]+=132;g.style.height=Math.max(...y)/776*100+'cqw'}function clock(){const d=new Date();$('clock').textContent=d.toLocaleTimeString('ru-RU',{hour:'2-digit',minute:'2-digit'});$('date').textContent=d.toLocaleDateString('ru-RU')}clock();setInterval(clock,1000);"
"function draw(){drawGrid();const c=cards[selected];$('title').value=c?c.title:'';$('entity').value=c?c.entity_id:'';$('entity2').value=c?(c.entity_id_2||''):'';"
"$('controlbox').hidden=!/^(switch|light)\\./.test(c?.entity_id||'');$('control').checked=c?.control===true;syncControl(c);$('icon').value=c?.icon||'';$('ic').value=c?.ic||'#7fc8f8';$('bg').value=c?.bg||'#101827';$('fg').value=c?.fg||'#f1f5f9';$('showtitle').checked=c?.show_title!==false;$('smalltext').checked=c?.small_text===true;$('size').value=c&&c.size==='wide'?'wide':'half';$('column').value=c?.column||'auto';$('current').checked=c?.show_current!==false;$('forecast').checked=c?.show_forecast!==false;$('weather').hidden=c?.entity_id!=='weather.home_assistant'}"
"const controlKeys=[\"on_bg\",\"off_bg\",\"on_fg\",\"off_fg\",\"on_ic\",\"off_ic\"],controlDefaults=[\"#14532d\",\"#452329\",\"#6ee7a0\",\"#f87171\",\"#facc15\",\"#94a3b8\"];function syncControl(c){$('controlstyle').hidden=!c?.control;$('controlmode').options[1].disabled=!c?.entity_id?.startsWith('light.');$('controlmode').value=c?.control_mode==='slider'&&c?.entity_id?.startsWith('light.')?'slider':'button';controlKeys.forEach((k,i)=>$(k).value=c?.[k]||controlDefaults[i])}function controlStyle(){if(selected<0)return;let c=cards[selected];c.control_mode=$('controlmode').value;controlKeys.forEach((k,i)=>{if($(k).value===controlDefaults[i])delete c[k];else c[k]=$(k).value});drawGrid()}"
"function iconEdit(){if(selected<0)return;cards[selected].icon=$('icon').value;cards[selected].ic=$('ic').value;drawGrid()}function appearance(){if(selected<0)return;let c=cards[selected];c.bg=$('bg').value;c.fg=$('fg').value;c.show_title=$('showtitle').checked;c.small_text=$('smalltext').checked;drawGrid()}function resetAppearance(){if(selected<0)return;let c=cards[selected];for(let k of ['bg','fg','show_title','small_text','icon','ic'])delete c[k];draw()}"
"function edit(){if(selected<0)return;const c=cards[selected];c.title=$('title').value;"
"c.entity_id=$('entity').value;c.control=/^(switch|light)\\./.test(c.entity_id)&&$('control').checked;$('controlbox').hidden=!/^(switch|light)\\./.test(c.entity_id);syncControl(c);c.entity_id_2=$('entity2').value;c.size=$('size').value;c.column=$('column').value;if(c.entity_id==='weather.home_assistant'){c.show_current=$('current').checked;c.show_forecast=$('forecast').checked} $('weather').hidden=c.entity_id!=='weather.home_assistant';drawGrid()}"
"let catalog=[],secondaryMode=false;async function pickSecondary(){if(selected<0)return;secondaryMode=true;await openCatalog()}async function add(){secondaryMode=false;if(!loaded||cards.length>=8){status('Загрузите конфигурацию; максимум 8 карточек');return} await openCatalog()}async function openCatalog(){$('picker').showModal();$('results').textContent='Загрузка...';try{let r=await fetch('/dashboard/entities',{headers:{'X-DoorCam-Code':$('code').value.trim()}});if(!r.ok)throw Error('HTTP '+r.status);catalog=await r.json();filterCatalog()}catch(e){$('results').textContent='Ошибка: '+e.message}}function filterCatalog(){let q=$('search').value.toLowerCase(),domain=$('domain').value,g=$('results');g.replaceChildren();let list=catalog.filter(c=>(!domain||c.entity_id.startsWith(domain+'.'))&&(c.title+' '+c.entity_id).toLowerCase().includes(q));if(!list.length)g.textContent='Нет сущностей';for(const c of list){let b=document.createElement('button');b.style.cssText='display:block;width:100%;text-align:left;margin:6px 0';b.textContent=c.title+' — '+c.entity_id;b.onclick=()=>{if(secondaryMode){if(selected<0||c.entity_id===cards[selected].entity_id)return;cards[selected].entity_id_2=c.entity_id}else{if(cards.length>=8)return;cards.push({title:c.title,entity_id:c.entity_id,size:'half'});selected=cards.length-1;}$('picker').close();draw()};g.append(b)}}"
"function manualAdd(){$('picker').close();if(secondaryMode){$('entity2').focus();return}if(!loaded){status('Сначала загрузите конфигурацию');return}if(cards.length>=8){status('Максимум 8 карточек');return}"
"cards.push({title:'Новая карточка',entity_id:'',entity_id_2:'',size:'normal'});selected=cards.length-1;draw()}"
"function move(n){let j=selected+n;if(selected<0||j<0||j>=cards.length)return;"
"[cards[selected],cards[j]]=[cards[j],cards[selected]];selected=j;draw()}"
"function removeCard(){if(selected<0)return;cards.splice(selected,1);selected=Math.min(selected,cards.length-1);draw()}"
"async function refreshValues(){if(!loaded)return;try{let r=await fetch('/dashboard/entities',{cache:'no-store',headers:{'X-DoorCam-Code':$('code').value.trim()}});if(r.ok){catalog=await r.json();if(dragging<0)drawGrid()}}catch(e){}}setInterval(()=>{if(!$('picker').open&&dragging<0)refreshValues()},10000);"
"async function load(){try{let r=await fetch('/dashboard/config',{cache:'no-store',headers:{'X-DoorCam-Code':$('code').value.trim()}});"
"if(!r.ok)throw Error('HTTP '+r.status);let data=await r.json();cards=data.cards||[];loaded=true;await refreshValues();"
"selected=cards.length?0:-1;draw();status('Конфигурация загружена')}"
"catch(e){status('Ошибка загрузки: '+e.message)}}"
"async function save(){if(!loaded){status('Сначала загрузите конфигурацию');return}let code=$('code').value.trim();if(!/^[0-9A-Fa-f]{12}$/.test(code)){status('Введите 12-значный код с дисплея');return}"
"try{let r=await fetch('/dashboard/config',{method:'POST',headers:{'Content-Type':'application/json','X-DoorCam-Code':code},"
"body:JSON.stringify({cards})});let t=await r.text();status(r.ok?'Сохранено в панели':('Ошибка: '+t))}"
"catch(e){status('Ошибка сети: '+e.message)}}draw();</script></html>";

#define DASH_CARDS_MAX 8
#define DASH_CONFIG_MAX 2048
static bool config_authorized(httpd_req_t *req)
{
    char code[16]={0};
    return s_code[0] && httpd_req_get_hdr_value_len(req,"X-DoorCam-Code")==12 &&
        httpd_req_get_hdr_value_str(req,"X-DoorCam-Code",code,sizeof(code))==ESP_OK &&
        !strcmp(code,s_code);
}
static esp_err_t editor_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, EDITOR, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t config_get(httpd_req_t *req)
{
    if (!config_authorized(req)) {
        httpd_resp_set_status(req,"403 Forbidden");
        return httpd_resp_sendstr(req,"Incorrect setup code");
    }
    char *data = malloc(DASH_CONFIG_MAX);
    if (!data) return httpd_resp_send_500(req);
    portENTER_CRITICAL(&layout_lock);
    memcpy(data,live_layout,sizeof(live_layout));
    portEXIT_CRITICAL(&layout_lock);
    nvs_handle_t nvs;
    size_t len=DASH_CONFIG_MAX;
    esp_err_t err=nvs_open("doorcam_cards",NVS_READONLY,&nvs);
    if (err==ESP_OK) {
        err=nvs_get_str(nvs,"override",data,&len);
        nvs_close(nvs);
    }
    if (!data[0]) snprintf(data,DASH_CONFIG_MAX,"{\"cards\":[]}");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    err = httpd_resp_sendstr(req, data);
    free(data);
    return err;
}

static bool valid_card_string(const char *s, size_t max_len)
{
    if (!s || strlen(s) > max_len) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
        if (*p < 0x20 || *p == 0x7f) return false;
    return true;
}

extern unsigned dashboard_ha_catalog_get(unsigned offset,dashboard_ha_entity_t *out,unsigned cap);
static esp_err_t entities_get(httpd_req_t *req)
{
    if (!config_authorized(req)) {
        httpd_resp_set_status(req,"403 Forbidden");
        return httpd_resp_sendstr(req,"Incorrect setup code");
    }
    httpd_resp_set_type(req,"application/json; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    if (httpd_resp_sendstr_chunk(req,"[")!=ESP_OK) return ESP_FAIL;
    dashboard_ha_entity_t item;
    for (unsigned i=0;i<256 && dashboard_ha_catalog_get(i,&item,1);i++) {
        cJSON *obj=cJSON_CreateObject();
        if (!obj) return ESP_FAIL;
        cJSON_AddStringToObject(obj,"title",item.title);
        cJSON_AddStringToObject(obj,"entity_id",item.entity_id);
        cJSON_AddStringToObject(obj,"state",item.state);
        extern int dashboard_ha_brightness(const char *id);
        if(!strncmp(item.entity_id,"light.",6))cJSON_AddNumberToObject(obj,"brightness",dashboard_ha_brightness(item.entity_id));
        char *json=cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (!json) return ESP_FAIL;
        esp_err_t err=i?httpd_resp_sendstr_chunk(req,","):ESP_OK;
        if (err==ESP_OK) err=httpd_resp_sendstr_chunk(req,json);
        cJSON_free(json);
        if (err!=ESP_OK) return err;
    }
    if (httpd_resp_sendstr_chunk(req,"]")!=ESP_OK) return ESP_FAIL;
    return httpd_resp_sendstr_chunk(req,NULL);
}

static esp_err_t config_post(httpd_req_t *req)
{
    if (!config_authorized(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Incorrect setup code");
    }
    if (req->content_len < 2 || req->content_len >= DASH_CONFIG_MAX) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        return httpd_resp_sendstr(req, "Configuration too large");
    }
    char *body = calloc((size_t)req->content_len + 1, 1);
    if (!body) return httpd_resp_send_500(req);
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) { free(body); return ESP_FAIL; }
        got += n;
    }
    cJSON *root = cJSON_Parse(body);
    cJSON *cards = cJSON_GetObjectItemCaseSensitive(root, "cards");
    bool valid = cJSON_IsObject(root) && cJSON_IsArray(cards) &&
                 cJSON_GetArraySize(cards) <= DASH_CARDS_MAX;
    cJSON *card = NULL;
    if (valid) cJSON_ArrayForEach(card, cards) {
        cJSON *title = cJSON_GetObjectItemCaseSensitive(card, "title");
        cJSON *entity = cJSON_GetObjectItemCaseSensitive(card, "entity_id");
        cJSON *secondary = cJSON_GetObjectItemCaseSensitive(card, "entity_id_2");
        cJSON *size = cJSON_GetObjectItemCaseSensitive(card, "size");
        if (!cJSON_IsObject(card) || !cJSON_IsString(title) ||
            !cJSON_IsString(entity) || (size && !cJSON_IsString(size)) ||
            !valid_card_string(title->valuestring, 63) ||
            !valid_card_string(entity->valuestring, 79) ||
            (secondary && (!cJSON_IsString(secondary) ||
             !valid_card_string(secondary->valuestring, 79) ||
             (secondary->valuestring[0] && !strchr(secondary->valuestring, '.')))) ||
            (entity->valuestring[0] && !strchr(entity->valuestring, '.')) ||
            (size && strcmp(size->valuestring, "normal") && strcmp(size->valuestring, "half") && strcmp(size->valuestring, "wide"))) {
            valid = false;
            break;
        }
    }
    if (!valid) {
        cJSON_Delete(root);
        free(body);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Invalid cards configuration");
    }
    /* LVGL polls this override from NVS. */
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("doorcam_cards", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        size_t old_len=0;
        bool same=false;
        if(nvs_get_str(nvs,"override",NULL,&old_len)==ESP_OK&&old_len==strlen(body)+1){
            char *old=malloc(old_len);
            if(old){same=nvs_get_str(nvs,"override",old,&old_len)==ESP_OK&&!strcmp(old,body);free(old);}
        }
        if(!same){err=nvs_set_str(nvs,"override",body);if(err==ESP_OK)err=nvs_commit(nvs);}
        else ESP_LOGI(TAG,"Layout unchanged; flash write skipped");
        nvs_close(nvs);
    }
    cJSON_Delete(root);
    free(body);
    if (err != ESP_OK) return httpd_resp_send_500(req);
    ESP_LOGI(TAG, "Dashboard card layout saved");
    return httpd_resp_sendstr(req, "Saved");
}

static esp_err_t firmware_get(httpd_req_t *req)
{
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    const esp_app_desc_t *app=esp_app_get_description();
    char info[256];
    snprintf(info,sizeof(info),"<p>Version: %.32s | Build: %.16s %.16s</p>",app->version,app->date,app->time);
    httpd_resp_sendstr_chunk(req,"<!doctype html><meta charset='utf-8'><meta name='viewport' content='width=device-width'><title>DoorCam OTA</title><style>body{background:#101827;color:white;font:18px system-ui;max-width:650px;margin:30px auto;padding:20px}input,button{padding:12px;margin:10px 0}progress{width:100%}a{color:#7fc8f8}</style><a href='/dashboard'>Карточки</a> · <a href='/ringtone'>Мелодия и пароль</a><h2>Обновление прошивки</h2>");
    httpd_resp_sendstr_chunk(req,info);
    httpd_resp_sendstr_chunk(req,"<p>Только BIN приложения ESP32-S3 DoorCam. Не отключайте питание.</p><input id='code' type='password' maxlength='63' placeholder='Сервисный пароль или код'><br><input id='file' type='file' accept='.bin'><br><button id='go' onclick='upload()'>Обновить</button><progress id='progress' max='100' value='0'></progress><p id='status'></p><script>function upload(){const f=document.getElementById('file').files[0],c=document.getElementById('code').value.trim(),b=document.getElementById('go'),s=document.getElementById('status');if(!f||!c)return;if(!confirm('Установить прошивку и перезагрузить панель?'))return;b.disabled=true;let x=new XMLHttpRequest();x.open('POST','/firmware/upload');x.setRequestHeader('X-DoorCam-Code',c);x.setRequestHeader('Content-Type','application/octet-stream');x.upload.onprogress=e=>{if(e.lengthComputable)document.getElementById('progress').value=e.loaded/e.total*100};x.onload=()=>{s.textContent=x.responseText;b.disabled=x.status===200};x.onerror=()=>{s.textContent='Ошибка связи. Проверьте панель перед повтором';b.disabled=false};x.send(f)}</script>");
    return httpd_resp_sendstr_chunk(req,NULL);
}
static bool service_authorized(httpd_req_t *req)
{
    return dc_password_match(req,"X-DoorCam-Code",s_code);
}
static esp_err_t firmware_upload(httpd_req_t *req)
{
    if(!service_authorized(req))return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Invalid service password");
    if(dashboard_audio_busy()||dashboard_video_active())return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Close camera and end call first");
    return dc_ota_upload(req);
}
static esp_err_t password_post(httpd_req_t *req)
{
    /* Physical access to the displayed random code also permits recovery. */
    if(!service_authorized(req)&&!config_authorized(req))return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Invalid current password or display code");
    return dc_password_change(req);
}
static esp_err_t ringtone_get(httpd_req_t *req)
{
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,
        "<!doctype html><meta charset='utf-8'><meta name='viewport' content='width=device-width'><title>DoorCam S3</title>"
        "<style>body{font:17px system-ui;max-width:540px;margin:30px auto;padding:16px;background:#142033;color:white}input,button{display:block;padding:12px;margin:8px 0;max-width:100%}a{color:#7fc8f8}</style>"
        "<a href='/firmware'>Прошивка</a> · <a href='/dashboard'>Карточки</a><h2>Мелодия звонка</h2>"
        "<label>Сервисный пароль (изначально код с дисплея)<input id='key' type='password' maxlength='63'></label>"
        "<p>WAV PCM 16 бит, моно, 16000 Гц, до 10 секунд. После загрузки выберите свою мелодию в настройках звука на панели.</p>"
        "<input id='wav' type='file' accept='.wav'><button id='upload'>Загрузить WAV</button>"
        "<h2>Смена сервисного пароля</h2><p>8–63 символа ASCII без пробелов. Код с дисплея позволяет восстановить пароль.</p>"
        "<input id='newkey' type='password' autocomplete='new-password' maxlength='63'><button id='save'>Сохранить пароль</button><p id='msg'></p>"
        "<script>const $=id=>document.getElementById(id);async function post(path,body){try{let r=await fetch(path,{method:'POST',headers:{'X-DoorCam-Code':$('key').value,'Content-Type':'application/octet-stream'},body});$('msg').textContent=await r.text();return r.ok}catch(e){$('msg').textContent=e.message;return false}}"
        "$('upload').onclick=async()=>{let f=$('wav').files[0];if(f){$('upload').disabled=true;await post('/ringtone/upload',f);$('upload').disabled=false}};"
        "$('save').onclick=async()=>{if(await post('/password',$('newkey').value)){$('key').value=$('newkey').value;$('newkey').value=''}};</script>");
}
static esp_err_t ringtone_upload(httpd_req_t *req)
{
    if(!service_authorized(req))return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Invalid service password");
    if(dashboard_audio_busy()||dashboard_video_active())return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Close camera and end call first");
    if(req->content_len<44||req->content_len>DC_RING_MAX_BYTES+8192)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"WAV too large");
    uint8_t *buf=heap_caps_malloc(req->content_len,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!buf)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"No PSRAM buffer");
    size_t got=0;
    while(got<req->content_len){int n=httpd_req_recv(req,(char*)buf+got,req->content_len-got);if(n<=0){free(buf);return ESP_FAIL;}got+=n;}
    esp_err_t e=dashboard_audio_busy()||dashboard_video_active()?ESP_ERR_INVALID_STATE:dc_ring_upload(buf,got);
    free(buf);
    if(e!=ESP_OK)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,esp_err_to_name(e));
    return httpd_resp_sendstr(req,"WAV saved. Select custom melody on the panel.");
}

void dashboard_ha_setup_code(char *out, unsigned capacity)
{
    if (!out || !capacity) return;
    snprintf(out,capacity,"%s",s_code[0]?s_code:"Not started");
}

esp_err_t dashboard_ha_web_start(void)
{
    if (s_server) return ESP_OK;
    for (unsigned i=0;i<3;i++)
        snprintf(s_code+i*4,5,"%04X",(unsigned)(esp_random() & 0xffff));
    httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();
    cfg.server_port=80;
    cfg.stack_size=6144;
    cfg.max_uri_handlers=12;
    cfg.recv_wait_timeout=15;
    esp_err_t err=httpd_start(&s_server,&cfg);
    if (err != ESP_OK) return err;
    httpd_uri_t root={.uri="/",.method=HTTP_GET,.handler=page_get};
    httpd_uri_t save={.uri="/ha/save",.method=HTTP_POST,.handler=save_post};
    err=httpd_register_uri_handler(s_server,&root);
    if (err == ESP_OK) err=httpd_register_uri_handler(s_server,&save);
    if (err == ESP_OK) {
        httpd_uri_t editor={.uri="/dashboard",.method=HTTP_GET,.handler=editor_get};
        httpd_uri_t read_config={.uri="/dashboard/config",.method=HTTP_GET,.handler=config_get};
        httpd_uri_t write_config={.uri="/dashboard/config",.method=HTTP_POST,.handler=config_post};
        httpd_uri_t entities={.uri="/dashboard/entities",.method=HTTP_GET,.handler=entities_get};
        err=httpd_register_uri_handler(s_server,&entities);
        if (err == ESP_OK) err=httpd_register_uri_handler(s_server,&editor);
        if (err == ESP_OK) err=httpd_register_uri_handler(s_server,&read_config);
        if (err == ESP_OK) err=httpd_register_uri_handler(s_server,&write_config);
    }
    if(err==ESP_OK){httpd_uri_t fw={.uri="/firmware",.method=HTTP_GET,.handler=firmware_get};httpd_uri_t upload={.uri="/firmware/upload",.method=HTTP_POST,.handler=firmware_upload};err=httpd_register_uri_handler(s_server,&fw);if(err==ESP_OK)err=httpd_register_uri_handler(s_server,&upload);}
    const httpd_uri_t extra[]={
        {.uri="/ringtone",.method=HTTP_GET,.handler=ringtone_get},
        {.uri="/ringtone/upload",.method=HTTP_POST,.handler=ringtone_upload},
        {.uri="/password",.method=HTTP_POST,.handler=password_post},
    };
    for(size_t i=0;err==ESP_OK&&i<sizeof(extra)/sizeof(extra[0]);i++)err=httpd_register_uri_handler(s_server,&extra[i]);
    if (err != ESP_OK) { httpd_stop(s_server); s_server=NULL; return err; }
    ESP_LOGI(TAG,"Local HA setup page available on port 80");
    return ESP_OK;
}
