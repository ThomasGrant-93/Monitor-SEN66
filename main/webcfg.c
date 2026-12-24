#include "webcfg.h"
#include "display.h"
#include "ha_mqtt.h"
#include "mic.h"
#include "net.h"
#include "pmu_axp2101.h"
#include "sound.h"
#include "ui.h"
#include "sen66.h"
#include "settings.h"
#include "version.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "webcfg";

static httpd_handle_t s_server;
static webcfg_sample_fn s_get_sample;
static webcfg_recal_fn s_recal_request;
static webcfg_recal_status_fn s_recal_status;
static webcfg_fan_fn s_fan;
static webcfg_fanclean_fn s_fanclean;

void webcfg_set_fan(webcfg_fan_fn fn) { s_fan = fn; }
void webcfg_set_fan_clean(webcfg_fanclean_fn fn) { s_fanclean = fn; }

void webcfg_set_co2_recal(webcfg_recal_fn request, webcfg_recal_status_fn status) {
    s_recal_request = request;
    s_recal_status = status;
}

// -------------------------------------------------------------------- page
// A single page, with no external dependencies (there is no internet in the
// portal).

static const char k_page[] =
        "<!doctype html><html lang=en><meta charset=utf-8>\n"
        "<meta name=viewport content='width=device-width,initial-scale=1'>\n"
        "<title>Monitor SEN66</title><style>\n"
        "*{box-sizing:border-box}\n"
        "body{margin:0;padding:16px;font:15px/1.55 system-ui,sans-serif;background:#0f172a;color:#e2e8f0;max-width:720px;margin-inline:auto}\n"
        "h1{font-size:21px;margin:0 0 2px}\n"
        "h2{font-size:13px;margin:24px 0 8px;color:#94a3b8;text-transform:uppercase;letter-spacing:.07em}\n"
        ".card{background:#1e293b;border-radius:14px;padding:16px;margin-bottom:12px}\n"
        "label{display:block;margin:12px 0 4px;color:#cbd5e1;font-size:14px}\n"
        "label:first-child{margin-top:0}\n"
        ".hint{color:#64748b;font-size:12.5px;margin-top:4px}\n"
        "input,select{width:100%;padding:9px 10px;border-radius:9px;border:1px solid #334155;background:#0f172a;color:#e2e8f0;font-size:15px}\n"
        "input[type=range]{padding:0;border:0;background:0;height:26px}\n"
        "input[type=checkbox]{width:auto;margin:0 8px 0 0;transform:scale(1.25)}\n"
        "button{margin-top:14px;padding:11px 18px;border:0;border-radius:9px;background:#2563eb;color:#fff;font-weight:600;font-size:15px;cursor:pointer}\n"
        "button.alt{background:#334155}\n"
        "button:hover{filter:brightness(1.12)}\n"
        ".grid{display:grid;grid-template-columns:1fr 1fr;gap:12px}\n"
        "@media(max-width:540px){.grid{grid-template-columns:1fr}}\n"
        "table{width:100%;border-collapse:collapse}\n"
        "td{padding:6px 0;border-bottom:1px solid #334155}\n"
        "td:last-child{text-align:right;font-variant-numeric:tabular-nums;font-weight:600}\n"
        "tr:last-child td{border-bottom:0}\n"
        ".ok{color:#22c55e}.warn{color:#facc15}\n"
        "#msg{margin-top:10px;color:#facc15}\n"
        ".pg{display:flex;align-items:center;margin:6px 0;color:#e2e8f0;font-size:14.5px}\n"
        ".val{float:right;color:#94a3b8;font-variant-numeric:tabular-nums}\n"
        ".row{display:flex;gap:10px;flex-wrap:wrap}\n"
        ".row button{margin-top:0}\n"
        "</style>\n"
        "<h1>Monitor SEN66</h1><div id=sub class=hint></div>\n"
        "\n"
        "<h2>Current readings</h2><div class=card><table id=st></table></div>\n"
        "\n"
        "<h2>Network</h2><div class=card><form id=f>\n"
        "<div class=grid>\n"
        "<div><label>Wi-Fi network</label><input name=wifi_ssid autocomplete=off></div>\n"
        "<div><label>Wi-Fi password</label><input name=wifi_pass type=password placeholder='(unchanged)' autocomplete=new-password></div>\n"
        "</div>\n"
        "<div class=grid>\n"
        "<div><label>Time zone</label><select name=tz>\n"
        "<option value='CET-1CEST,M3.5.0,M10.5.0/3'>Mainland Spain and the Balearic Islands</option>\n"
        "<option value='WET0WEST,M3.5.0/1,M10.5.0'>Canary Islands</option>\n"
        "<option value='CET-1CEST,M3.5.0,M10.5.0/3'>Central Europe</option>\n"
        "<option value='MSK-3'>Moscow (Europe/Moscow, UTC+03:00)</option>\n"
        "<option value='GMT0BST,M3.5.0/1,M10.5.0'>United Kingdom</option>\n"
        "<option value='EST5EDT,M3.2.0,M11.1.0'>New York</option>\n"
        "<option value='UTC0'>UTC</option>\n"
        "</select></div>\n"
        "<div><label>Time server</label><input name=ntp></div>\n"
        "</div>\n"
        "<div class=hint>If your time zone is not listed, you can enter any POSIX TZ string.</div>\n"
        "\n"
        "<h2 style='margin-top:22px'>Home Assistant and HomeKit</h2>\n"
        "<label>MQTT broker</label><input name=mqtt_uri placeholder='mqtt://192.168.1.10:1883'>\n"
        "<div class=hint>Leave this blank if you do not use home automation. The device works independently.</div>\n"
        "<div class=grid>\n"
        "<div><label>Username</label><input name=mqtt_user autocomplete=off></div>\n"
        "<div><label>Password</label><input name=mqtt_pass type=password placeholder='(unchanged)' autocomplete=new-password></div>\n"
        "</div>\n"
        "<div class=grid>\n"
        "<div><label>Device name</label><input name=device_name></div>\n"
        "<div><label>Discovery prefix</label><input name=mqtt_prefix placeholder=homeassistant></div>\n"
        "</div>\n"
        "<div class=hint>This prefix enables automatic discovery in Home Assistant. Leave it <b>blank</b> when using Homebridge.</div>\n"
        "\n"
        "<h2 style='margin-top:22px'>Display</h2>\n"
        "<label>Application language</label><select name=lang>\n"
        "<option value=es>Spanish</option><option value=en>English</option><option value=de>German</option>\n"
        "</select>\n"
        "<label>Brightness <span class=val id=bv></span></label>\n"
        "<input name=brightness type=range min=1 max=255 oninput=vivo(this)>\n"
        "<label>Dimmed brightness <span class=val id=nv></span>% of the above</label>\n"
        "<input name=dim_brightness_percent type=range min=1 max=100 oninput=vivo(this)>\n"
        "<div class=grid>\n"
        "<div><label>AMOLED pixel shift</label><select name=oled_care_enabled>\n"
        "<option value=1>Enabled (recommended)</option><option value=0>Disabled</option>\n"
        "</select></div>\n"
        "<div><label>Shift the image every</label><select name=pixel_shift_interval_s>\n"
        "<option value=60>1 minute</option><option value=300>5 minutes</option>\n"
        "<option value=600>10 minutes</option><option value=1800>30 minutes</option>\n"
        "</select></div>\n"
        "</div>\n"
        "<div class=hint>Changes take effect within a second; press Save and reboot to store them. AMOLED care nudges the whole image by up to 2 px on a schedule so the wear is spread over more pixels, and dims the panel when it is left idle. It is a mitigation, not a guarantee against burn-in.</div>\n"
        "<div class=grid>\n"
        "<div><label>Dim screen after (sleeps 30 s later)</label><select name=screen_timeout_s>\n"
        "<option value=0>Never</option><option value=30>30 seconds</option>\n"
        "<option value=45>45 seconds</option><option value=60>1 minute</option>\n"
        "<option value=300>5 minutes</option><option value=900>15 minutes</option>\n"
        "</select></div>\n"
        "<div><label>Chart time range</label><select name=chart_span_min>\n"
        "<option value=30>30 minutes</option><option value=60>1 hour</option>\n"
        "<option value=180>3 hours</option><option value=360>6 hours</option>\n"
        "<option value=720>12 hours</option><option value=1440>24 hours</option>\n"
        "</select></div>\n"
        "</div>\n"
        "<label>Visible pages</label>\n"
        "<div class=pg><input type=checkbox id=pg0><span>Overview</span></div>\n"
        "<div class=pg><input type=checkbox id=pg1><span>CO2</span></div>\n"
        "<div class=pg><input type=checkbox id=pg2><span>Particles</span></div>\n"
        "<div class=pg><input type=checkbox id=pg3><span>Gases (VOC and NOx)</span></div>\n"
        "<div class=pg><input type=checkbox id=pg4><span>Climate</span></div>\n"
        "<div class=pg><input type=checkbox id=pg5><span>Noise</span></div>\n"
        "\n"
        "<h2 style='margin-top:22px'>Sensor</h2>\n"
        "<div class=grid>\n"
        "<div><label>Temperature correction</label><input name=temp_offset type=number step=0.1></div>\n"
        "<div><label>Altitude (m)</label><input name=altitude_m type=number min=0 max=3000></div>\n"
        "</div>\n"
        "<div class=hint>The correction is ADDED to the reading. Use a negative value if the sensor reads too high. Before adjusting it, compare the reading with a thermometer, not another air quality monitor.</div>\n"
        "<label>CO2 automatic self-calibration</label><select name=co2_asc>\n"
        "<option value=1>Enabled (recommended)</option><option value=0>Disabled</option>\n"
        "</select>\n"
        "<div class=hint>This assumes the device is exposed to fresh air from time to time. Disable it in rooms that are never ventilated.</div>\n"
        "<label>Noise calibration (dB)</label><input name=noise_offset_db type=number min=0 max=200>\n"
        "<div class=hint>This value is added to the microphone reading. Calibrate it using a sound level meter placed nearby while there is some ambient noise, not in silence.</div>\n"
        "\n"
        "<h2 style='margin-top:22px'>Audible alarm</h2>\n"
        "<label>Alert when CO2 rises</label><select name=alarm_enabled>\n"
        "<option value=1>Yes</option><option value=0>No</option>\n"
        "</select>\n"
        "<div class=grid>\n"
        "<div><label>Alert above (ppm)</label><input name=alarm_co2_ppm type=number min=400 max=5000></div>\n"
        "<div><label>Clear alert below (ppm)</label><input name=alarm_clear_ppm type=number min=400 max=5000></div>\n"
        "</div>\n"
        "<label>Volume <span class=val id=av></span></label>\n"
        "<input name=alarm_volume type=range min=0 max=100 oninput=vivo(this)>\n"
        "<div class=hint>The clear threshold must be LOWER than the alert threshold. This gap prevents repeated beeping when CO2 is near the limit. If the values are reversed, they are corrected automatically.</div>\n"
        "\n"
        "<button type=submit>Save and reboot</button></form><div id=msg></div></div>\n"
        "\n"
        "<h2>Maintenance</h2><div class=card>\n"
        "<div class=row>\n"
        "<button class=alt onclick=\"post('/api/fanclean')\">Clean fan</button>\n"
        "<button class=alt onclick=\"post('/api/beep')\">Test sound</button>\n"
        "<button class=alt onclick=\"post('/api/reboot')\">Reboot</button>\n"
        "</div>\n"
        "<div class=hint>Fan cleaning runs at full speed for 10 seconds to remove dust from the measurement channel. Readings are unavailable for about 12 seconds. Can be started once per week.</div>\n"
        "<label style='margin-top:16px'>CO2 recalibration using a reference</label>\n"
        "<div class=grid><div><input id=frc type=number value=420 min=400 max=2000></div>\n"
        "<div><button class=alt style='margin-top:0;width:100%' onclick=recal()>Recalibrate</button></div></div>\n"
        "<div class=hint style='color:#facc15'>Only use a reliable reference value: take the device outdoors, away from people, let it measure for 5 minutes, then use 420 ppm. An arbitrary value will make the readings inaccurate rather than correcting them. The calibration is stored in the sensor.</div>\n"
        "<div id=frcmsg class=hint></div>\n"
        "<label style='margin-top:16px'>Update firmware (.bin)</label>\n"
        "<input type=file id=fw accept='.bin'>\n"
        "<button class=alt onclick=ota()>Upload and install</button>\n"
        "<div id=otamsg class=hint></div></div>\n"
        "\n"
        "<h2>Backup and restore</h2><div class=card>\n"
        "<div class=hint>Save your settings to a file so you can restore them if the device memory is erased.</div>\n"
        "<div class=row style='margin-top:12px'>\n"
        "<button type=button class=alt onclick=\"location='/api/backup'\">Download</button>\n"
        "<button type=button class=alt onclick=\"location='/api/backup?secrets=1'\">Download with passwords</button>\n"
        "</div>\n"
        "<div class=hint style='color:#facc15'>The backup file containing passwords includes your Wi-Fi password in plain text. Store it as securely as you would a password.</div>\n"
        "<label>Restore from file</label><input type=file id=bk accept=.json>\n"
        "<button type=button onclick=restore()>Restore</button>\n"
        "<div id=bkmsg class=hint></div></div>\n"
        "\n"
        "<script>\n"
        "const M={co2:['CO2','ppm'],pm25:['PM2.5','ug/m3'],pm10:['PM10','ug/m3'],\n"
        "pm1:['PM1.0','ug/m3'],pm4:['PM4.0','ug/m3'],temperature:['Temperature','C'],\n"
        "humidity:['Humidity','%'],voc:['VOC',''],nox:['NOx',''],noise:['Noise','dB']};\n"
        "const NIV={GOOD:'Good',FAIR:'Fair',MODERATE:'Moderate',POOR:'Poor','VERY POOR':'Very poor'};\n"
        "function vivo(e){\n"
        " const s={brightness:'bv',dim_brightness_percent:'nv',alarm_volume:'av'}[e.name];\n"
        " if(s)document.getElementById(s).textContent=e.value;\n"
        " if(e.name=='brightness')fetch('/api/brightness?v='+e.value,{method:'POST'});\n"
        "}\n"
        "async function refresh(){const s=await(await fetch('/api/state')).json();\n"
        " document.getElementById('sub').textContent=s.name+' - v'+s.version+' - '+s.id+' - '+s.ip;\n"
        " let h='';for(const k in M){const v=s[k];\n"
        "  h+='<tr><td>'+M[k][0]+'</td><td>'+(v==null?'--':v+' '+M[k][1])+'</td></tr>'}\n"
        " h+='<tr><td>Air quality</td><td>'+(NIV[s.level]||s.level||'--')+'</td></tr>';\n"
        " h+='<tr><td>Sensor</td><td class='+(s.sensor=='OK'?'ok':'warn')+'>'+s.sensor+'</td></tr>';\n"
        " h+='<tr><td>Home Assistant</td><td class='+(s.mqtt?'ok':'warn')+'>'+(s.mqtt?'Connected':'Disconnected')+'</td></tr>';\n"
        " if(s.bat_pct!=null)h+='<tr><td>Battery</td><td>'+s.bat_pct+' % '+(s.charging?'(charging)':(s.usb?'(USB powered)':'(on battery)'))+'</td></tr>';\n"
        " document.getElementById('st').innerHTML=h;\n"
        " if(s.co2_recal)document.getElementById('frcmsg').textContent=s.co2_recal}\n"
        "async function load(){const c=await(await fetch('/api/settings')).json();\n"
        " for(const [k,v] of Object.entries(c)){\n"
        "  if(k=='pages_mask'){for(let i=0;i<6;i++)document.getElementById('pg'+i).checked=!!(v>>i&1);continue}\n"
        "  const e=document.forms.f[k];if(!e)continue;\n"
        "  e.value=v;\n"
        "  if(e.type=='select-one'&&e.selectedIndex<0){\n"
        "   const o=document.createElement('option');o.value=v;o.textContent=v+' (current)';\n"
        "   e.appendChild(o);e.value=v}\n"
        "  if(e.type=='range'){const s={brightness:'bv',dim_brightness_percent:'nv',alarm_volume:'av'}[k];\n"
        "   if(s)document.getElementById(s).textContent=e.value}}}\n"
        "document.getElementById('f').onsubmit=async ev=>{ev.preventDefault();\n"
        " const d=Object.fromEntries(new FormData(ev.target));\n"
        " let m=0;for(let i=0;i<6;i++)if(document.getElementById('pg'+i).checked)m|=1<<i;\n"
        " d.pages_mask=m||1;\n"
        " const r=await fetch('/api/settings',{method:'POST',body:JSON.stringify(d)});\n"
        " document.getElementById('msg').textContent=r.ok?'Saved. Rebooting...':'Failed to save settings'};\n"
        "async function post(u){const r=await fetch(u,{method:'POST'});\n"
        " document.getElementById('msg').textContent=(r.ok?'':'Error: ')+await r.text()}\n"
        "async function recal(){const p=document.getElementById('frc').value;\n"
        " const m=document.getElementById('frcmsg');\n"
        " if(!confirm('Recalibrate CO2 to '+p+' ppm? This value will be stored in the sensor.'))return;\n"
        " m.textContent='Requesting...';\n"
        " const r=await fetch('/api/co2recal?ppm='+p,{method:'POST'});\n"
        " m.textContent=await r.text()}\n"
        "async function ota(){const f=document.getElementById('fw').files[0];if(!f)return;\n"
        " const m=document.getElementById('otamsg');m.textContent='Uploading '+f.size+' bytes...';\n"
        " const r=await fetch('/api/ota',{method:'POST',body:f});\n"
        " m.textContent=r.ok?'Installed. Rebooting...':'Error: '+await r.text()}\n"
        "async function restore(){const f=document.getElementById('bk').files[0];\n"
        " const m=document.getElementById('bkmsg');if(!f){m.textContent='Select a file';return}\n"
        " let d;try{d=JSON.parse(await f.text())}catch(e){m.textContent='Invalid JSON file';return}\n"
        " const r=await fetch('/api/settings',{method:'POST',body:JSON.stringify(d)});\n"
        " m.textContent=r.ok?'Restored. Rebooting...':'Failed to restore settings'}\n"
        "load();refresh();setInterval(refresh,5000);\n"
        "</script></html>\n";

