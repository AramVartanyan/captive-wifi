#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "captive_wifi.h"

static const char *TAG = "captive_wifi";

#define PORTAL_URI          "http://192.168.4.1/"
#if CONFIG_CAPTIVE_WIFI_AP_ONLY
#define NO_PORTAL_URI       "urn:ietf:params:capport:unrestricted"   /* RFC 8910: no captive portal */
#endif
#define PORTAL_IDLE         pdMS_TO_TICKS((uint32_t)CONFIG_CAPTIVE_WIFI_PORTAL_IDLE_MIN * 60u * 1000u)
#define AP_MAX_CLIENTS      4
#define SCAN_MAX            20
#define CONNECT_TIMEOUT_MS  30000   /* portal: give up on a connection attempt */
#define CONNECT_TRIES       3       /* portal: disconnects before giving up */
#define STOP_DELAY_MS       3000    /* portal: keep the page up after success (10 s until 0.4.0) */
#define KICK_DELAY_MS       5000    /* portal: safety-net connect if the driver did not go on by itself */
#define WORKER_PERIOD_MS    500
#define RETRY_BURST         CONFIG_CAPTIVE_WIFI_RETRY_BURST
#define RETRY_PAUSE         pdMS_TO_TICKS(CONFIG_CAPTIVE_WIFI_RETRY_PAUSE_S * 1000)

/* ------------------------------------------------------------------ state */

typedef enum {
    CMD_PORTAL_START,
    CMD_PORTAL_STOP,
    CMD_AP_START,
} cmd_t;

typedef enum {
    TRY_IDLE,
    TRY_CONNECTING,
    TRY_OK,
    TRY_FAILED,
} try_state_t;

static captive_wifi_cb_t s_cb;
static void *s_cb_ctx;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static QueueHandle_t s_cmd;
static char s_ap_ssid[32];

static volatile bool s_connected;      /* STA has an IP and the app was told */
static volatile bool s_got_ip;         /* STA has an IP */
static volatile bool s_ever_connected; /* since captive_wifi_start() */
static volatile bool s_portal;
static volatile bool s_wifi_started;
static int  s_fail_count;
static volatile TickType_t s_retry_at; /* 0 = no retry pending; else next attempt of the stored network */
static volatile bool s_bg_try;         /* portal: background attempt of the stored network */
static volatile TickType_t s_try_kick_at; /* portal: safety-net esp_wifi_connect() for the page's attempt, 0 = none */
static volatile bool s_try_cfg_pending;   /* portal: the page's network is not set in the driver yet */
static wifi_config_t s_saved;             /* the stored network (kept by the driver in NVS), RAM copy */
static bool s_saved_loaded;               /* s_saved read from the driver (captive_wifi_start()) */
static volatile bool s_restore_pending;   /* portal: the page's network failed, s_saved goes back */

/* portal connection attempt, shown on the page through /status */
static volatile try_state_t s_try;
static volatile int s_try_disconnects;
static volatile int s_try_reason;
static TickType_t s_try_started;
static TickType_t s_stop_at;           /* 0 = no stop pending */
static char s_try_ssid[33];
static char s_try_pass[65];

/* the access point (portal or AP only): its stations and since when it has none */
static volatile int s_clients;
static volatile TickType_t s_idle_since;
/* access point only (captive_wifi_start_ap()) */
static volatile bool s_ap_only;
static volatile uint32_t s_ap_idle_s;
static portMUX_TYPE s_ap_lock = portMUX_INITIALIZER_UNLOCKED;

static httpd_handle_t s_httpd;
static volatile bool s_dns_run;
static TaskHandle_t s_dns_task;

static void emit(captive_wifi_event_t evt)
{
    if (s_cb) {
        s_cb(evt, s_cb_ctx);
    }
}

/* tick of the next retry, never 0 (0 means "none pending") */
static TickType_t retry_tick(void)
{
    TickType_t t = xTaskGetTickCount() + RETRY_PAUSE;
    return t ? t : 1;
}

/* ------------------------------------------------------------ credentials */

/* The network is kept where ESP-IDF itself keeps it: the station config of the Wi-Fi driver,
 * stored in NVS (WIFI_STORAGE_FLASH, the default). So "is a network stored" means the same
 * here as for any other code that reads esp_wifi_get_config(), and esp_wifi_restore() clears
 * it for everyone. */

bool captive_wifi_has_credentials(void)
{
    if (s_saved_loaded) {
        return s_saved.sta.ssid[0] != 0;
    }
    wifi_config_t cfg = {0};
    return esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0] != 0;
}

esp_err_t captive_wifi_clear_credentials(void)
{
    /* station config (and mode) back to the defaults, in NVS too */
    esp_err_t err = esp_wifi_restore();
    memset(&s_saved, 0, sizeof(s_saved));
    s_restore_pending = false;
    ESP_LOGI(TAG, "credentials cleared");
    return err;
}

