#include "webcfg.h"
#include "boot_policy.h"
#include "cfg_compat.h"
#include "diag.h"
#include "display.h"
#include "fw_auth.h"
#include "fw_boot.h"
#include "fw_diag.h"
#include "fw_meta.h"
#include "fw_ota.h"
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
#include <stdarg.h>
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

/* --------------------------------------------------------------- security */
//
// The panel is passwordless unless the user sets a password (Firmware card).
// This is deliberate, documented in the README, and this is the whole of it:
//
//   * With no token stored, authorized() always says yes and nothing changes
//     for anyone who was using the panel before.
//   * With one stored, every state-changing request has to carry it in the
//     X-OTA-Token header. It is NOT read from a query parameter on purpose:
//     a credential in a URL ends up in access logs and in browser history.
//   * Reading stays open. A password is for "who may change this device", not
//     for hiding the readings of a home sensor.
//
// What it is not: a signature, an identity, or protection against somebody who
// has the device in their hands (the token sits in plain NVS).

// When no token is stored this always allows the request: that is the panel's
// documented default. Only when one IS stored does anything change.
static bool authorized(httpd_req_t *req) {
    if (!fw_auth_required()) {
        return true;
    }

    char token[FW_AUTH_TOKEN_MAX + 1];
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Token", token, sizeof(token)) !=
        ESP_OK) {
        return false;
    }

    return fw_auth_verify(token);
}