static esp_err_t h_root(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, k_page, HTTPD_RESP_USE_STRLEN);
}

// -------------------------------------------------------------------- estado
static esp_err_t h_state(httpd_req_t *req) {
    air_sample_t s;
    air_sample_clear(&s);
    if (s_get_sample) s_get_sample(&s);

    uint32_t status = 0;
    char sensor[96];
    if (!sen66_present()) {
        snprintf(sensor, sizeof(sensor), "not detected");
    } else if (sen66_read_status(&status) == ESP_OK) {
        sen66_status_text(status, sensor, sizeof(sensor));
    } else {
        snprintf(sensor, sizeof(sensor), "no response");
    }

    // Sized for every metric plus the AMOLED care block: snprintf truncates
    // rather than overflowing, but a truncated body would not be valid JSON.
    char json[1152];

    int n = snprintf(json, sizeof(json),
                     "{\"name\":\"%s\",\"version\":\"%s\",\"id\":\"%s\",\"ip\":\"%s\","
                     "\"rssi\":%d,\"mqtt\":%s,\"sensor\":\"%s\",\"age_s\":%u,",
                     settings_get()->device_name, APP_VERSION, net_device_id(),
                     net_ip()[0] ? net_ip() : "no IP", net_rssi(),
                     ha_mqtt_connected() ? "true" : "false", sensor, (unsigned) s.age_s);

    uint32_t idle_s = 0;
    bool dimmed = false, idle_shown = false, asleep = false;
    ui_idle_debug(&idle_s, &dimmed, &idle_shown, &asleep);
    n += snprintf(json + n, sizeof(json) - n,
                  "\"idle_s\":%u,\"dimmed\":%s,\"idle_view\":%s,\"asleep\":%s,",
                  (unsigned) idle_s, dimmed ? "true" : "false",
                  idle_shown ? "true" : "false",
                  asleep ? "true" : "false");

    // AMOLED care. These are exposure ESTIMATES derived from the time spent in
    // each power state and the number of pixel shifts; they are not a
    // measurement of luminance, panel current or pixel degradation.
    {
        oled_care_stats_t care;
        ui_care_debug(&care);
        n += snprintf(json + n, sizeof(json) - n,
                      "\"care\":{\"shift_x\":%d,\"shift_y\":%d,\"shifts\":%u,"
                      "\"sleeps\":%u,\"wakes\":%u,\"brightness\":%u,"
                      "\"active_s\":%u,\"dimmed_s\":%u,\"sleep_s\":%u},",
                      (int) care.offset.x, (int) care.offset.y,
                      (unsigned) care.shifts,
                      (unsigned) care.sleep_transitions,
                      (unsigned) care.wake_transitions,
                      (unsigned) care.brightness,
                      (unsigned) care.active_s,
                      (unsigned) care.dimmed_s,
                      (unsigned) care.sleep_s);
    }

    // Battery: it is the only thing that can be queried with the USB
    // unplugged, so it is the tool for measuring the real consumption on
    // discharge.
    pmu_status_t b;
    if (pmu_available() && pmu_read(&b) == ESP_OK && b.present) {
        n += snprintf(json + n, sizeof(json) - n,
                      "\"bat_pct\":%d,\"bat_mv\":%u,\"charging\":%s,\"usb\":%s,",
                      b.percent, b.millivolts,
                      b.charging ? "true" : "false", b.vbus ? "true" : "false");
    }

    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        const char *key = air_metric_key((air_metric_t) m);
        if (isnan(s.v[m])) {
            n += snprintf(json + n, sizeof(json) - n, "\"%s\":null,", key);
        } else {
            n += snprintf(json + n, sizeof(json) - n, "\"%s\":%.*f,", key,
                          air_metric_decimals((air_metric_t) m), s.v[m]);
        }
    }
    n += snprintf(json + n, sizeof(json) - n, "\"level\":\"%s\"",
                  s.valid ? air_level_text(air_overall(&s)) : "");

    {
        const float lvl = mic_level_dbfs(), pk = mic_peak_dbfs();
        n += snprintf(json + n, sizeof(json) - n, ",\"mic\":\"%s\"", mic_status());
        if (!isnan(lvl)) {
            n += snprintf(json + n, sizeof(json) - n,
                          ",\"noise_dbfs\":%.1f,\"noise_peak_dbfs\":%.1f", lvl, pk);
        }
    }

    if (s_recal_status) {
        char recal[96];
        s_recal_status(recal, sizeof(recal));
        if (recal[0]) {
            n += snprintf(json + n, sizeof(json) - n, ",\"co2_recal\":\"%s\"", recal);
        }
    }
    n += snprintf(json + n, sizeof(json) - n, "}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, n);
}

