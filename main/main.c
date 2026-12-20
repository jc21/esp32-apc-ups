// APC Back-UPS (USB HID) monitor: WiFi + web config + webhook / MQTT / GPIO-relay actions.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "mbedtls/base64.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "hidparse.h"

static const char *TAG = "apc";

/* ---------- config: one JSON object persisted as a string in NVS ---------- */
static cJSON *cfg;
static const char *KEYS[] = {"ssid", "wifi_pass", "web_pass", "webhook_url", "mqtt_uri", "mqtt_user",
                             "mqtt_pass", "mqtt_topic", "relay_gpio", "relay_active_high", NULL};
static const char *SECRETS[] = {"wifi_pass", "web_pass", "mqtt_pass", NULL};

static bool in_list(const char **l, const char *k) { for (; *l; l++) if (!strcmp(*l, k)) return true; return false; }
static const char *cs(const char *k) { cJSON *i = cJSON_GetObjectItem(cfg, k); return cJSON_IsString(i) ? i->valuestring : ""; }
static int ci(const char *k, int d) { cJSON *i = cJSON_GetObjectItem(cfg, k); return cJSON_IsNumber(i) ? i->valueint : d; }

static void cfg_load(void) {
    nvs_handle_t h; char *s = NULL; size_t n = 0;
    if (nvs_open("apc", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_get_str(h, "cfg", NULL, &n) == ESP_OK && (s = malloc(n)) && nvs_get_str(h, "cfg", s, &n) == ESP_OK) cfg = cJSON_Parse(s);
        free(s); nvs_close(h);
    }
    if (!cfg) cfg = cJSON_CreateObject();
    if (!cJSON_HasObjectItem(cfg, "web_pass")) cJSON_AddStringToObject(cfg, "web_pass", "admin");
    if (!cJSON_HasObjectItem(cfg, "mqtt_topic")) cJSON_AddStringToObject(cfg, "mqtt_topic", "apc-ups");
    if (!cJSON_HasObjectItem(cfg, "relay_gpio")) cJSON_AddNumberToObject(cfg, "relay_gpio", -1);
    if (!cJSON_HasObjectItem(cfg, "relay_active_high")) cJSON_AddNumberToObject(cfg, "relay_active_high", 1);
}
static void cfg_save(void) {
    nvs_handle_t h; char *s = cJSON_PrintUnformatted(cfg);
    if (nvs_open("apc", NVS_READWRITE, &h) == ESP_OK) { nvs_set_str(h, "cfg", s); nvs_commit(h); nvs_close(h); }
    free(s);
}
// usable output pins on S3-N16R8: not USB(19,20), flash/PSRAM(26-37), straps(0,3,45,46), nonexistent(22-25)
static bool gpio_ok(int g) { return g == -1 || (g >= 1 && g <= 48 && g != 3 && g != 19 && g != 20 && !(g >= 22 && g <= 37) && g != 45 && g != 46); }

/* ---------- UPS state ---------- */
typedef struct { bool valid; int charge, runtime, ac, chg, dis, below; } ups_t;
static ups_t ups = {.charge = -1, .runtime = -1, .ac = -1, .chg = -1, .dis = -1, .below = -1};
static char ip[16] = "";

static int *slot(uint16_t u) {
    switch (u) { case 0x66: return &ups.charge; case 0x68: return &ups.runtime; case 0xD0: return &ups.ac;
                 case 0x44: return &ups.chg; case 0x45: return &ups.dis; case 0x42: return &ups.below; }
    return NULL;
}
static bool on_batt(const ups_t *u) { return u->ac == 0 || u->dis == 1; }