/* Sets and stores (NVS) the station config. Can fail with ESP_ERR_WIFI_STATE while the driver
 * is still connecting (esp_wifi_disconnect() is asynchronous); the station then keeps its
 * previous config. */
static esp_err_t sta_set_config(const char *ssid, const char *pass)
{
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

/* -------------------------------------------------------------------- DNS */

/* Answers every A query with the SoftAP address, so any name the phone looks
 * up leads to the portal. Other query types get an empty NOERROR answer. */
static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        goto out;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        goto out;
    }
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    esp_netif_ip_info_t ip = {0};
    esp_netif_get_ip_info(s_ap_netif, &ip);

    uint8_t buf[512];
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &from_len);
        if (len < 12) {
            continue;                       /* timeout or runt packet */
        }
        if ((buf[2] & 0x80) || (buf[2] & 0x78) || buf[4] != 0 || buf[5] == 0) {
            continue;                       /* not a standard query */
        }
        /* walk the first question name */
        int p = 12;
        while (p < len && buf[p] != 0) {
            if (buf[p] & 0xC0) {
                p = len;                    /* no compression in questions */
                break;
            }
            p += buf[p] + 1;
        }
        if (p + 5 > len) {
            continue;
        }
        uint16_t qtype = (buf[p + 1] << 8) | buf[p + 2];
        int qend = p + 5;                   /* zero byte + QTYPE + QCLASS */

        buf[2] = 0x84 | (buf[2] & 0x01);    /* QR, AA, keep RD */
        buf[3] = 0x00;                      /* RA = 0, RCODE = NOERROR */
        buf[4] = 0; buf[5] = 1;             /* one question */
        buf[8] = 0; buf[9] = 0;             /* no authority records */
        buf[10] = 0; buf[11] = 0;           /* no additional records (drops EDNS) */
        int out = qend;
        if (qtype == 1 /* A */ || qtype == 255 /* ANY */) {
            buf[6] = 0; buf[7] = 1;
            const uint8_t ans[] = {
                0xC0, 0x0C,                 /* name: pointer to the question */
                0x00, 0x01, 0x00, 0x01,     /* type A, class IN */
                0x00, 0x00, 0x00, 0x3C,     /* TTL 60 s */
                0x00, 0x04,
            };
            memcpy(&buf[out], ans, sizeof(ans));
            out += sizeof(ans);
            memcpy(&buf[out], &ip.ip.addr, 4);
            out += 4;
        } else {
            buf[6] = 0; buf[7] = 0;
        }
        sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
    }
    close(sock);
out:
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void dns_start(void)
{
    s_dns_run = true;
    if (xTaskCreate(dns_task, "cwifi_dns", 3072, NULL, 4, &s_dns_task) != pdPASS) {
        s_dns_run = false;
        ESP_LOGE(TAG, "DNS task not created");
    }
}