// ----------------------------------------------------------------- settings
static esp_err_t h_settings_get(httpd_req_t *req) {
    const settings_t *c = settings_get();
    char json[900];
    // Passwords are never returned; the form leaves them blank and they are
    // only changed if something is typed in.
    int n = snprintf(json, sizeof(json),
                     "{\"wifi_ssid\":\"%s\",\"mqtt_uri\":\"%s\",\"mqtt_user\":\"%s\","
                     "\"mqtt_prefix\":\"%s\",\"device_name\":\"%s\",\"lang\":\"%s\","
                     "\"tz\":\"%s\",\"ntp\":\"%s\","
                     "\"brightness\":%u,\"dim_brightness_percent\":%u,\"screen_timeout_s\":%u,"
                     "\"page_dwell_s\":%u,\"chart_span_min\":%u,\"pages_mask\":%u,"
                     "\"temp_offset\":%.1f,\"altitude_m\":%u,\"co2_asc\":%d,"
                     "\"alarm_enabled\":%d,\"alarm_co2_ppm\":%u,\"alarm_clear_ppm\":%u,"
                     "\"alarm_volume\":%u,\"noise_offset_db\":%d,"
                     "\"oled_care_enabled\":%d,\"pixel_shift_interval_s\":%u}",
                     c->wifi_ssid, c->mqtt_uri, c->mqtt_user, c->mqtt_prefix, c->device_name, c->lang,
                     c->tz, c->ntp, c->brightness, c->dim_brightness_percent, c->screen_timeout_s,
                     c->page_dwell_s, c->chart_span_min, c->pages_mask,
                     c->temp_offset_dc / 10.0f, c->altitude_m, c->co2_asc ? 1 : 0,
                     c->alarm_enabled ? 1 : 0, c->alarm_co2_ppm, c->alarm_clear_ppm,
                     c->alarm_volume, c->noise_offset_db,
                     c->oled_care_enabled ? 1 : 0, c->pixel_shift_interval_s);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, n);
}