static char *json_state(const char *ev, const ups_t *u) {
    cJSON *o = cJSON_CreateObject();
    if (ev) cJSON_AddStringToObject(o, "event", ev);
    cJSON_AddBoolToObject(o, "usb", u->valid);
    if (u->charge >= 0) cJSON_AddNumberToObject(o, "battery_pct", u->charge);
    if (u->runtime >= 0) { cJSON_AddNumberToObject(o, "runtime_s", u->runtime); cJSON_AddNumberToObject(o, "runtime_m", u->runtime / 60); }
    cJSON_AddBoolToObject(o, "on_battery", on_batt(u));
    cJSON_AddBoolToObject(o, "low_battery", u->below == 1);
    if (u->chg >= 0) cJSON_AddBoolToObject(o, "charging", u->chg == 1);
    char *s = cJSON_PrintUnformatted(o); cJSON_Delete(o); return s;
}

/* ---------- actions (run in their own task so slow HTTP never stalls polling) ---------- */
typedef struct { char name[16]; ups_t s; } ev_t;
static QueueHandle_t evq;
static esp_mqtt_client_handle_t mqtt;
static volatile bool mqtt_up;
static void mqtt_ev(void *a, esp_event_base_t b, int32_t id, void *d) {
    if (id == MQTT_EVENT_CONNECTED) mqtt_up = true; else if (id == MQTT_EVENT_DISCONNECTED) mqtt_up = false;
}

static void fire(const char *name) { ev_t e = {.s = ups}; strlcpy(e.name, name, sizeof e.name); xQueueSend(evq, &e, 0); }

static void relay_apply(bool ob) {
    int g = ci("relay_gpio", -1); if (g < 0) return;
    gpio_set_level(g, ob == (ci("relay_active_high", 1) != 0));
}
static void relay_init(void) {
    int g = ci("relay_gpio", -1); if (g < 0 || !gpio_ok(g)) { cJSON_ReplaceItemInObject(cfg, "relay_gpio", cJSON_CreateNumber(-1)); return; }
    gpio_reset_pin(g); gpio_set_direction(g, GPIO_MODE_OUTPUT); relay_apply(false);
}
static void webhook(const char *js) {
    const char *u = cs("webhook_url"); if (!*u) return;
    esp_http_client_config_t c = {.url = u, .method = HTTP_METHOD_POST, .timeout_ms = 5000, .crt_bundle_attach = esp_crt_bundle_attach};
    esp_http_client_handle_t h = esp_http_client_init(&c);
    esp_http_client_set_header(h, "Content-Type", "application/json");
    esp_http_client_set_post_field(h, js, strlen(js));
    esp_err_t e = esp_http_client_perform(h); // ponytail: single attempt, add retry/backoff if the network flaps during outages
    ESP_LOGI(TAG, "webhook: %s status=%d", esp_err_to_name(e), esp_http_client_get_status_code(h));
    esp_http_client_cleanup(h);
}
static void mqtt_pub(const char *sub, const char *js, int retain) {
    if (!mqtt) return;
    char t[96]; snprintf(t, sizeof t, "%s/%s", cs("mqtt_topic"), sub);
    esp_mqtt_client_publish(mqtt, t, js, 0, 1, retain);
}
static void act_task(void *a) {
    ev_t e;
    for (;;) {
        xQueueReceive(evq, &e, portMAX_DELAY);
        char *js = json_state(e.name, &e.s);
        mqtt_pub("state", js, 1);
        if (strcmp(e.name, "state")) {           // "state" = periodic heartbeat, MQTT only
            mqtt_pub("event", js, 0);
            webhook(js);
            if (!strcmp(e.name, "on_battery")) relay_apply(true);
            else if (!strcmp(e.name, "mains_restored")) relay_apply(false);
        }
        free(js);
    }
}

/* ---------- USB HID: read the UPS ---------- */
static hid_host_device_handle_t dev, new_dev;
static volatile bool gone;
static TaskHandle_t ups_th;
static hfld_t flds[HFLD_MAX]; static int nflds;

static void hid_iface_cb(hid_host_device_handle_t h, const hid_host_interface_event_t ev, void *arg) {
    if (ev == HID_HOST_INTERFACE_EVENT_DISCONNECTED) gone = true;
}
static void hid_drv_cb(hid_host_device_handle_t h, const hid_host_driver_event_t ev, void *arg) {
    if (ev == HID_HOST_DRIVER_EVENT_CONNECTED && !dev) { new_dev = h; xTaskNotifyGive(ups_th); }
}