static void dns_stop(void)
{
    s_dns_run = false;
    for (int i = 0; i < 30 && s_dns_task; i++) {   /* recv timeout is 1 s */
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ------------------------------------------------------------------- HTTP */

static const char PAGE[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Wi-Fi setup</title><style>"
/* iOS Settings look: grouped background, white inset groups, system green/blue */
":root{--bg:#F2F1F6;--card:#fff;--txt:#000;--sub:#6D6D72;--sep:#C6C6C8;--green:#66C468;--blue:#3F88F2}"
"body{font-family:-apple-system,system-ui,'Segoe UI',Roboto,sans-serif;margin:0 auto;padding:20px 16px;"
"max-width:440px;background:var(--bg);color:var(--txt);-webkit-text-size-adjust:100%}"
"h1{font-size:28px;font-weight:700;margin:4px 4px 4px}p{margin:0 4px 18px;color:var(--sub);font-size:16px}"
".grp{background:var(--card);border-radius:24px;overflow:hidden;margin:10px 0 18px}"
"#list div,.grp input{display:flex;justify-content:space-between;align-items:center;font-size:17px;"
"padding:14px 18px;min-height:24px;box-sizing:border-box;width:100%;position:relative;cursor:pointer}"
"#list div+div:before{border-top:0.5px solid var(--sep)}"
".grp input+input{background:linear-gradient(var(--sep),var(--sep)) 18px 0/100% 0.5px no-repeat}"
"#list div+div:before{content:'';position:absolute;top:0;left:18px;right:0}"
"#list div.sel{color:var(--blue)}#list div.sel .b:after{content:' \\2713';font-weight:600;color:var(--blue)}"
".b{color:var(--sub);font-size:15px;letter-spacing:-1px}#list .msg{color:var(--sub);cursor:default}"
".grp input{border:0;border-radius:0;outline:0;background:transparent;display:block;font-family:inherit}"
"button{width:100%;font-size:17px;font-weight:600;padding:15px;margin:6px 0;border:0;"
"border-radius:999px;color:#fff;background:var(--green);font-family:inherit}"
"button.sec{background:var(--blue)}button:active{opacity:.7}"
"label{display:flex;align-items:center;gap:8px;margin:0 6px 14px;color:var(--sub);font-size:15px}"
"#st{margin:12px 6px;font-weight:600;text-align:center}#st.err{color:#FF3B30}"
"</style></head><body>"
"<h1 id='dev'>Wi-Fi setup</h1><p>Choose the network for this device.</p>"
"<button class='sec' onclick='scan()'>Scan again</button>"
"<div id='list' class='grp'><div class='msg'>Scanning...</div></div>"
"<div class='grp'><input id='ssid' placeholder='Network name' maxlength='32'>"
"<input id='pass' type='password' placeholder='Password' maxlength='64'></div>"
"<label><input type='checkbox' style='width:auto' "
"onclick=\"pass.type=this.checked?'text':'password'\"> show password</label>"
"<button onclick='conn()'>Connect</button><div id='st'></div>"
"<script>"
"function esc(s){return s.replace(/[&<>\"']/g,c=>'&#'+c.charCodeAt(0)+';')}"
"function bars(r){return r>-55?'||||':r>-67?'|||':r>-78?'||':'|'}"
"function msg(t){list.innerHTML='<div class=msg>'+t+'</div>'}"
"function scan(){msg('Scanning...');fetch('/scan').then(r=>r.json()).then(a=>{"
"list.innerHTML='';if(!a.length)msg('No networks found');"
"a.forEach(n=>{let d=document.createElement('div');"
"d.innerHTML='<span>'+esc(n.ssid)+(n.auth?' &#128274;':'')+'</span><span class=b>'+bars(n.rssi)+'</span>';"
"d.onclick=()=>{document.querySelectorAll('#list div').forEach(x=>x.className='');"
"d.className='sel';ssid.value=n.ssid;pass.focus()};list.appendChild(d)})})"
".catch(()=>msg('Scan failed'))}"
"function conn(){st.className='';if(!ssid.value){st.textContent='Choose a network';return}"
"st.textContent='Connecting...';let b='ssid='+encodeURIComponent(ssid.value)+"
"'&pass='+encodeURIComponent(pass.value);"
"fetch('/connect',{method:'POST',body:b}).then(r=>r.json()).then(j=>{"
"if(j.ok)setTimeout(poll,1500);else st.textContent=j.msg}).catch(()=>setTimeout(poll,1500))}"
"function poll(){fetch('/status').then(r=>r.json()).then(j=>{"
"if(j.state=='connecting'){st.textContent='Connecting...';setTimeout(poll,1500)}"
"else if(j.state=='ok')st.textContent='Connected, IP '+j.ip+'. The device leaves setup mode now.';"
"else if(j.state=='failed'){st.className='err';st.textContent=j.msg}"
"}).catch(()=>{st.textContent='Connecting... (the phone may drop this network for a moment)';"
"setTimeout(poll,2000)})}"
"fetch('/status').then(r=>r.json()).then(j=>{dev.textContent=j.device;"
"dev.append(document.createElement('br'),'Wi-Fi setup')});scan()"
"</script></body></html>";

static void json_str(char *out, size_t len, const char *s)
{
    size_t o = 0;
    for (; *s && o + 7 < len; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = c;
        } else if (c < 0x20) {
            o += snprintf(&out[o], len - o, "\\u%04x", c);
        } else {
            out[o++] = c;
        }
    }
    out[o] = 0;
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

/* Text for the page and the log; NULL = no specific text (the page shows the reason code).
 * WPA2 has no "wrong password" message: the access point just drops the 4-way handshake.
 * Depending on the access point the driver reports 15, 202, 204 or, after trying several
 * access points of the same network (mesh), 205 (seen on hardware, ESP-IDF 5.5.4). */
static const char *reason_text(int reason)
{
    switch (reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_CONNECTION_FAIL:
        return "Wrong password. Check it and try again.";
    case WIFI_REASON_NO_AP_FOUND:
        return "Network not found. Check the name or move the device closer to the router.";
    case WIFI_REASON_BEACON_TIMEOUT:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "The signal is too weak. Move the device closer to the router.";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "The security type of this network is not supported.";
    case WIFI_REASON_ASSOC_TOOMANY:
    case WIFI_REASON_ASSOC_FAIL:
        return "The router refused the connection (too many devices?).";
    case 0:
        return "No answer from the network.";
    default:
        return NULL;
    }
}

static esp_err_t page_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, PAGE, sizeof(PAGE) - 1);
}

static esp_err_t scan_get(httpd_req_t *req)
{
    wifi_scan_config_t sc = { .show_hidden = false };
    if (s_try == TRY_CONNECTING || s_bg_try || esp_wifi_scan_start(&sc, true) != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "[]");
    }
    uint16_t n = SCAN_MAX;
    wifi_ap_record_t *rec = calloc(SCAN_MAX, sizeof(wifi_ap_record_t));
    if (!rec) {
        esp_wifi_clear_ap_list();
        return httpd_resp_send_500(req);
    }
    esp_wifi_scan_get_ap_records(&n, rec);   /* sorted by signal, strongest first */

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "[");
    bool first = true;
    for (int i = 0; i < n; i++) {
        if (rec[i].ssid[0] == 0) {
            continue;
        }
        bool dup = false;                    /* same SSID from several APs */
        for (int j = 0; j < i && !dup; j++) {
            dup = strcmp((char *)rec[j].ssid, (char *)rec[i].ssid) == 0;
        }
        if (dup) {
            continue;
        }
        char ssid[200], item[260];
        json_str(ssid, sizeof(ssid), (char *)rec[i].ssid);
        snprintf(item, sizeof(item), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}",
                 first ? "" : ",", ssid, rec[i].rssi, rec[i].authmode != WIFI_AUTH_OPEN);
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    free(rec);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t send_json(httpd_req_t *req, const char *json)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t connect_post(httpd_req_t *req)
{
    char body[320];             /* both fields fully percent-encoded */
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        return send_json(req, "{\"ok\":false,\"msg\":\"bad request\"}");
    }
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;

    char ssid[100] = "", pass[200] = "";
    httpd_query_key_value(body, "ssid", ssid, sizeof(ssid));
    httpd_query_key_value(body, "pass", pass, sizeof(pass));
    url_decode(ssid);
    url_decode(pass);
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl == 0 || sl > 32) {
        return send_json(req, "{\"ok\":false,\"msg\":\"network name must be 1-32 characters\"}");
    }
    if (pl != 0 && (pl < 8 || pl > 63)) {
        return send_json(req, "{\"ok\":false,\"msg\":\"password must be 8-63 characters\"}");
    }
    if (s_try == TRY_CONNECTING) {
        return send_json(req, "{\"ok\":false,\"msg\":\"already connecting\"}");
    }

    strlcpy(s_try_ssid, ssid, sizeof(s_try_ssid));
    strlcpy(s_try_pass, pass, sizeof(s_try_pass));
    s_try_disconnects = 0;
    s_try_reason = 0;
    s_restore_pending = false;              /* this attempt sets its own network */
    s_try_started = xTaskGetTickCount();
    s_stop_at = 0;                          /* a second network chosen within STOP_DELAY_MS after a success */
    s_try = TRY_CONNECTING;
    ESP_LOGI(TAG, "portal: connecting to %s", s_try_ssid);

    send_json(req, "{\"ok\":true}");        /* answer before the radio may change channel */
    bool busy = s_got_ip || s_bg_try;
    if (busy) {
        s_bg_try = false;                   /* the page's network takes over */
        esp_wifi_disconnect();
    }
    if (sta_set_config(s_try_ssid, s_try_pass) != ESP_OK) {
        /* driver still busy with the interrupted attempt: the worker sets the page's network
         * as soon as the driver accepts it, then starts the attempt */
        s_try_cfg_pending = true;
        s_try_kick_at = 0;
        return ESP_OK;
    }
    s_try_cfg_pending = false;
    /* An attempt interrupted by esp_wifi_disconnect() is not finished at once: the driver
     * goes on by itself with the new config (seen on hardware: auth 90 ms later) and refuses
     * an esp_wifi_connect() meanwhile ("sta is connecting"). So no call now; only if nothing
     * at all happened within KICK_DELAY_MS (no association, no failed attempt) does the
     * worker start the attempt itself. */
    if (busy || esp_wifi_connect() != ESP_OK) {
        TickType_t t = xTaskGetTickCount() + pdMS_TO_TICKS(KICK_DELAY_MS);
        s_try_kick_at = t ? t : 1;
    } else {
        s_try_kick_at = 0;
    }
    return ESP_OK;
}