static void copy_str(const cJSON *root, const char *key, char *dst, size_t len,
                     bool skip_if_empty) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(it) || !it->valuestring) return;
    if (skip_if_empty && it->valuestring[0] == '\0') return;
    strlcpy(dst, it->valuestring, len);
}

// The <input> fields arrive as strings even when they are numeric, so both
// forms are accepted.
static bool get_num(const cJSON *root, const char *key, double *out) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(it)) {
        *out = it->valuedouble;
        return true;
    }
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        *out = atof(it->valuestring);
        return true;
    }
    return false;
}

static void reboot_task(void *arg) {
    (void) arg;
    vTaskDelay(pdMS_TO_TICKS(700)); // let the HTTP response get out
    esp_restart();
}

static esp_err_t h_settings_post(httpd_req_t *req) {
    if (req->content_len == 0 || req->content_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "cuerpo invalido");
        return ESP_FAIL;
    }
    char *body = malloc(req->content_len + 1);
    if (!body) return ESP_FAIL;

    int got = 0;
    while (got < (int) req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            free(body);
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }

    settings_t cfg;
    if (settings_snapshot(&cfg) != ESP_OK) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not read the settings");
        return ESP_FAIL;
    }

    copy_str(root, "wifi_ssid", cfg.wifi_ssid, sizeof(cfg.wifi_ssid), false);
    copy_str(root, "wifi_pass", cfg.wifi_pass, sizeof(cfg.wifi_pass), true);
    copy_str(root, "mqtt_uri", cfg.mqtt_uri, sizeof(cfg.mqtt_uri), false);
    copy_str(root, "mqtt_user", cfg.mqtt_user, sizeof(cfg.mqtt_user), false);
    copy_str(root, "mqtt_pass", cfg.mqtt_pass, sizeof(cfg.mqtt_pass), true);
    copy_str(root, "mqtt_prefix", cfg.mqtt_prefix, sizeof(cfg.mqtt_prefix), true);
    copy_str(root, "device_name", cfg.device_name, sizeof(cfg.device_name), true);
    copy_str(root, "lang", cfg.lang, sizeof(cfg.lang), true);
    copy_str(root, "tz", cfg.tz, sizeof(cfg.tz), true);
    copy_str(root, "ntp", cfg.ntp, sizeof(cfg.ntp), true);

    if (!settings_timezone_valid(cfg.tz)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid time zone");
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    double d;
    if (get_num(root, "brightness", &d)) cfg.brightness = (uint8_t) (d < 1 ? 1 : (d > 255 ? 255 : d));
    if (get_num(root, "dim_brightness_percent", &d)) {
        cfg.dim_brightness_percent = (uint8_t) (d < OLED_CARE_DIM_PERCENT_MIN
                                                    ? OLED_CARE_DIM_PERCENT_MIN
                                                    : (d > OLED_CARE_DIM_PERCENT_MAX
                                                           ? OLED_CARE_DIM_PERCENT_MAX
                                                           : d));
    }
    if (get_num(root, "oled_care_enabled", &d)) cfg.oled_care_enabled = (d != 0);
    if (get_num(root, "pixel_shift_interval_s", &d)) {
        cfg.pixel_shift_interval_s = (uint16_t) (d < OLED_CARE_SHIFT_INTERVAL_MIN_S
                                                     ? OLED_CARE_SHIFT_INTERVAL_MIN_S
                                                     : (d > OLED_CARE_SHIFT_INTERVAL_MAX_S
                                                            ? OLED_CARE_SHIFT_INTERVAL_MAX_S
                                                            : d));
    }
    if (get_num(root, "screen_timeout_s", &d)) cfg.screen_timeout_s = (uint16_t) (d < 0 ? 0 : (d > 65535 ? 65535 : d));
    if (get_num(root, "page_dwell_s", &d)) cfg.page_dwell_s = (uint16_t) (d < 0 ? 0 : d);
    if (get_num(root, "chart_span_min", &d)) cfg.chart_span_min = (uint16_t) (d < 5 ? 5 : (d > 1440 ? 1440 : d));
    if (get_num(root, "pages_mask", &d)) cfg.pages_mask = (uint8_t) (d < 1 ? 1 : (d > 63 ? 63 : d));
    if (get_num(root, "temp_offset", &d)) cfg.temp_offset_dc = (int16_t) lrint(d * 10.0);
    if (get_num(root, "altitude_m", &d)) cfg.altitude_m = (uint16_t) (d < 0 ? 0 : (d > 3000 ? 3000 : d));
    if (get_num(root, "co2_asc", &d)) cfg.co2_asc = (d != 0);
    if (get_num(root, "alarm_enabled", &d)) cfg.alarm_enabled = (d != 0);
    if (get_num(root, "alarm_co2_ppm", &d)) cfg.alarm_co2_ppm = (uint16_t) (d < 400 ? 400 : (d > 5000 ? 5000 : d));
    if (get_num(root, "alarm_clear_ppm", &d)) cfg.alarm_clear_ppm = (uint16_t) (d < 400 ? 400 : (d > 5000 ? 5000 : d));
    if (get_num(root, "alarm_volume", &d)) cfg.alarm_volume = (uint8_t) (d < 0 ? 0 : (d > 100 ? 100 : d));
    if (get_num(root, "noise_offset_db", &d)) cfg.noise_offset_db = (int16_t) (d < 0 ? 0 : (d > 200 ? 200 : d));
    cJSON_Delete(root);

    // Hysteresis only exists if the clear threshold stays BELOW the alarm one.
    // When they are equal or inverted the alarm would trigger and cancel on
    // the same sample: better to fix it here than to leave the device beeping.
    if (cfg.alarm_clear_ppm >= cfg.alarm_co2_ppm) {
        cfg.alarm_clear_ppm = (cfg.alarm_co2_ppm > 500) ? cfg.alarm_co2_ppm - 200 : 400;
        ESP_LOGW(TAG, "clear threshold above the alarm one: lowered to %u ppm",
                 cfg.alarm_clear_ppm);
    }

    // Through the UI, not through display_set_brightness(): that path leaves
    // panel sleep behind the power manager's back, which would leave the panel
    // lit forever with the UI still believing it is asleep. It is a *request*:
    // this runs on the HTTP server task and LVGL is not thread-safe, so the UI
    // task applies it on its next tick.
    ui_request_brightness(cfg.brightness);

    // AMOLED care goes the same way, so it is in effect before the reboot
    // instead of only after it.
    ui_request_care_config(cfg.oled_care_enabled, cfg.pixel_shift_interval_s,
                           cfg.dim_brightness_percent);
    sound_set_volume(cfg.alarm_volume); // so the test button uses the new one

    if (settings_set(&cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not apply the settings");
        return ESP_FAIL;
    }

    esp_err_t err = settings_save();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not save");
        return ESP_FAIL;
    }

    if (settings_apply_timezone(cfg.tz) != ESP_OK) {
        ESP_LOGW(TAG, "Timezone update will take effect after reboot");
    }

    httpd_resp_sendstr(req, "ok");
    // Rebooting is the honest way to apply network, MQTT, pages and sensor
    // settings all at once, with no half-applied state.
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

// ------------------------------------------------------------- maintenance
// Settings backup. By default WITHOUT passwords: this panel has no password,
// and anyone on the network could download the WiFi one. With ?secrets=1 they
// are included, which is the only way to restore in one go after a full wipe,
// but that is the user asking for it knowingly.
static esp_err_t h_backup(httpd_req_t *req) {
    bool con_secretos = false;
    char q[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(q, "secrets", v, sizeof(v)) == ESP_OK && v[0] == '1') {
            con_secretos = true;
        }
    }

    const settings_t *c = settings_get();
    // Every field at its maximum, with the passwords: the old 900 was already
    // within a byte of the limit and would have started truncating (invalid
    // JSON) rather than failing loudly.
    char json[1200];
    int n = snprintf(json, sizeof(json),
                     "{\"wifi_ssid\":\"%s\",\"mqtt_uri\":\"%s\",\"mqtt_user\":\"%s\","
                     "\"mqtt_prefix\":\"%s\",\"device_name\":\"%s\",\"lang\":\"%s\","
                     "\"tz\":\"%s\",\"ntp\":\"%s\",\"brightness\":%u,"
                     "\"screen_timeout_s\":%u,\"chart_span_min\":%u,"
                     "\"pages_mask\":%u,\"temp_offset\":%.1f,\"altitude_m\":%u,"
                     "\"co2_asc\":%d,\"alarm_enabled\":%d,\"alarm_co2_ppm\":%u,"
                     "\"alarm_clear_ppm\":%u,\"alarm_volume\":%u,"
                     "\"dim_brightness_percent\":%u,\"oled_care_enabled\":%d,"
                     "\"pixel_shift_interval_s\":%u",
                     c->wifi_ssid, c->mqtt_uri, c->mqtt_user, c->mqtt_prefix, c->device_name,
                     c->lang, c->tz, c->ntp, c->brightness,
                     c->screen_timeout_s, c->chart_span_min, c->pages_mask,
                     c->temp_offset_dc / 10.0, c->altitude_m, c->co2_asc,
                     c->alarm_enabled, c->alarm_co2_ppm, c->alarm_clear_ppm, c->alarm_volume,
                     c->dim_brightness_percent, c->oled_care_enabled ? 1 : 0,
                     c->pixel_shift_interval_s);

    if (con_secretos) {
        n += snprintf(json + n, sizeof(json) - n,
                      ",\"wifi_pass\":\"%s\",\"mqtt_pass\":\"%s\"",
                      c->wifi_pass, c->mqtt_pass);
    }
    n += snprintf(json + n, sizeof(json) - n, "}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"monitor-sen66.json\"");
    httpd_resp_send(req, json, n);
    return ESP_OK;
}