static void poll_ups(void) {
    bool done[2][256] = {{0}}; int ok = 0, ns = 0; int *seen[8];
    for (int i = 0; i < nflds; i++) {
        hfld_t *f = &flds[i]; int t = f->type == 3;
        if (done[t][f->id]) continue;
        done[t][f->id] = true;
        uint8_t buf[64]; size_t len = sizeof buf;
        if (hid_class_request_get_report(dev, f->type, f->id, buf, &len) != ESP_OK) continue;
        ok++;
        const uint8_t *p = buf; size_t pl = len;
        if (f->id && pl && p[0] == f->id) { p++; pl--; } // numbered reports are prefixed with their id
        for (int j = 0; j < nflds; j++) {
            uint32_t v; hfld_t *g = &flds[j]; int *sl = slot(g->usage);
            if (g->id != f->id || g->type != f->type || !hbits(p, pl, g->off, g->size, &v)) continue;
            bool dup = false; for (int k = 0; k < ns; k++) dup |= seen[k] == sl;
            if (dup) continue;                       // descriptor lists some values twice: first one wins
            if (ns < 8) seen[ns++] = sl;
            *sl = v;
        }
    }
    ups.valid = ok > 0;
    static char last[96]; char cur[96];
    snprintf(cur, sizeof cur, "reports=%d charge=%d runtime=%d ac=%d charging=%d discharging=%d low=%d", ok, ups.charge, ups.runtime, ups.ac, ups.chg, ups.dis, ups.below);
    if (strcmp(cur, last)) { strcpy(last, cur); ESP_LOGI(TAG, "%s", cur); }
}

static void evaluate(void) {
    static bool have, cur_ob, cur_low; static int c_ob, c_low;
    if (!ups.valid) return;
    bool ob = on_batt(&ups), low = ups.below == 1;
    if (!have) { have = true; cur_ob = ob; cur_low = low; relay_apply(ob); return; }
    // a change must be seen on 2 consecutive polls (debounce)
    c_ob = ob != cur_ob ? c_ob + 1 : 0;
    if (c_ob >= 2) { cur_ob = ob; c_ob = 0; fire(ob ? "on_battery" : "mains_restored"); }
    c_low = low != cur_low ? c_low + 1 : 0;
    if (c_low >= 2) { cur_low = low; c_low = 0; if (low) fire("low_battery"); }
}