// Every state-changing handler starts here. Refusing means the settings cannot
// be changed and, more to the point, that a request cannot clear the token and
// walk back through the door it was closing.
static bool allow_write(httpd_req_t *req) {
    if (authorized(req)) {
        return true;
    }

    ESP_LOGW(TAG, "Refused %s: the panel password is required", req->uri);
    // Returning an error closes the socket, so a request that was not read is
    // never mistaken for the next one.
    httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "panel password required");
    return false;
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
        "<div class=pg><input type=checkbox id=pg1><span>Particles</span></div>\n"
        "<div class=pg><input type=checkbox id=pg2><span>Gases (CO2, VOC and NOx)</span></div>\n"
        "<div class=pg><input type=checkbox id=pg3><span>Environment</span></div>\n"
        "<div class=pg><input type=checkbox id=pg4><span>History</span></div>\n"
        "<div class=pg><input type=checkbox id=pg5 checked disabled><span>System (always available)</span></div>\n"
        "<div class=hint>Saving keeps the page selection in the layout older firmware reads, so a rollback still shows the pages those bits have always meant.</div>\n"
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
        "<div id=frcmsg class=hint></div></div>\n"
        "\n"
        "<h2>Firmware</h2><div class=card><table id=fwt><tr><td>Loading...</td><td></td></tr></table>\n"
        "<label style='margin-top:16px'>Update firmware (.bin)</label>\n"
        "<input type=file id=fw accept='.bin'>\n"
        "<div class=row style='margin-top:0'><button class=alt type=button style='margin-top:0' onclick=ota()>Upload and install</button>\n"
        "<button class=alt type=button style='margin-top:0' onclick=fwcancel()>Cancel update</button></div>\n"
        "<div id=otamsg class=hint></div>\n"
        "<div class=hint>The image is checked before anything is written: it has to be an application image for this chip, from this project, with a usable version and its checksum. It is written to the spare slot (never to the one running now) and the device restarts into it only after verifying it. A new image also has to finish starting up to be kept: if it does not, the device automatically goes back to this one. Only this panel can upload; there is no remote update check.</div>\n"
        "<label style='margin-top:16px'>Panel password (optional)</label>\n"
        "<div class=grid><div><input id=fwpw type=password placeholder='current password, if any' autocomplete=current-password></div>\n"
        "<div><input id=fwnew type=password placeholder='new password (4 to 64 characters)' autocomplete=new-password></div></div>\n"
        "<div class=row style='margin-top:0'><button class=alt type=button style='margin-top:0' onclick=setpw(0)>Set password</button>\n"
        "<button class=alt type=button style='margin-top:0' onclick=setpw(1)>Remove password</button></div>\n"
        "<div id=fwmsg class=hint></div>\n"
        "<div class=hint>With no password the panel accepts changes from anyone who can reach it, which is the intended default on a trusted home network. Setting one makes every change (settings, reboot, firmware upload) require it: type it in the first box before making changes. The readings stay visible. It is not a signature and it does not protect the firmware from someone holding the device. There is no recovery: a forgotten password has to be erased from the device.</div>\n"
        "</div>\n"
        "\n"
        "<h2>Backup and restore</h2><div class=card>\n"
        "<div class=hint>Save your settings to a file so you can restore them if the device memory is erased.</div>\n"
        "<div class=row style='margin-top:12px'>\n"
        "<button type=button class=alt onclick=\"location='/api/backup'\">Download</button>\n"
        "<button type=button class=alt id=bksec onclick=dlbackup()>Download with passwords</button>\n"
        "</div>\n"
        "<div class=hint style='color:#facc15'>The backup file containing passwords includes your Wi-Fi password in plain text. Store it as securely as you would a password.</div>\n"
        "<label>Restore from file</label><input type=file id=bk accept=.json>\n"
        "<button type=button onclick=restore()>Restore</button>\n"
        "<div id=bkmsg class=hint></div></div>\n"
        "\n"
        "<h2>Diagnostics</h2><div class=card>\n"
        "<div id=dgsub class=hint>Loading...</div>\n"
        "<table id=dgt></table>\n"
        "<label style='margin-top:14px'>Subsystems</label>\n"
        "<div class=hint style='margin-top:0'>Each component reports its own state. One of them being unavailable does not mean the device is broken: only the display is required.</div>\n"
        "<table id=dgs></table>\n"
        "<div class=row style='margin-top:14px'>\n"
        "<button type=button class=alt onclick=\"location='/api/diagnostics/support'\">Download support bundle</button>\n"
        "</div>\n"
        "<div class=hint>A plain-text snapshot for a bug report: identity, memory, every subsystem, the firmware lifecycle, AMOLED care and the recent events. It contains no passwords, tokens or keys, and downloading it changes nothing on the device.</div>\n"
        "</div>\n"
        "\n"
        "<script>\n"
        "const M={co2:['CO2','ppm'],pm25:['PM2.5','ug/m3'],pm10:['PM10','ug/m3'],\n"
        "pm1:['PM1.0','ug/m3'],pm4:['PM4.0','ug/m3'],temperature:['Temperature','C'],\n"
        "humidity:['Humidity','%'],voc:['VOC',''],nox:['NOx',''],noise:['Noise','dB']};\n"
        "const NIV={GOOD:'Good',FAIR:'Fair',MODERATE:'Moderate',POOR:'Poor','VERY POOR':'Very poor'};\n"
        "function vivo(e){\n"
        " const s={brightness:'bv',dim_brightness_percent:'nv',alarm_volume:'av'}[e.name];\n"
        " if(s)document.getElementById(s).textContent=e.value;\n"
        " if(e.name=='brightness')POST('/api/brightness?v='+e.value);\n"
        "}\n"
        "let FW={},PW='';\n"
        "document.getElementById('fwpw').oninput=e=>{PW=e.target.value};\n"
        "function mb(n){return (n/1048576).toFixed(2)+' MB'}\n"
        "async function POST(u,body,ct){const o={method:'POST',headers:PW?{'X-OTA-Token':PW}:{}};\n"
        " if(ct)o.headers['Content-Type']=ct;\n"
        " if(body!==undefined)o.body=body;\n"
        " const r=await fetch(u,o);\n"
        " if(r.status==401)document.getElementById('otamsg').textContent='The panel password is required: type it in the first box of the Firmware card.';\n"
        " return r}\n"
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
        " d.pages_mask_layout='runtime';\n"
        " const r=await POST('/api/settings',JSON.stringify(d));\n"
        " document.getElementById('msg').textContent=r.ok?'Saved. Rebooting...':'Failed to save settings'};\n"
        "async function post(u){const r=await POST(u);\n"
        " document.getElementById('msg').textContent=(r.ok?'':'Error: ')+await r.text()}\n"
        "async function recal(){const p=document.getElementById('frc').value;\n"
        " const m=document.getElementById('frcmsg');\n"
        " if(!confirm('Recalibrate CO2 to '+p+' ppm? This value will be stored in the sensor.'))return;\n"
        " m.textContent='Requesting...';\n"
        " const r=await POST('/api/co2recal?ppm='+p);\n"
        " m.textContent=await r.text()}\n"
        "async function fwrefresh(){\n"
        " try{const f=await(await fetch('/api/firmware',{cache:'no-store'})).json();FW=f;\n"
        "  const kept=!f.pending_verify||f.confirmed;\n"
        "  let h='';\n"
        "  h+='<tr><td>Running</td><td>'+f.version+' ('+f.revision+', '+f.build+') from '+f.running_slot+'</td></tr>';\n"
        "  h+='<tr><td>Built for</td><td>'+f.product+' / '+f.chip+' / '+f.project+'</td></tr>';\n"
        "  h+='<tr><td>Installed image</td><td>'+mb(f.running_bytes)+', the slot holds '+mb(f.max_image)+'</td></tr>';\n"
        "  h+='<tr><td>Update slot</td><td>'+(f.target_slot||'none')+(f.busy?', '+f.ota_state_text:'')+'</td></tr>';\n"
        "  h+='<tr><td>Last update</td><td class='+(f.updates&&!f.last_update_ok?'warn':'ok')+'>'+f.last_update_text+'</td></tr>';\n"
        "  h+='<tr><td>Boot check</td><td class='+((f.pending_verify&&!kept)?'warn':'ok')+'>'+f.boot_state+'</td></tr>';\n"
        "  h+='<tr><td>Updates / rollbacks</td><td>'+f.updates+' / '+f.rollbacks+' (boots: '+f.boots+')</td></tr>';\n"
        "  document.getElementById('fwt').innerHTML=h;\n"
        "  document.getElementById('fwpw').placeholder=f.update_auth?'password is set':'current password, if any';\n"
        "  if(f.busy)document.getElementById('otamsg').textContent=f.ota_state_text+' ('+f.ota_percent+' % of '+mb(f.ota_total)+')';\n"
        " }catch(e){}}\n"
        "function waitback(from){let n=0,gone=0;const m=document.getElementById('otamsg');\n"
        " const t=setInterval(async()=>{n++;\n"
        "  if(n>120){clearInterval(t);m.textContent='The device did not come back. Check it and reload this page.';return}\n"
        "  let f=null;\n"
        "  try{const r=await fetch('/api/firmware',{cache:'no-store'});if(!r.ok)throw 0;f=await r.json()}catch(e){gone=1;return}\n"
        "  if(!gone){m.textContent='Installed. Restarting...';return}\n"
        "  fwrefresh();\n"
        "  if(f.version!=from){\n"
        "   if(!f.pending_verify||f.confirmed){m.textContent='Updated: now running '+f.version+' ('+f.revision+') from '+f.running_slot+'. Its startup checks passed.';clearInterval(t)}\n"
        "   else{m.textContent='Running '+f.version+' now; it is still finishing its startup checks.'}\n"
        "  }else{m.textContent='The device came back still running '+from+': the new image did not get past its startup checks, so the previous firmware took over again. Nothing was lost.';clearInterval(t)}\n"
        " },2000)}\n"
        "function ota(){const f=document.getElementById('fw').files[0],m=document.getElementById('otamsg');\n"
        " if(!f){m.textContent='Choose a .bin file first.';return}\n"
        " if(FW.max_image&&f.size>FW.max_image){m.textContent='That file is '+mb(f.size)+' and the spare slot holds '+mb(FW.max_image)+': it would not fit.';return}\n"
        " if(FW.busy){m.textContent='An update is already running.';return}\n"
        " if(!confirm('Install '+f.name+' ('+mb(f.size)+') and restart the device?'))return;\n"
        " const x=new XMLHttpRequest();x.open('POST','/api/firmware/update');\n"
        " if(PW)x.setRequestHeader('X-OTA-Token',PW);\n"
        " x.upload.onprogress=e=>{if(e.lengthComputable)m.textContent='Uploading '+Math.round(100*e.loaded/e.total)+' % ('+mb(e.loaded)+' of '+mb(e.total)+')'};\n"
        " x.onload=()=>{let r={};try{r=JSON.parse(x.responseText)}catch(e){}\n"
        "  if(x.status==200&&r.ok){m.textContent='Installed '+r.version+'. Restarting...';waitback(FW.version)}\n"
        "  else{m.textContent='Not installed: '+(r.error||('HTTP '+x.status));fwrefresh()}};\n"
        " x.onerror=()=>{m.textContent='The connection dropped during the upload. Nothing was replaced: the device keeps running its current firmware.';fwrefresh()};\n"
        " m.textContent='Uploading...';x.send(f)}\n"
        "async function fwcancel(){const r=await POST('/api/firmware/update/cancel');\n"
        " document.getElementById('otamsg').textContent=await r.text();fwrefresh()}\n"
        "async function setpw(clear){const m=document.getElementById('fwmsg');\n"
        " const nv=clear?'':document.getElementById('fwnew').value;\n"
        " if(!clear&&(nv.length<4||nv.length>64)){m.textContent='Use 4 to 64 characters, with no spaces.';return}\n"
        " const r=await POST('/api/firmware/token',JSON.stringify({token:nv}),'application/json');\n"
        " let j={};try{j=await r.json()}catch(e){}\n"
        " if(r.ok&&j.ok){PW=nv;document.getElementById('fwpw').value=nv;document.getElementById('fwnew').value='';\n"
        "  m.textContent=nv?'Password saved. It is already in the first box, so the rest of this page keeps working.':'Password removed: the panel is open again.'}\n"
        " else{m.textContent='Not saved: '+(j.error||('HTTP '+r.status))}\n"
        " fwrefresh()}\n"
        "async function restore(){const f=document.getElementById('bk').files[0];\n"
        " const m=document.getElementById('bkmsg');if(!f){m.textContent='Select a file';return}\n"
        " let d;try{d=JSON.parse(await f.text())}catch(e){m.textContent='Invalid JSON file';return}\n"
        " const r=await POST('/api/settings',JSON.stringify(d));\n"
        " m.textContent=r.ok?'Restored. Rebooting...':'Failed to restore settings'}\n"
        "async function dlbackup(){const b=document.getElementById('bksec'),m=document.getElementById('bkmsg');\n"
        " if(b.disabled)return;\n"
        " const t=b.textContent;b.disabled=true;m.textContent='Preparing the file...';\n"
        " try{\n"
        "  const h=PW?{'X-OTA-Token':PW}:{};\n"
        "  const r=await fetch('/api/backup?secrets=1',{headers:h,cache:'no-store'});\n"
        "  if(r.status==401){m.textContent='The panel password is required: type it in the Firmware card and try again.';return}\n"
        "  if(!r.ok){m.textContent='The download failed (HTTP '+r.status+'). Nothing was saved.';return}\n"
        "  const blob=await r.blob();\n"
        "  let name='monitor-sen66-with-secrets.json';\n"
        "  const cd=r.headers.get('Content-Disposition')||'',i=cd.indexOf('filename=');\n"
        "  if(i>=0){const v=cd.slice(i+9).split(';')[0].trim().replace(/^\"|\"$/g,'');\n"
        "   if(/^[A-Za-z0-9._-]{1,80}$/.test(v))name=v}\n"
        "  const u=URL.createObjectURL(blob),a=document.createElement('a');\n"
        "  a.href=u;a.download=name;document.body.appendChild(a);a.click();a.remove();\n"
        "  setTimeout(()=>URL.revokeObjectURL(u),1000);\n"
        "  m.textContent='Saved '+name+'. It contains your Wi-Fi password in plain text: store it safely.';\n"
        " }catch(e){m.textContent='The download could not be completed. Check the connection and try again.'}\n"
        " finally{b.disabled=false;b.textContent=t}}\n"
        "const DG={ok:['ok','#22c55e'],degraded:['degraded','#facc15'],error:['error','#ef4444'],unavailable:['unavailable','#94a3b8'],disabled:['disabled','#64748b'],unknown:['unknown','#94a3b8']};\n"
        "function dgc(v){const e=DG[v]||DG.unknown;return '<span style=color:'+e[1]+'>'+e[0]+'</span>'}\n"
        "function up(t){const s=Math.floor((t||0)/1000);const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+'d ':'')+((h||d)?h+'h ':'')+m+'m'}\n"
        "function kb(n){return n==null?'--':Math.round(n/1024)+' KB'}\n"
        "async function dgrefresh(){\n"
        " try{const d=await(await fetch('/api/diagnostics',{cache:'no-store'})).json();\n"
        "  document.getElementById('dgsub').innerHTML='Overall: '+dgc(d.status)+' - '+(d.device||'device')+' '+(d.version||'')+' on '+(d.running_slot||'--');\n"
        "  let h='';const row=(k,v)=>{h+='<tr><td>'+k+'</td><td>'+v+'</td></tr>'};\n"
        "  row('Uptime',up(d.uptime_ms));\n"
        "  row('Reset reason',d.reset_reason_text||'--');\n"
        "  row('Free internal RAM',kb(d.heap_free)+(d.heap_free_min!=null?' (min '+kb(d.heap_free_min)+')':''));\n"
        "  row('Free PSRAM',d.psram_free==null?'not available':kb(d.psram_free));\n"
        "  row('Boot check',(d.boot_confirm||'unknown')+(d.pending_verify?' (pending)':''));\n"
        "  row('Rollbacks',(d.rollbacks==null?'--':d.rollbacks)+(d.rolled_back?' (ran back to the previous image)':''));\n"
        "  row('Update state',(d.ota_state||'unknown')+(d.ota_busy?' (busy)':''));\n"
        "  row('Power state',d.power_state||'unknown');\n"
        "  row('AMOLED care',d.care_enabled?'enabled':'disabled');\n"
        "  row('Events logged',d.have_events?d.event_count:'--');\n"
        "  document.getElementById('dgt').innerHTML=h;\n"
        "  const s=await(await fetch('/api/diagnostics/subsystems',{cache:'no-store'})).json();\n"
        "  let g='';for(const x of (s.subsystems||[])){\n"
        "   g+='<tr><td>'+x.label+((x.detail&&x.detail!='ok')?' <span class=hint style=display:inline>'+x.detail+'</span>':'')+'</td><td>'+dgc(x.state)+'</td></tr>'}\n"
        "  document.getElementById('dgs').innerHTML=g||'<tr><td>No subsystems reported</td><td></td></tr>';\n"
        " }catch(e){document.getElementById('dgsub').textContent='Diagnostics are not available right now.'}}\n"
        "load();refresh();fwrefresh();dgrefresh();setInterval(refresh,5000);setInterval(fwrefresh,5000);setInterval(dgrefresh,15000);\n"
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
        char mic_text[64];
        mic_status_text(mic_text, sizeof(mic_text));
        n += snprintf(json + n, sizeof(json) - n, ",\"mic\":\"%s\"", mic_text);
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
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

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
    if (get_num(root, "pages_mask", &d)) {
        // The same byte is a different set of pages in each layout, so the
        // request has to say which one it is. The panel form sends "runtime"; a
        // restore file written by this firmware carries the field as well. A
        // file written before the six-page redesign has no such field -- those
        // hold LEGACY values, and reading one as runtime would silently open the
        // wrong pages. Absent or unknown therefore means legacy, through the one
        // named entry point so no other path has to guess.
        cfg_mask_layout_t mask_layout = CFG_MASK_LEGACY;
        const cJSON *lk = cJSON_GetObjectItemCaseSensitive(root, "pages_mask_layout");
        if (cJSON_IsString(lk) && lk->valuestring != NULL) {
            mask_layout = cfg_mask_layout_parse(lk->valuestring);
        }

        const double clamped = d < 0 ? 0 : (d > 255 ? 255 : d);
        cfg.pages_mask = cfg_page_mask_normalize((uint8_t) clamped, mask_layout);
    }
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
//
// Secrets are the one read the passwordless design did not intend to hand out,
// so they follow the same rule as every POST: when a panel password is set, the
// request has to carry it in the X-OTA-Token header (never a query parameter,
// which would put the credential in a URL, a log and the browser history).
// With no password set this returns true and nothing changes for anyone.
//
// The response is never cached and the two exports do not share a filename, so
// a file that contains the passwords cannot be mistaken for one that does not.
static esp_err_t h_backup(httpd_req_t *req) {
    bool con_secretos = false;
    char q[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(q, "secrets", v, sizeof(v)) == ESP_OK && v[0] == '1') {
            con_secretos = true;
        }
    }

    if (con_secretos && !allow_write(req)) {
        return ESP_FAIL;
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
                     // The mask only means something next to the layout it was
                     // written in, so the file names it. An older backup has no
                     // such field and the restorer reads those as legacy.
                     "\"pages_mask\":%u,\"pages_mask_layout\":\"%s\","
                     "\"temp_offset\":%.1f,\"altitude_m\":%u,"
                     "\"co2_asc\":%d,\"alarm_enabled\":%d,\"alarm_co2_ppm\":%u,"
                     "\"alarm_clear_ppm\":%u,\"alarm_volume\":%u,"
                     "\"dim_brightness_percent\":%u,\"oled_care_enabled\":%d,"
                     "\"pixel_shift_interval_s\":%u",
                     c->wifi_ssid, c->mqtt_uri, c->mqtt_user, c->mqtt_prefix, c->device_name,
                     c->lang, c->tz, c->ntp, c->brightness,
                     c->screen_timeout_s, c->chart_span_min, c->pages_mask,
                     cfg_mask_layout_key(CFG_MASK_RUNTIME),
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
    // Never cached, in either form: a body with the WiFi and MQTT passwords has
    // no business sitting in a browser or proxy cache.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    // The two exports do not share a filename, so a file that holds the
    // passwords cannot be mistaken for one that does not.
    const char *filename = con_secretos ? "monitor-sen66-with-secrets.json"
                                        : "monitor-sen66.json";
    char disposition[64];
    snprintf(disposition, sizeof(disposition),
             "attachment; filename=\"%s\"", filename);
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);
    httpd_resp_send(req, json, n);
    return ESP_OK;
}