// Speaker test: without this there is no way to know whether the audio works
// without waiting for the CO2 to cross the threshold.
static esp_err_t h_beep(httpd_req_t *req) {
    if (!sound_available()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no audio");
        return ESP_FAIL;
    }
    sound_play(SOUND_TEST);
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_fanclean(httpd_req_t *req) {
    // The command used to be sent straight to the sensor WHILE MEASURING,
    // where the datasheet says it does not run: the button did nothing. Now it
    // is queued and sensor_task stops, cleans and restarts.
    if (!s_fanclean || !s_fanclean()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "not possible now: the sensor is not ready or a cleaning or recalibration is already in progress");
        return ESP_FAIL;
    }
    return httpd_resp_sendstr(req, "cleaning (about 12 s without readings)");
}

// Forced CO2 recalibration. Here it is only validated and queued: the command
// requires measurement to be stopped, and stopping it from this thread would
// clash with the read the sensor task performs every second.
static esp_err_t h_co2recal(httpd_req_t *req) {
    char q[48], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "ppm", v, sizeof(v)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ppm");
        return ESP_FAIL;
    }
    const int ppm = atoi(v);
    if (ppm < 400 || ppm > 2000) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "the reference must be between 400 and 2000 ppm");
        return ESP_FAIL;
    }
    if (!s_recal_request || !s_recal_request((uint16_t) ppm)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "not possible now: the sensor is not measuring or one is already in progress");
        return ESP_FAIL;
    }
    return httpd_resp_sendstr(req, "recalibrating, takes a few seconds...");
}