static esp_err_t status_get(httpd_req_t *req)
{
    char dev[80], msg[96], json[280];
    json_str(dev, sizeof(dev), s_ap_ssid);
    switch (s_try) {
    case TRY_CONNECTING:
        snprintf(json, sizeof(json), "{\"device\":\"%s\",\"state\":\"connecting\"}", dev);
        break;
    case TRY_OK: {
        char ip[16] = "";
        captive_wifi_get_ip(ip, sizeof(ip));
        snprintf(json, sizeof(json), "{\"device\":\"%s\",\"state\":\"ok\",\"ip\":\"%s\"}", dev, ip);
        break;
    }
    case TRY_FAILED: {
        int reason = s_try_reason;
        const char *t = reason_text(reason);
        if (t) {
            strlcpy(msg, t, sizeof(msg));
        } else {
            snprintf(msg, sizeof(msg), "Not connected (reason %d). Try again.", reason);
        }
        snprintf(json, sizeof(json), "{\"device\":\"%s\",\"state\":\"failed\",\"msg\":\"%s\"}",
                 dev, msg);
        break;
    }
    default:
        snprintf(json, sizeof(json), "{\"device\":\"%s\",\"state\":\"idle\"}", dev);
        break;
    }
    return send_json(req, json);
}

/* Any other URL (the phone's connectivity checks included) is sent to the
 * portal page; iOS needs a body in the response to show the sign-in sheet. */