// Speaker test: without this there is no way to know whether the audio works
// without waiting for the CO2 to cross the threshold.
static esp_err_t h_beep(httpd_req_t *req) {
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

    if (!sound_available()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no audio");
        return ESP_FAIL;
    }
    sound_play(SOUND_TEST);
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_fanclean(httpd_req_t *req) {
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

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
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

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
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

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
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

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
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "ok");
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

// ----------------------------------------------------------------- firmware
//
// One read-only endpoint for the whole lifecycle, plus the upload, its status
// and the cancel. The upload does NOT run on the HTTP server task: the request
// is copied with httpd_req_async_handler_begin() and a small task streams it,
// which is what keeps /api/state, the status endpoint and the cancel reachable
// while a 2 MB image is being written. It also means nothing here can stall
// LVGL: the LVGL task is not involved at any point.
//
// On authenticity, because it is the obvious question: this project has Secure
// Boot disabled, so what is checked is the structure, the metadata, the
// chip/mode/project match and the SHA-256 the build appended (esp_ota_end).
// That proves the transfer was not corrupted. It does NOT prove who built the
// image, and no signature is claimed anywhere.

// Appends to a JSON buffer, clamping on truncation instead of walking off it.
static void json_add(char *buf, size_t len, size_t *used, const char *fmt, ...) {
    if (*used + 1U >= len) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + *used, len - *used, fmt, ap);
    va_end(ap);

    if (n > 0) {
        *used += (size_t) n;
        if (*used >= len) {
            *used = len - 1U;
        }
    }
}