static void confirm_task(void *a) {   // bad OTA image that crashes before this -> bootloader rolls back to the old one
    vTaskDelay(pdMS_TO_TICKS(20000)); esp_ota_mark_app_valid_cancel_rollback(); vTaskDelete(NULL);
}
static void ups_task(void *a) {
    int tick = 0;
    for (;;) {
        if (!dev) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            hid_host_device_config_t dc = {.callback = hid_iface_cb, .callback_arg = NULL};
            size_t dl = 0;
            if (hid_host_device_open(new_dev, &dc) != ESP_OK) continue;
            uint8_t *desc = hid_host_get_report_descriptor(new_dev, &dl);  // owned by the driver
            if (!desc) { hid_host_device_close(new_dev); continue; }
            ESP_LOGI(TAG, "HID report descriptor (%d bytes):", (int)dl);
            ESP_LOG_BUFFER_HEX(TAG, desc, dl);   // paste this if parsing ever needs debugging
            nflds = hid_parse(desc, dl, flds, HFLD_MAX);
            for (int i = 0; i < nflds; i++) ESP_LOGI(TAG, "usage 0x%02X: id=0x%02X type=%d bit %d len %d", flds[i].usage, flds[i].id, flds[i].type, flds[i].off, flds[i].size);
            if (!nflds) { hid_host_device_close(new_dev); continue; }
            gone = false; dev = new_dev;
            continue;
        }
        if (gone) { hid_host_device_close(dev); dev = NULL; ups.valid = false; ESP_LOGW(TAG, "UPS USB disconnected"); continue; }
        poll_ups();
        evaluate();
        if (++tick % 30 == 0) fire("state");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
static void usb_lib_task(void *a) {
    for (;;) { uint32_t f; usb_host_lib_handle_events(portMAX_DELAY, &f); if (f & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all(); }
}

/* ---------- WiFi: STA, with a setup AP if unconfigured or unreachable ---------- */
static bool ap_on; static int retries;
static void start_ap(void) {
    wifi_config_t ac = {0};
    strcpy((char *)ac.ap.ssid, "APC-UPS-Setup"); ac.ap.ssid_len = strlen("APC-UPS-Setup");
    strcpy((char *)ac.ap.password, "apc-ups-setup"); ac.ap.max_connection = 2; ac.ap.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_mode(WIFI_MODE_APSTA); esp_wifi_set_config(WIFI_IF_AP, &ac); ap_on = true;
}
static void wifi_ev(void *a, esp_event_base_t b, int32_t id, void *d) {
    if (b == WIFI_EVENT && id == WIFI_EVENT_STA_START) { if (*cs("ssid")) esp_wifi_connect(); }
    else if (b == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) { if (!ap_on && ++retries >= 5) start_ap(); esp_wifi_connect(); }
    else if (b == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = d; snprintf(ip, sizeof ip, IPSTR, IP2STR(&e->ip_info.ip));
        retries = 0; if (ap_on) { esp_wifi_set_mode(WIFI_MODE_STA); ap_on = false; }
        ESP_LOGI(TAG, "got ip %s", ip);
    }
}
static void wifi_start(void) {
    esp_netif_t *sta = esp_netif_create_default_wifi_sta(); esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(sta, "apc-ups");
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT(); esp_wifi_init(&ic);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev, NULL);
    wifi_config_t sc = {0};
    strlcpy((char *)sc.sta.ssid, cs("ssid"), sizeof sc.sta.ssid);
    strlcpy((char *)sc.sta.password, cs("wifi_pass"), sizeof sc.sta.password);
    esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_set_config(WIFI_IF_STA, &sc); esp_wifi_start();
    if (!*cs("ssid")) start_ap();
}

/* ---------- web UI ---------- */
extern const char index_start[] asm("_binary_index_html_start");
extern const char index_end[] asm("_binary_index_html_end");
extern const char settings_start[] asm("_binary_settings_html_start");
extern const char settings_end[] asm("_binary_settings_html_end");
extern const char style_start[] asm("_binary_style_css_start");
extern const char style_end[] asm("_binary_style_css_end");
typedef struct { const char *type, *s, *e; } asset_t;
static const asset_t A_INDEX = {"text/html", index_start, index_end}, A_SETTINGS = {"text/html", settings_start, settings_end},
                     A_STYLE = {"text/css", style_start, style_end};

static bool auth(httpd_req_t *req) {   // HTTP basic auth, user "admin"
    char want[96] = "Basic ", cred[64], got[128]; size_t n;
    snprintf(cred, sizeof cred, "admin:%s", cs("web_pass"));
    mbedtls_base64_encode((uint8_t *)want + 6, sizeof want - 6, &n, (uint8_t *)cred, strlen(cred)); want[6 + n] = 0;
    if (httpd_req_get_hdr_value_str(req, "Authorization", got, sizeof got) == ESP_OK && !strcmp(got, want)) return true;
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"apc-ups\"");
    httpd_resp_send(req, "auth required", HTTPD_RESP_USE_STRLEN);
    return false;
}
static esp_err_t send_json(httpd_req_t *req, char *s) {
    httpd_resp_set_type(req, "application/json"); httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN); free(s); return ESP_OK;
}
static esp_err_t h_asset(httpd_req_t *req) {   // user_ctx = asset_t; the -1 drops the NUL EMBED_TXTFILES appends
    if (!auth(req)) return ESP_OK;
    const asset_t *a = req->user_ctx;
    httpd_resp_set_type(req, a->type); return httpd_resp_send(req, a->s, a->e - a->s - 1);
}
static esp_err_t h_status(httpd_req_t *req) {
    if (!auth(req)) return ESP_OK;
    char *j = json_state(NULL, &ups); cJSON *o = cJSON_Parse(j); free(j); cJSON_AddStringToObject(o, "ip", ip);
    const esp_app_desc_t *d = esp_ota_get_app_description();
    char fw[96]; snprintf(fw, sizeof fw, "%s (%s %s)", d->version, d->date, d->time); cJSON_AddStringToObject(o, "fw", fw); cJSON_AddStringToObject(o, "version", d->version);
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    wifi_ap_record_t ap; if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) cJSON_AddNumberToObject(o, "wifi_rssi", ap.rssi);
    if (mqtt) cJSON_AddBoolToObject(o, "mqtt_connected", mqtt_up);
    char *s = cJSON_PrintUnformatted(o); cJSON_Delete(o); return send_json(req, s);
}
static esp_err_t h_cfg_get(httpd_req_t *req) {
    if (!auth(req)) return ESP_OK;
    cJSON *o = cJSON_Duplicate(cfg, 1);
    for (const char **k = SECRETS; *k; k++) cJSON_ReplaceItemInObject(o, *k, cJSON_CreateString("")); // never send secrets back
    char *s = cJSON_PrintUnformatted(o); cJSON_Delete(o); return send_json(req, s);
}
static esp_err_t h_cfg_post(httpd_req_t *req) {
    if (!auth(req)) return ESP_OK;
    char body[1024]; int n = 0, r;
    if (req->content_len >= sizeof body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too big");
    while (n < (int)req->content_len && (r = httpd_req_recv(req, body + n, req->content_len - n)) > 0) n += r;
    body[n] = 0;
    cJSON *in = cJSON_Parse(body);
    if (!in) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
    if (cJSON_IsNumber(cJSON_GetObjectItem(in, "relay_gpio")) && !gpio_ok(cJSON_GetObjectItem(in, "relay_gpio")->valueint)) {
        cJSON_Delete(in); return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unusable relay GPIO");
    }
    for (cJSON *i = in->child; i; i = i->next) {
        if (!i->string || !in_list(KEYS, i->string) || !(cJSON_IsString(i) || cJSON_IsNumber(i))) continue;
        if (in_list(SECRETS, i->string) && !*i->valuestring) continue;  // blank secret = keep existing
        cJSON_DeleteItemFromObject(cfg, i->string); cJSON_AddItemToObject(cfg, i->string, cJSON_Duplicate(i, 1));
    }
    cJSON_Delete(in); cfg_save();
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(500)); esp_restart();   // settings apply on boot
    return ESP_OK;
}
static esp_err_t bad(httpd_req_t *req, const char *msg) {
    httpd_resp_set_status(req, "400 Bad Request"); return httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
}
// POST raw .bin body. ponytail: no image signing - anyone with the web password can flash; add secure boot/signature check if exposed beyond the LAN.
static esp_err_t h_ota(httpd_req_t *req) {
    if (!auth(req)) return ESP_OK;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || !req->content_len || req->content_len > part->size) return bad(req, "bad size");
    esp_ota_handle_t h;
    if (esp_ota_begin(part, req->content_len, &h) != ESP_OK) return bad(req, "cannot start update");
    char *buf = malloc(4096); if (!buf) { esp_ota_abort(h); return bad(req, "out of memory"); }
    size_t left = req->content_len; int stalls = 0; esp_err_t err = ESP_OK; bool first = true;
    while (left > 0 && err == ESP_OK) {
        int r = httpd_req_recv(req, buf, left < 4096 ? left : 4096);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stalls < 5) continue;
        if (r <= 0) { err = ESP_FAIL; break; }
        stalls = 0;
        if (first && (uint8_t)buf[0] != 0xE9) { err = ESP_ERR_INVALID_ARG; break; }   // not an ESP image
        first = false; err = esp_ota_write(h, buf, r); left -= r;
    }
    free(buf);
    if (err != ESP_OK) { esp_ota_abort(h); ESP_LOGW(TAG, "ota failed: %s", esp_err_to_name(err)); return bad(req, "upload failed or not a firmware image"); }
    if (esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) return bad(req, "image rejected (wrong chip or corrupt)");
    ESP_LOGI(TAG, "ota ok, rebooting into %s", part->label);
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(500)); esp_restart();
    return ESP_OK;
}
static esp_err_t h_test_mqtt(httpd_req_t *req) {  // independent of the UPS: publishes <topic>/test
    if (!auth(req)) return ESP_OK;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "configured", mqtt != NULL);
    cJSON_AddBoolToObject(o, "connected", mqtt_up);
    if (mqtt && mqtt_up) {
        char t[96], m[64]; snprintf(t, sizeof t, "%s/test", cs("mqtt_topic")); snprintf(m, sizeof m, "{\"event\":\"test\",\"uptime_s\":%lld}", (long long)(esp_timer_get_time() / 1000000));
        cJSON_AddBoolToObject(o, "published", esp_mqtt_client_publish(mqtt, t, m, 0, 1, 0) >= 0);
        cJSON_AddStringToObject(o, "topic", t);
    }
    char *j = cJSON_PrintUnformatted(o); cJSON_Delete(o); return send_json(req, j);
}
static esp_err_t h_test(httpd_req_t *req) {
    if (!auth(req)) return ESP_OK;
    fire("test"); return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}