// Diagnostics: stop or start the sensor measurement. While stopped the fan
// stops, which is what makes it possible to measure how much noise it adds.
// Nothing is measured meanwhile.
static esp_err_t h_fan(httpd_req_t *req) {
    char q[32], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "on", v, sizeof(v)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing on=0|1");
        return ESP_FAIL;
    }
    if (!s_fan || !s_fan(v[0] == '1')) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the sensor is not available");
        return ESP_FAIL;
    }
    return httpd_resp_sendstr(req, v[0] == '1' ? "measuring" : "stopped (nothing is measured)");
}

// Live brightness while the slider is dragged. It does NOT save: what is saved
// stays as it is in NVS until Save is pressed. Without this the slider is
// blind and a reboot is needed to see the result.
static esp_err_t h_brightness(httpd_req_t *req) {
    char q[24], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "v", v, sizeof(v)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing v");
        return ESP_FAIL;
    }
    int b = atoi(v);
    if (b < 1) b = 1;
    if (b > 255) b = 255;
    // As above: the UI owns the panel state, so it also owns the brightness.
    // Requested, not applied: this handler is on the server task.
    ui_request_brightness((uint8_t) b);
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t h_reboot(httpd_req_t *req) {
    httpd_resp_sendstr(req, "ok");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

// --------------------------------------------------------------------- OTA
static esp_err_t h_ota(httpd_req_t *req) {
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA a '%s', %d bytes", part->label, req->content_len);

    esp_ota_handle_t ota;
    if (esp_ota_begin(part, req->content_len, &ota) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_begin");
        return ESP_FAIL;
    }

    char buf[1024];
    int remaining = req->content_len;
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf, remaining < (int) sizeof(buf) ? remaining : (int) sizeof(buf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload cut short");
            return ESP_FAIL;
        }
        if (esp_ota_write(ota, buf, r) != ESP_OK) {
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_write");
            return ESP_FAIL;
        }
        remaining -= r;
    }

    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "invalid image");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "ok");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