static esp_err_t h_firmware_get(httpd_req_t *req) {
    fw_boot_info_t boot;
    fw_boot_info(&boot);

    fw_diag_t diag;
    fw_boot_diag(&diag);

    ota_ctx_t ota;
    fw_ota_status(&ota);

    ota_session_t session;
    ota_state_report(&ota, &session);

    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *target = fw_ota_target();

    // Identifies the BUILD (hash of the linked ELF), which is what a release
    // manifest records. It is not the SHA-256 of the .bin file: that one is
    // computed over the artifact and lives in the manifest.
    char elf[9] = "unknown";
    if (app != NULL) {
        snprintf(elf, sizeof(elf), "%02x%02x%02x%02x", app->app_elf_sha256[0],
                 app->app_elf_sha256[1], app->app_elf_sha256[2],
                 app->app_elf_sha256[3]);
    }

    const bool kept = !boot.pending_verify || boot.confirmed;

    const char *boot_state;
    if (boot.rolled_back && !boot.pending_verify) {
        boot_state = "the previous image is back in charge";
    } else if (!boot.pending_verify) {
        boot_state = "valid";
    } else if (kept) {
        boot_state = "confirmed during this boot";
    } else {
        boot_state = "pending: still doing its startup checks";
    }

    // "Last update" in one sentence, because the interesting part is the
    // difference between "never", "installed" and "rejected because...".
    char last_update[160];
    if (diag.update_count == 0U && diag.last_update_version[0] == '\0') {
        snprintf(last_update, sizeof(last_update), "none since the last erase");
    } else if (diag.last_update_ok) {
        snprintf(last_update, sizeof(last_update), "accepted %s%s%s",
                 diag.last_update_version,
                 diag.last_update_from[0] ? " from " : "",
                 diag.last_update_from);
    } else {
        snprintf(last_update, sizeof(last_update), "not applied: %s",
                 ota_err_text((ota_err_t) diag.last_update_err));
    }

    char json[1280];
    size_t n = 0U;

    json_add(json, sizeof(json), &n,
             "{\"product\":\"%s\",\"device\":\"%s\",\"project\":\"%s\","
             "\"version\":\"%s\",\"revision\":\"%s\",\"build\":\"%s\","
             "\"chip\":\"%s\",\"idf\":\"%s\",\"config_schema\":%u,"
             "\"elf_sha256\":\"%s\",",
             FW_PRODUCT_NAME, FW_DEVICE_NAME, FW_PROJECT_NAME, FW_VERSION,
             FW_GIT_REV, FW_BUILD_TYPE, FW_TARGET_NAME,
             app != NULL ? app->idf_ver : "unknown",
             (unsigned) FW_CONFIG_SCHEMA, elf);

    json_add(json, sizeof(json), &n,
             "\"running_slot\":\"%s\",\"running_bytes\":%lu,"
             "\"target_slot\":\"%s\",\"max_image\":%lu,"
             "\"update_auth\":%s,\"busy\":%s,",
             boot.running_slot, (unsigned long) fw_ota_running_bytes(),
             target != NULL ? target->label : "",
             (unsigned long) fw_ota_max_image(),
             fw_auth_required() ? "true" : "false",
             fw_ota_busy() ? "true" : "false");

    json_add(json, sizeof(json), &n,
             "\"pending_verify\":%s,\"rollback_capable\":%s,"
             "\"rollback_possible\":%s,\"rolled_back\":%s,\"confirmed\":%s,"
             "\"boot_state\":\"%s\",\"boot_confirm\":\"%s\","
             "\"reset_reason\":\"%s\",\"first_bad\":\"%s\",",
             boot.pending_verify ? "true" : "false",
             boot.rollback_capable ? "true" : "false",
             boot.rollback_possible ? "true" : "false",
             boot.rolled_back ? "true" : "false",
             boot.confirmed ? "true" : "false", boot_state,
             fw_diag_boot_key((fw_diag_boot_t) boot.boot_confirm),
             fw_boot_reset_key(), boot.first_bad);

    json_add(json, sizeof(json), &n,
             "\"boots\":%u,\"rollbacks\":%u,\"updates\":%u,"
             "\"last_update_ok\":%s,\"last_update_text\":\"%s\","
             "\"last_update_version\":\"%s\",\"last_update_from\":\"%s\","
             "\"last_update_error\":\"%s\",\"last_update_error_key\":\"%s\",",
             (unsigned) diag.boot_count, (unsigned) diag.rollback_count,
             (unsigned) diag.update_count,
             diag.last_update_ok ? "true" : "false", last_update,
             diag.last_update_version, diag.last_update_from,
             ota_err_text((ota_err_t) diag.last_update_err),
             ota_err_key((ota_err_t) diag.last_update_err));

    json_add(json, sizeof(json), &n,
             "\"ota_state\":\"%s\",\"ota_state_text\":\"%s\","
             "\"ota_error\":\"%s\",\"ota_error_text\":\"%s\","
             "\"ota_detail\":\"%s\",\"ota_percent\":%u,\"ota_written\":%lu,"
             "\"ota_total\":%lu,\"ota_metadata_ok\":%s,\"ota_integrity_ok\":%s,"
             "\"ota_sessions\":%u,\"ota_succeeded\":%u,\"ota_failed\":%u}",
             ota_state_key(ota.state), ota_state_text(ota.state),
             ota_err_key(ota.last_error), ota_err_text(ota.last_error),
             session.detail, (unsigned) ota_state_percent(&ota),
             (unsigned long) session.written_bytes,
             (unsigned long) session.total_bytes,
             session.metadata_ok ? "true" : "false",
             session.integrity_ok ? "true" : "false",
             (unsigned) ota.started, (unsigned) ota.succeeded,
             (unsigned) ota.failed);

    httpd_resp_set_type(req, "application/json");
    // Never cached: the numbers change every second while an update runs.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t) n);
}