static esp_err_t redirect_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", PORTAL_URI);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "Redirect to the Wi-Fi setup page");
}

static esp_err_t http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.max_open_sockets = 5;
    cfg.lru_purge_enable = true;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        s_httpd = NULL;
        return err;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",        .method = HTTP_GET,  .handler = page_get },
        { .uri = "/scan",    .method = HTTP_GET,  .handler = scan_get },
        { .uri = "/connect", .method = HTTP_POST, .handler = connect_post },
        { .uri = "/status",  .method = HTTP_GET,  .handler = status_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, redirect_404);
    /* redirected probes of the phones would otherwise flood the log */
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);
    return ESP_OK;
}

/* ----------------------------------------------------------- access point */

/* The SoftAP "<prefix>-xxxxxx" in `mode` (APSTA for the portal, AP for AP only), the radio started;
 * DHCP option 114 = `uri` (the sign-in page, or "no captive portal"). The idle count starts. */
static void ap_up(wifi_mode_t mode, const char *uri)
{
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = AP_MAX_CLIENTS;
    ap.ap.csa_count = 3;
    const char *pw = CONFIG_CAPTIVE_WIFI_AP_PASSWORD;
    if (strlen(pw) >= 8) {
        strlcpy((char *)ap.ap.password, pw, sizeof(ap.ap.password));
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        if (pw[0]) {
            ESP_LOGW(TAG, "AP password shorter than 8 characters, AP stays open");
        }
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }
    esp_wifi_set_mode(mode);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    s_clients = 0;
    s_idle_since = xTaskGetTickCount();
    if (!s_wifi_started) {
        esp_err_t err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
        }
        s_wifi_started = true;
    }

    /* DHCP option 114 (the server keeps the pointer: static strings only) */
    esp_netif_dhcps_stop(s_ap_netif);
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, (void *)uri, strlen(uri));
    esp_netif_dhcps_start(s_ap_netif);
}

/* The radio off (the portal time-out, the end of AP only). */
static void radio_off(void)
{
    s_wifi_started = false;                 /* before the stop: no reconnect on its disconnect */
    s_retry_at = 0;
    esp_wifi_stop();
    s_got_ip = false;
    s_clients = 0;
    if (s_connected) {
        s_connected = false;
        emit(CAPTIVE_WIFI_EVT_STA_DISCONNECTED);
    }
}

static void portal_stop(void);

#if CONFIG_CAPTIVE_WIFI_AP_ONLY
/* Access point only: the station and the portal end first. */
static void ap_start(void)
{
    if (s_ap_only) {
        return;
    }
    ESP_LOGI(TAG, "access point %s only (idle limit %lu s)", s_ap_ssid, (unsigned long)s_ap_idle_s);
    s_ap_only = true;                       /* stops STA auto-reconnect */
    s_retry_at = 0;
    s_bg_try = false;
    if (s_portal) {
        portal_stop();                      /* PORTAL_STOPPED; no STA_CONNECTED while s_ap_only */
    }
    if (s_wifi_started) {
        esp_wifi_disconnect();
    }
    s_got_ip = false;
    if (s_connected) {
        s_connected = false;
        emit(CAPTIVE_WIFI_EVT_STA_DISCONNECTED);
    }
    ap_up(WIFI_MODE_AP, NO_PORTAL_URI);
    emit(CAPTIVE_WIFI_EVT_AP_STARTED);
}
#endif

/* Access point only ends: radio off, AP_STOPPED. Returns whether it was running. */
static bool ap_stop(void)
{
    taskENTER_CRITICAL(&s_ap_lock);
    const bool was = s_ap_only;
    s_ap_only = false;
    taskEXIT_CRITICAL(&s_ap_lock);
    if (!was) {
        return false;
    }
    ESP_LOGI(TAG, "access point %s stopped", s_ap_ssid);
    radio_off();
    emit(CAPTIVE_WIFI_EVT_AP_STOPPED);
    return true;
}

/* ----------------------------------------------------------------- portal */

static void portal_start(void)
{
    if (s_portal) {
        return;
    }
    ESP_LOGI(TAG, "starting setup portal, AP %s", s_ap_ssid);
    s_portal = true;                        /* stops STA auto-reconnect */
    s_try = TRY_IDLE;
    s_stop_at = 0;
    s_bg_try = false;
    /* keep trying the stored network in the background (APSTA), one attempt per pause */
    s_retry_at = captive_wifi_has_credentials() ? retry_tick() : 0;
    if (s_wifi_started) {
        esp_wifi_disconnect();
    }

    ap_up(WIFI_MODE_APSTA, PORTAL_URI);     /* STA is needed for scanning */
    dns_start();
    http_start();
    emit(CAPTIVE_WIFI_EVT_PORTAL_STARTED);
}