static void web_start(void) {
    httpd_config_t c = HTTPD_DEFAULT_CONFIG(); c.stack_size = 6144; c.max_uri_handlers = 12; c.recv_wait_timeout = 10; httpd_handle_t s;
    httpd_start(&s, &c);
    httpd_uri_t u[] = {{"/", HTTP_GET, h_asset, (void *)&A_INDEX}, {"/settings", HTTP_GET, h_asset, (void *)&A_SETTINGS}, {"/style.css", HTTP_GET, h_asset, (void *)&A_STYLE}, {"/api/status", HTTP_GET, h_status}, {"/api/config", HTTP_GET, h_cfg_get},
                       {"/api/config", HTTP_POST, h_cfg_post}, {"/api/test", HTTP_POST, h_test}, {"/api/test_mqtt", HTTP_POST, h_test_mqtt}, {"/api/ota", HTTP_POST, h_ota}};
    for (int i = 0; i < 9; i++) httpd_register_uri_handler(s, &u[i]);
}

void app_main(void) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }
    cfg_load(); relay_init();
    esp_netif_init(); esp_event_loop_create_default();
    wifi_start(); web_start();

    if (*cs("mqtt_uri")) {
        esp_mqtt_client_config_t mc = {.broker.address.uri = cs("mqtt_uri"),
            .credentials.username = *cs("mqtt_user") ? cs("mqtt_user") : NULL,
            .credentials.authentication.password = *cs("mqtt_pass") ? cs("mqtt_pass") : NULL};
        mqtt = esp_mqtt_client_init(&mc);
        esp_mqtt_client_register_event(mqtt, MQTT_EVENT_ANY, mqtt_ev, NULL); esp_mqtt_client_start(mqtt);
    }
    evq = xQueueCreate(8, sizeof(ev_t));
    xTaskCreate(act_task, "act", 6144, NULL, 4, NULL);

    usb_host_config_t uc = {.skip_phy_setup = false, .intr_flags = ESP_INTR_FLAG_LEVEL1};
    ESP_ERROR_CHECK(usb_host_install(&uc));
    xTaskCreate(usb_lib_task, "usb", 4096, NULL, 5, NULL);
    xTaskCreate(ups_task, "ups", 6144, NULL, 5, &ups_th);
    hid_host_driver_config_t hc = {.create_background_task = true, .task_priority = 5, .stack_size = 4096, .core_id = 0,
                                   .callback = hid_drv_cb, .callback_arg = NULL};
    ESP_ERROR_CHECK(hid_host_install(&hc));
    xTaskCreate(confirm_task, "ota_ok", 2048, NULL, 1, NULL);
}