// Polled by the panel while an image is in flight. A subset of /api/firmware,
// small enough to ask for once a second.
static esp_err_t h_firmware_status(httpd_req_t *req) {
    ota_ctx_t ota;
    fw_ota_status(&ota);

    ota_session_t session;
    ota_state_report(&ota, &session);

    char json[512];
    size_t n = 0U;

    json_add(json, sizeof(json), &n,
             "{\"state\":\"%s\",\"state_text\":\"%s\",\"busy\":%s,"
             "\"percent\":%u,\"written\":%lu,\"total\":%lu,"
             "\"version\":\"%s\",\"slot\":\"%s\",\"metadata_ok\":%s,"
             "\"integrity_ok\":%s,\"error_key\":\"%s\","
             "\"error_text\":\"%s\",\"detail\":\"%s\",",
             ota_state_key(ota.state), ota_state_text(ota.state),
             fw_ota_busy() ? "true" : "false",
             (unsigned) ota_state_percent(&ota),
             (unsigned long) session.written_bytes,
             (unsigned long) session.total_bytes, session.version,
             session.slot, session.metadata_ok ? "true" : "false",
             session.integrity_ok ? "true" : "false",
             ota_err_key(ota.last_error),
             ota_err_text(ota.last_error), session.detail);

    json_add(json, sizeof(json), &n,
             "\"sessions\":%u,\"succeeded\":%u,\"failed\":%u}",
             (unsigned) ota.started, (unsigned) ota.succeeded,
             (unsigned) ota.failed);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t) n);
}

// The upload session, claimed by the request handler and released by the task
// that actually performs it. The engine has its own mutual exclusion; this one
// exists because the handler returns before the task starts, and two uploads
// must not be able to slip through that window.
static portMUX_TYPE s_update_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_update_claimed;
static httpd_req_t *s_update_req;
static uint32_t s_update_next_report;