/* Portal down, STA only. The app hears PORTAL_STOPPED first and STA_CONNECTED
 * after it, so whatever it starts on the connection (HomeKit on port 80) never
 * meets the portal's web server. */
static void portal_stop(void)
{
    if (!s_portal) {
        return;
    }
    ESP_LOGI(TAG, "stopping setup portal");
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    dns_stop();
    if (s_wifi_started) {
        esp_wifi_set_mode(WIFI_MODE_STA);
    }
    s_portal = false;
    s_try = TRY_IDLE;
    s_stop_at = 0;
    s_bg_try = false;
    if (s_got_ip) {
        s_retry_at = 0;
    }
    emit(CAPTIVE_WIFI_EVT_PORTAL_STOPPED);
    if (s_got_ip && !s_connected && !s_ap_only) {
        s_connected = true;
        emit(CAPTIVE_WIFI_EVT_STA_CONNECTED);
    }
}

/* Runs the portal start/stop and its timeouts outside the event loop task,
 * whose stack is too small for the web server calls. */
static void worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        cmd_t cmd;
        if (xQueueReceive(s_cmd, &cmd, pdMS_TO_TICKS(WORKER_PERIOD_MS)) == pdTRUE) {
            if (cmd == CMD_PORTAL_START) {
                portal_start();
            } else if (cmd == CMD_PORTAL_STOP) {
                portal_stop();
            }
#if CONFIG_CAPTIVE_WIFI_AP_ONLY
            else if (cmd == CMD_AP_START) {
                ap_start();
            }
#endif
            continue;
        }
        TickType_t now = xTaskGetTickCount();

        /* access point only: no client for the idle limit → down */
        if (s_ap_only) {
            const uint32_t idle_s = s_ap_idle_s;
            if (idle_s && s_clients == 0 && now - s_idle_since >= pdMS_TO_TICKS(idle_s * 1000u) && ap_stop()) {
                ESP_LOGI(TAG, "access point: no client for %lu s", (unsigned long)idle_s);
                emit(CAPTIVE_WIFI_EVT_AP_TIMEOUT);
            }
            continue;
        }
        TickType_t retry_at = s_retry_at;
        bool retry_due = retry_at && s_wifi_started && (int32_t)(now - retry_at) >= 0;

        if (!s_portal) {
            /* pause after a burst of failed attempts is over: next burst */
            if (retry_due) {
                s_retry_at = 0;
                ESP_LOGI(TAG, "retrying the stored network");
                esp_wifi_connect();
            }
            continue;
        }
        if (s_try_cfg_pending) {
            if (s_try != TRY_CONNECTING) {
                s_try_cfg_pending = false;
            } else if (sta_set_config(s_try_ssid, s_try_pass) == ESP_OK) {
                s_try_cfg_pending = false;
                s_try_kick_at = 0;
                ESP_LOGI(TAG, "portal: starting the attempt to %s", s_try_ssid);
                esp_wifi_connect();
            }
        }
        TickType_t kick_at = s_try_kick_at;
        if (kick_at && (int32_t)(now - kick_at) >= 0) {
            s_try_kick_at = 0;              /* one call only */
            if (s_try == TRY_CONNECTING) {
                ESP_LOGI(TAG, "portal: starting the attempt to %s", s_try_ssid);
                esp_wifi_connect();
            }
        }
        if (s_try == TRY_CONNECTING &&
            now - s_try_started > pdMS_TO_TICKS(CONNECT_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "portal: no connection to %s", s_try_ssid);
            esp_wifi_disconnect();
            s_restore_pending = true;
            s_try = TRY_FAILED;
            emit(CAPTIVE_WIFI_EVT_PORTAL_CONNECT_FAILED);
        }
        /* the page's network did not connect: the stored network goes back into the driver
         * (and NVS); retried each period while the driver still refuses it */
        if (s_restore_pending && s_try != TRY_CONNECTING) {
            if (esp_wifi_set_config(WIFI_IF_STA, &s_saved) == ESP_OK) {
                s_restore_pending = false;
                if (s_saved.sta.ssid[0]) {
                    ESP_LOGI(TAG, "portal: the stored network %s is kept", (char *)s_saved.sta.ssid);
                }
            }
        }
        if (s_stop_at && (int32_t)(now - s_stop_at) >= 0) {
            portal_stop();
            continue;
        }