// --------------------------------------------------------------------- init
esp_err_t webcfg_start(webcfg_sample_fn get_sample) {
    s_get_sample = get_sample;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192; // the OTA and cJSON need headroom
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &cfg), TAG, "httpd");

    static const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_root},
        {.uri = "/api/state", .method = HTTP_GET, .handler = h_state},
        {.uri = "/api/settings", .method = HTTP_GET, .handler = h_settings_get},
        {.uri = "/api/settings", .method = HTTP_POST, .handler = h_settings_post},
        {.uri = "/api/fanclean", .method = HTTP_POST, .handler = h_fanclean},
        {.uri = "/api/beep", .method = HTTP_POST, .handler = h_beep},
        {.uri = "/api/co2recal", .method = HTTP_POST, .handler = h_co2recal},
        {.uri = "/api/fan", .method = HTTP_POST, .handler = h_fan},
        {.uri = "/api/brightness", .method = HTTP_POST, .handler = h_brightness},
        {.uri = "/api/backup", .method = HTTP_GET, .handler = h_backup},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = h_reboot},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = h_ota},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &routes[i]),
                            TAG, "route %s", routes[i].uri);
    }
    // No IP yet: we start before DHCP answers. Naming a specific address here
    // would be lying (it used to: it announced 192.168.4.1 even when connected
    // to the home network). The real IP is announced by net.c as soon as
    // GOT_IP arrives; in the portal it is always 192.168.4.1.
    ESP_LOGI(TAG, "web server listening on port %d", cfg.server_port);
    return ESP_OK;
}