static bool update_claim(void) {
    bool won = false;

    portENTER_CRITICAL(&s_update_lock);
    if (!s_update_claimed) {
        s_update_claimed = true;
        won = true;
    }
    portEXIT_CRITICAL(&s_update_lock);

    return won;
}

static void update_release(void) {
    portENTER_CRITICAL(&s_update_lock);
    s_update_claimed = false;
    portEXIT_CRITICAL(&s_update_lock);
}

// Advisory: whether an upload has been claimed (and has not finished yet).
static bool update_active(void) {
    portENTER_CRITICAL(&s_update_lock);
    const bool claimed = s_update_claimed;
    portEXIT_CRITICAL(&s_update_lock);

    return claimed;
}

// The HTTP half of the transport. The engine pulls, this reads the socket.
// A timeout is retried a bounded number of times (esp_ota_begin() erases the
// slot while the client waits, and a hiccup on Wi-Fi is not a dead session);
// after that the session is declared stalled and it aborts through its own
// error path, which is what stops a half-open socket from owning the slot.
static esp_err_t update_read(void *ctx, void *buf, size_t len, size_t *received) {
    httpd_req_t *req = (httpd_req_t *) ctx;

    *received = 0U;

    int r = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        r = httpd_req_recv(req, buf, len);
        if (r != HTTPD_SOCK_ERR_TIMEOUT) {
            break;
        }
    }

    if (r == HTTPD_SOCK_ERR_TIMEOUT) {
        return ESP_ERR_TIMEOUT;
    }
    if (r < 0) {
        return ESP_FAIL; // closed or invalid: the client went away
    }

    *received = (size_t) r;
    return ESP_OK;
}

static void update_progress(void *ctx, uint32_t written, uint32_t total) {
    (void) ctx;

    if (total == 0U || written < s_update_next_report) {
        return;
    }

    ESP_LOGI(TAG, "Update %u%% (%lu of %lu bytes)",
             (unsigned) ((written * 100U) / total), (unsigned long) written,
             (unsigned long) total);
    s_update_next_report = written + (total / 4U) + 1U;
}

static void update_task(void *arg) {
    (void) arg;

    httpd_req_t *req = s_update_req;

    // The session is about to start. Recorded here, on the task that owns it,
    // so that "started" cannot be logged for an upload that never began.
    diag_record(DIAG_CODE_OTA_START, DIAG_SEV_INFO, false, 0);

    const fw_ota_source_t source = {
        .total_bytes = (uint32_t) req->content_len,
        .read = update_read,
        .progress = update_progress,
        .ctx = req,
    };

    const esp_err_t err = fw_ota_receive(&source);

    ota_ctx_t ota;
    fw_ota_status(&ota);

    // One event per session, with the engine's own error code. A cancellation
    // is reported as a cancellation and not as a failure: the user asked for
    // it, and calling it an error would make the log lie.
    if (err == ESP_OK) {
        diag_record(DIAG_CODE_OTA_SUCCESS, DIAG_SEV_INFO, false, 0);
    } else if (ota.last_error == OTA_ERR_CANCELED) {
        diag_record(DIAG_CODE_OTA_CANCELED, DIAG_SEV_WARNING, false, 0);
    } else {
        diag_record(DIAG_CODE_OTA_FAILED, DIAG_SEV_ERROR, true,
                    (int32_t) ota.last_error);
    }

    char body[288];
    if (err == ESP_OK) {
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"version\":\"%s\",\"slot\":\"%s\","
                 "\"restart\":true}",
                 ota.session.version, ota.session.slot);
    } else {
        snprintf(body, sizeof(body),
                 "{\"ok\":false,\"state\":\"%s\",\"error\":\"%s\","
                 "\"error_key\":\"%s\"}",
                 ota_state_key(ota.state), ota_err_text(ota.last_error),
                 ota_err_key(ota.last_error));
    }

    httpd_resp_set_type(req, "application/json");
    // Sent from here and not from the handler: the handler had to answer the
    // POST immediately, and the browser is watching its own upload progress
    // meanwhile. What it learns at the end is the verification result.
    if (err != ESP_OK) {
        httpd_resp_set_status(req, err == ESP_ERR_INVALID_STATE    ? "409 Conflict"
                                   : err == ESP_ERR_INVALID_SIZE ? "413 Content Too Large"
                                                                : "400 Bad Request");
    }
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);

    // The socket is handed back before the reboot is scheduled, so the response
    // is already on the wire. Nothing is being written to flash at this point.
    httpd_req_async_handler_complete(req);
    s_update_req = NULL;
    update_release();

    if (err == ESP_OK) {
        // Refuses unless the image was finalized: the reboot flag lives in the
        // engine, so this cannot be reached by a session that did not verify.
        fw_ota_reboot();
    }

    vTaskDelete(NULL);
}

// A refusal the panel can show verbatim. Every rejection on this path answers
// with the same shape ({"ok":false,"error":"..."}): a browser that reads
// responseText instead of the status still gets something that says why.
static esp_err_t refuse(httpd_req_t *req, const char *status, const char *msg) {
    char body[192];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", msg);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_FAIL;
}

static esp_err_t h_firmware_update(httpd_req_t *req) {
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

    // A declared length is required: without it there is no way to check the
    // image against the slot before erasing it. Chunked uploads do not declare
    // one, so they are refused rather than streamed blind.
    if (req->content_len <= 0) {
        return refuse(req, "411 Length Required", "a Content-Length is required");
    }

    if ((uint32_t) req->content_len > fw_ota_max_image()) {
        ESP_LOGW(TAG, "Refused an upload of %u bytes: the slot holds %lu",
                 (unsigned) req->content_len,
                 (unsigned long) fw_ota_max_image());
        return refuse(req, "413 Content Too Large",
                      "the file does not fit in the update slot");
    }

    if (fw_ota_busy() || !update_claim()) {
        return refuse(req, "409 Conflict", "an update is already in progress");
    }

    httpd_req_t *async_req = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &async_req);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Unable to copy the request for the update task: %s",
                 esp_err_to_name(err));
        update_release();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_FAIL;
    }

    s_update_req = async_req;
    s_update_next_report = 0U;

    if (xTaskCreate(update_task, "fwupdate", 6144, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Unable to start the update task");
        s_update_req = NULL;
        update_release();
        httpd_resp_set_status(async_req, "503 Service Unavailable");
        httpd_resp_set_type(async_req, "application/json");
        httpd_resp_send(async_req,
                        "{\"ok\":false,\"error\":\"not enough memory for the "
                        "update task\"}",
                        HTTPD_RESP_USE_STRLEN);
        httpd_req_async_handler_complete(async_req);
        return ESP_FAIL;
    }

    // Accepted, not finished: the response arrives from the task.
    return ESP_OK;
}