#if CONFIG_CAPTIVE_WIFI_PORTAL_IDLE_MIN > 0
        /* no network stored and no phone for the idle limit: the portal closes, the radio goes off */
        if (!s_saved.sta.ssid[0] && s_clients == 0 && s_try != TRY_CONNECTING &&
            s_try != TRY_OK && !s_restore_pending && now - s_idle_since >= PORTAL_IDLE) {
            ESP_LOGI(TAG, "portal: no client for %d min, radio off", CONFIG_CAPTIVE_WIFI_PORTAL_IDLE_MIN);
            portal_stop();
            radio_off();
            emit(CAPTIVE_WIFI_EVT_PORTAL_TIMEOUT);
            continue;
        }
#endif
        /* portal open: the stored network is never given up, one attempt per pause.
         * Not while the page's own attempt runs or a successful one is closing. */
        if (retry_due && s_try != TRY_CONNECTING && s_try != TRY_OK && !s_bg_try &&
            !s_restore_pending) {
            s_retry_at = 0;
            if (s_saved.sta.ssid[0]) {      /* the driver holds it (put back after a failed page attempt) */
                ESP_LOGI(TAG, "portal: trying the stored network %s", (char *)s_saved.sta.ssid);
                s_bg_try = true;
                esp_wifi_connect();
            }                               /* else nothing stored any more */
        }
    }
}

static void post(cmd_t cmd)
{
    if (s_cmd) {
        xQueueSend(s_cmd, &cmd, 0);
    }
}

/* ----------------------------------------------------------------- events */

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_portal && !s_ap_only) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        s_clients++;
        if (s_ap_only) {
            ESP_LOGI(TAG, "access point: a client joined (%d)", s_clients);
            emit(CAPTIVE_WIFI_EVT_AP_CLIENT_CONNECTED);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_clients > 0) {
            s_clients--;
        }
        if (s_clients == 0) {
            s_idle_since = xTaskGetTickCount();
        }
        if (s_ap_only) {
            ESP_LOGI(TAG, "access point: a client left (%d)", s_clients);
            emit(CAPTIVE_WIFI_EVT_AP_CLIENT_DISCONNECTED);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        if (!s_try_cfg_pending) {
            s_try_kick_at = 0;              /* the station associated: nothing left to start */
        }
        esp_netif_create_ip6_linklocal(s_sta_netif);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_ap_only) {
            return;                         /* a late IP of the station that is being ended */
        }
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&e->ip_info.ip));
        s_got_ip = true;
        s_ever_connected = true;
        s_fail_count = 0;
        s_retry_at = 0;
        if (s_portal) {
            wifi_ap_record_t ap;
            if (s_try == TRY_CONNECTING && esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
                strncmp((char *)ap.ssid, s_try_ssid, sizeof(ap.ssid)) != 0) {
                /* the interrupted attempt (old config) connected: the page's choice wins */
                ESP_LOGW(TAG, "portal: connected to %s instead of %s, switching", (char *)ap.ssid,
                         s_try_ssid);
                s_try_cfg_pending = true;   /* the worker sets the page's network, then connects */
                esp_wifi_disconnect();
                return;
            }
            if (s_try == TRY_CONNECTING) {
                /* the page's network, already stored by sta_set_config(), is now the stored one */
                esp_wifi_get_config(WIFI_IF_STA, &s_saved);
                s_try = TRY_OK;
                s_stop_at = xTaskGetTickCount() + pdMS_TO_TICKS(STOP_DELAY_MS);
            } else if (s_bg_try) {
                /* the stored network is back: close the portal right away */
                ESP_LOGI(TAG, "portal: stored network is back");
                s_bg_try = false;
                post(CMD_PORTAL_STOP);
            }
            /* STA_CONNECTED is sent once the portal is down */
        } else if (!s_connected) {
            s_connected = true;
            emit(CAPTIVE_WIFI_EVT_STA_CONNECTED);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        s_got_ip = false;
        if (s_connected) {
            s_connected = false;
            emit(CAPTIVE_WIFI_EVT_STA_DISCONNECTED);
        }
        if (!s_wifi_started || s_ap_only) {
            return;                         /* captive_wifi_stop(), the access point only */
        }
        if (s_portal) {
            /* the attempt started from the page is retried a few times */
            if (s_try == TRY_CONNECTING && s_try_cfg_pending) {
                /* end of the interrupted attempt (old config): not a try of the page's network */
            } else if (s_try == TRY_CONNECTING && e->reason != WIFI_REASON_ASSOC_LEAVE) {
                s_try_kick_at = 0;          /* an attempt ran and failed: retried right here */
                s_try_reason = e->reason;
                if (++s_try_disconnects >= CONNECT_TRIES) {
                    const char *t = reason_text(e->reason);
                    ESP_LOGW(TAG, "portal: %s failed, reason %d%s%s%s", s_try_ssid, e->reason,
                             t ? " (" : "", t ? t : "", t ? ")" : "");
                    s_restore_pending = true;
                    s_try = TRY_FAILED;
                    emit(CAPTIVE_WIFI_EVT_PORTAL_CONNECT_FAILED);
                } else {
                    esp_wifi_connect();
                }
            } else if (s_bg_try) {
                /* background attempt of the stored network failed: next one after the pause */
                s_bg_try = false;
                s_retry_at = retry_tick();
            }
            return;
        }
        s_fail_count++;
        if (!s_ever_connected && s_fail_count >= CONFIG_CAPTIVE_WIFI_MAX_RETRIES) {
            /* the stored network never answered since boot: open the portal for the user;
             * the stored network keeps being tried in the background */
            ESP_LOGI(TAG, "disconnected (%d, reason %d), starting the portal", s_fail_count, e->reason);
            post(CMD_PORTAL_START);
            return;
        }
        if (s_fail_count % RETRY_BURST == 0) {
            /* never give up, but pause between bursts (a restarting router needs time) */
            ESP_LOGI(TAG, "disconnected (%d, reason %d), next attempt in %d s",
                     s_fail_count, e->reason, CONFIG_CAPTIVE_WIFI_RETRY_PAUSE_S);
            s_retry_at = retry_tick();
            return;
        }
        ESP_LOGI(TAG, "disconnected (%d, reason %d), reconnecting", s_fail_count, e->reason);
        esp_wifi_connect();
    }
}

/* -------------------------------------------------------------------- API */

esp_err_t captive_wifi_init(const char *hostname, captive_wifi_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (hostname) {
        esp_netif_set_hostname(s_sta_netif, hostname);
    }

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BASE);        /* the device's own MAC: the same as on its label / serial */
    /* "<prefix>-xxxxxx": 24 + 1 + 6 characters + NUL fit s_ap_ssid[32] */
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%.24s-%02x%02x%02x",
             CONFIG_CAPTIVE_WIFI_AP_SSID_PREFIX, mac[3], mac[4], mac[5]);

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);  /* the default: the driver keeps the network in NVS */

    s_cmd = xQueueCreate(4, sizeof(cmd_t));
    if (!s_cmd || xTaskCreate(worker_task, "cwifi", 4096, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t captive_wifi_start(void)
{
    ap_stop();                              /* the access point only ends (radio off) */
    s_fail_count = 0;
    s_retry_at = 0;
    s_ever_connected = false;
    s_restore_pending = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    memset(&s_saved, 0, sizeof(s_saved));
    esp_wifi_get_config(WIFI_IF_STA, &s_saved);
    s_saved_loaded = true;
    if (s_saved.sta.ssid[0] == 0) {
        ESP_LOGI(TAG, "no stored network");
        post(CMD_PORTAL_START);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "connecting to %s", (char *)s_saved.sta.ssid);
    esp_err_t err = esp_wifi_start();
    s_wifi_started = (err == ESP_OK);
    return err;
}

esp_err_t captive_wifi_stop(void)
{
    if (ap_stop()) {
        return ESP_OK;                      /* radio off, AP_STOPPED */
    }
    portal_stop();
    s_wifi_started = false;                 /* before the stop: no reconnect on its disconnect */
    s_retry_at = 0;
    esp_err_t err = esp_wifi_stop();
    s_got_ip = false;
    s_clients = 0;
    if (s_connected) {
        s_connected = false;
        emit(CAPTIVE_WIFI_EVT_STA_DISCONNECTED);
    }
    return err;
}

esp_err_t captive_wifi_start_ap(uint32_t idle_s)
{
#if CONFIG_CAPTIVE_WIFI_AP_ONLY
    if (!s_cmd) {
        return ESP_ERR_INVALID_STATE;       /* captive_wifi_init() first */
    }
    s_ap_idle_s = idle_s;
    post(CMD_AP_START);
    return ESP_OK;
#else
    (void)idle_s;
    return ESP_ERR_NOT_SUPPORTED;           /* CONFIG_CAPTIVE_WIFI_AP_ONLY is off */
#endif
}

bool captive_wifi_ap_active(void)
{
    return s_ap_only;
}

int captive_wifi_ap_clients(void)
{
    return s_clients;
}

bool captive_wifi_is_connected(void)
{
    return s_connected;
}

bool captive_wifi_portal_active(void)
{
    return s_portal;
}

const char *captive_wifi_ap_ssid(void)
{
    return s_ap_ssid;
}

esp_err_t captive_wifi_get_ip(char *buf, size_t len)
{
    if (!s_got_ip || !s_sta_netif) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_netif_ip_info_t ip;
    esp_err_t err = esp_netif_get_ip_info(s_sta_netif, &ip);
    if (err == ESP_OK) {
        snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
    }
    return err;
}

const char *captive_wifi_portal_ip(void)
{
    return "192.168.4.1";
}

int captive_wifi_rssi(void)
{
    wifi_ap_record_t ap;
    if (!s_got_ip || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
}