static esp_err_t h_firmware_cancel(httpd_req_t *req) {
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

    ota_ctx_t ota;
    fw_ota_status(&ota);

    if (ota.state == OTA_STATE_READY || ota.state == OTA_STATE_REBOOTING) {
        // Cancelling now would only un-set a flag: the image is already
        // written, verified and selected for the next boot. Saying so is more
        // honest than pretending it was stopped.
        return httpd_resp_sendstr(req,
                                  "nothing to cancel: the image is already "
                                  "installed and verified, and the device is "
                                  "restarting into it");
    }

    if (!fw_ota_busy() && !update_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "no update is running");
    }

    // Only the session that owns the flash handle aborts it: this just asks.
    fw_ota_request_cancel();
    ESP_LOGW(TAG, "Cancellation of the running update requested");

    return httpd_resp_sendstr(req,
                              "cancelling: the upload stops at the next block "
                              "and the spare slot is left for the next attempt");
}

// The optional panel password. It is set and cleared here rather than through
// the settings form: clearing it must be possible without the reboot the
// settings POST performs, and it never touches the settings blob (a longer blob
// would be rejected by an older firmware after a rollback).
static esp_err_t h_firmware_token(httpd_req_t *req) {
    if (!allow_write(req)) {
        return ESP_FAIL;
    }

    if (req->content_len == 0 || req->content_len > 256) {
        return refuse(req, "400 Bad Request", "an empty or oversized body");
    }

    char body[257];
    int got = 0;
    while (got < (int) req->content_len) {
        const int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return refuse(req, "400 Bad Request", "the body is not valid JSON");
    }

    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "token");
    const char *token = cJSON_IsString(it) ? it->valuestring : NULL;

    const esp_err_t err = fw_auth_set(token != NULL && token[0] ? token : NULL);
    cJSON_Delete(root);

    if (err != ESP_OK) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%s (4 to 64 characters, no spaces)",
                 esp_err_to_name(err));
        return refuse(req, "400 Bad Request", msg);
    }

    char json[64];
    snprintf(json, sizeof(json), "{\"ok\":true,\"update_auth\":%s}",
             fw_auth_required() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

// ------------------------------------------------------------- diagnostics
//
// Six read-only endpoints and one streamed download. They all go through
// diag_collect(), which only reads state other modules already publish, so a
// request here cannot stall the sensor task, the UI or an update in progress.
//
// Nothing in this section is authenticated: the panel is readable without a
// password on purpose (see the security note at the top), and a diagnostic
// snapshot is no more sensitive than /api/state. The optional panel password
// still guards every state-changing request.

static esp_err_t diag_send_json(httpd_req_t *req, const char *json) {
    httpd_resp_set_type(req, "application/json");
    // Diagnostics change every second (heap, uptime, counters); never cache.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

// The one-line whole-device view, used by the panel's Diagnostics header.
static esp_err_t h_diag_summary(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    char json[1024];
    diag_format_summary(&s, json, sizeof(json));

    return diag_send_json(req, json);
}

// Device identity and the runtime/memory view, in one object. They travel
// together because "what is this device running" is one question. Streamed as
// two chunks rather than assembled in one buffer: each formatter is bounded and
// closes its own object even if it runs out of room, so the concatenation stays
// valid JSON without ever holding the whole response.
static esp_err_t h_diag_system(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    char dev[640];
    char sys[896];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (httpd_resp_send_chunk(req, "{\"device\":", HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_device(&s, dev, sizeof(dev));
    if (httpd_resp_send_chunk(req, dev, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_system(&s, sys, sizeof(sys));
    if (httpd_resp_send_chunk(req, ",\"system\":", HTTPD_RESP_USE_STRLEN) != ESP_OK ||
        httpd_resp_send_chunk(req, sys, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, "}", HTTPD_RESP_USE_STRLEN);
}

// Streamed entry by entry, so the handler never holds the whole array: ten
// subsystems with a detail string each do not fit in a small buffer, and there
// is no reason to make one. Chunked responses are what the panel's fetch()
// already handles.
static esp_err_t send_subsystems_array(httpd_req_t *req,
                                       const diag_snapshot_t *s) {
    if (httpd_resp_send_chunk(req, "{\"subsystems\":[", HTTPD_RESP_USE_STRLEN) !=
        ESP_OK) {
        return ESP_FAIL;
    }

    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        char one[DIAG_SUBSYS_ENTRY_MIN];
        diag_format_subsystem(s, (diag_subsys_id_t) i, one, sizeof(one));

        if (i > 0 &&
            httpd_resp_send_chunk(req, ",", HTTPD_RESP_USE_STRLEN) != ESP_OK) {
            return ESP_FAIL;
        }

        if (httpd_resp_send_chunk(req, one, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    return httpd_resp_send_chunk(req, "]}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_diag_subsystems(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (send_subsystems_array(req, &s) != ESP_OK) {
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_diag_firmware(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    // Sized for the whole section: the OTA block plus the boot state.
    char json[1024];
    diag_format_firmware(&s, json, sizeof(json));

    return diag_send_json(req, json);
}

static esp_err_t h_diag_display(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    char json[1024];
    diag_format_display(&s, json, sizeof(json));

    return diag_send_json(req, json);
}

// The event log as a bare array, streamed one entry at a time. Each entry is a
// fixed bound, so no buffer ever holds the whole log and the length on the wire
// always matches the count from a single consistent read of the ring.
static esp_err_t send_events_array(httpd_req_t *req) {
    if (httpd_resp_send_chunk(req, "[", HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    const uint32_t count = diag_event_count();

    for (uint32_t i = 0U; i < count; i++) {
        char entry[DIAG_EVENT_ENTRY_MAX];

        if (diag_format_event(i, entry, sizeof(entry)) == 0U) {
            break;
        }

        if (i > 0U &&
            httpd_resp_send_chunk(req, ",", HTTPD_RESP_USE_STRLEN) != ESP_OK) {
            return ESP_FAIL;
        }

        if (httpd_resp_send_chunk(req, entry, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    return httpd_resp_send_chunk(req, "]", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_diag_events(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (send_events_array(req) != ESP_OK) {
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, NULL, 0);
}

// A timestamp that is safe in a filename: only the digits and the T/Z markers
// of "2026-12-24T12:00:00Z" survive, so no colon or dash reaches a filesystem
// that would reject it.
static void bundle_filename(const diag_snapshot_t *s, char *out, size_t len) {
    char stamp[24];
    size_t o = 0U;

    for (const char *p = s->time_text; *p != '\0' && o + 1U < sizeof(stamp);
         p++) {
        if ((*p >= '0' && *p <= '9') || *p == 'T' || *p == 'Z') {
            stamp[o++] = *p;
        }
    }

    stamp[o] = '\0';

    if (o == 0U) {
        snprintf(stamp, sizeof(stamp), "uptime%lus",
                 (unsigned long) (s->uptime_ms / 1000U));
    }

    snprintf(out, len, "airring-support-%s-%s.txt",
             s->version[0] != '\0' ? s->version : "unknown", stamp);
}

static esp_err_t bundle_section(httpd_req_t *req, const char *name,
                                const char *json) {
    char head[48];
    snprintf(head, sizeof(head), "\n=== %s ===\n", name);

    if (httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, json, HTTPD_RESP_USE_STRLEN);
}

// The support bundle: one plain-text file, each section holding its own JSON.
//
// Why not a ZIP: a ZIP needs a CRC-32 and a central directory (so the whole
// archive in RAM, or data descriptors and a producer that understands them)
// plus a deflate implementation. None of that buys anything for a file this
// size, and all of it would be new code in the image. A single text file with
// section markers is human-readable, greppable, diff-able and can be streamed
// one section at a time with no buffer larger than a single section.
//
// The response is chunked and never held whole: the snapshot lives on this
// task's stack, and the largest buffer is one section. Nothing here writes
// settings, clears counters, resets anything or touches the flash, so
// downloading a bundle while an update runs changes neither.
static esp_err_t h_diag_support(httpd_req_t *req) {
    diag_snapshot_t s;
    diag_collect(&s);

    char filename[80];
    bundle_filename(&s, filename, sizeof(filename));

    char disp[112];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", filename);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    // One buffer, reused for every single-section chunk. The largest section is
    // the manifest at well under a kilobyte; the subsystems and the events are
    // streamed entry by entry, so neither needs a whole-array buffer.
    char buf[768];
    const int n = snprintf(buf, sizeof(buf),
                           "AirRing support bundle\n"
                           "bundle_version: %u\n"
                           "generated_utc: %s\n"
                           "generated_uptime_ms: %lu\n"
                           "firmware: %s (%s)\n"
                           "device: %s\n"
                           "note: no passwords, tokens, keys or NVS contents "
                           "are included.\n",
                           (unsigned) DIAG_BUNDLE_VERSION,
                           s.have_time ? s.time_text : "unavailable",
                           (unsigned long) s.uptime_ms, s.version, s.revision,
                           s.device);

    // snprintf cannot overflow `buf`; clamp the reported length anyway, so a
    // future longer header can never make the send read past the buffer.
    if (n <= 0) {
        return ESP_FAIL;
    }

    const size_t head_len =
            (size_t) n < sizeof(buf) ? (size_t) n : sizeof(buf) - 1U;

    if (httpd_resp_send_chunk(req, buf, (ssize_t) head_len) != ESP_OK) {
        return ESP_FAIL;
    }
    diag_format_manifest(&s, buf, sizeof(buf));
    if (bundle_section(req, "manifest", buf) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_device(&s, buf, sizeof(buf));
    if (bundle_section(req, "device", buf) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_system(&s, buf, sizeof(buf));
    if (bundle_section(req, "system", buf) != ESP_OK) {
        return ESP_FAIL;
    }

    if (httpd_resp_send_chunk(req, "\n=== subsystems ===\n",
                              HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    if (send_subsystems_array(req, &s) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_firmware(&s, buf, sizeof(buf));
    if (bundle_section(req, "firmware", buf) != ESP_OK) {
        return ESP_FAIL;
    }

    diag_format_display(&s, buf, sizeof(buf));
    if (bundle_section(req, "display", buf) != ESP_OK) {
        return ESP_FAIL;
    }

    if (httpd_resp_send_chunk(req, "\n=== events ===\n",
                              HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }

    if (send_events_array(req) != ESP_OK) {
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, NULL, 0);
}

// --------------------------------------------------------------------- init
esp_err_t webcfg_start(webcfg_sample_fn get_sample) {    s_get_sample = get_sample;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192; // the OTA and cJSON need headroom
    // 17 routes before the diagnostics; the six snapshot endpoints and the
    // support bundle take it to 24, so the table has one spare.
    cfg.max_uri_handlers = 25;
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
        // Firmware lifecycle. /api/firmware is the read-only summary; the
        // update goes through the engine, which writes only the inactive slot.
        {.uri = "/api/firmware", .method = HTTP_GET, .handler = h_firmware_get},
        {.uri = "/api/firmware/update", .method = HTTP_POST, .handler = h_firmware_update},
        {.uri = "/api/firmware/update/status", .method = HTTP_GET, .handler = h_firmware_status},
        {.uri = "/api/firmware/update/cancel", .method = HTTP_POST, .handler = h_firmware_cancel},
        {.uri = "/api/firmware/token", .method = HTTP_POST, .handler = h_firmware_token},
        // Kept so that an existing script, bookmark or the old panel keeps
        // working: it is the same handler as /api/firmware/update.
        {.uri = "/api/ota", .method = HTTP_POST, .handler = h_firmware_update},
        // Device diagnostics. Read-only, independent of every optional
        // subsystem, and the source of the downloadable support bundle.
        {.uri = "/api/diagnostics", .method = HTTP_GET, .handler = h_diag_summary},
        {.uri = "/api/diagnostics/system", .method = HTTP_GET, .handler = h_diag_system},
        {.uri = "/api/diagnostics/subsystems", .method = HTTP_GET, .handler = h_diag_subsystems},
        {.uri = "/api/diagnostics/firmware", .method = HTTP_GET, .handler = h_diag_firmware},
        {.uri = "/api/diagnostics/display", .method = HTTP_GET, .handler = h_diag_display},
        {.uri = "/api/diagnostics/events", .method = HTTP_GET, .handler = h_diag_events},
        {.uri = "/api/diagnostics/support", .method = HTTP_GET, .handler = h_diag_support},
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
