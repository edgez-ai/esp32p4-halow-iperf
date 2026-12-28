// SPDX-License-Identifier: Apache-2.0
#include "esp_check.h"
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_hosted.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "nvs_flash.h"
#include "protocomm_ble.h"
#include "protocomm_security1.h"
#include "wifi_config.pb-c.h"
#include "wifi_scan.pb-c.h"
#include "usb_host_service.h"
#include "mm8108_usb.h"
#include "mmhalow.h"
#include "receiver.h"
#include "controls.h"

#define TAG "bench"
#define MAX_AP 8
#define KEY GPIO_NUM_20
#define PIXEL GPIO_NUM_7
_Static_assert(sizeof(CONFIG_BENCH_POP) > 1, "Set CONFIG_BENCH_POP in sdkconfig.local");
typedef struct { char ssid[33], pass[64]; } profile_t;
typedef struct { uint8_t ssid[32], len, bssid[6]; int rssi, auth, channel; } ap_t;
static SemaphoreHandle_t lock, scan_complete, storage;
static QueueHandle_t requests;
static nvs_handle_t nvs;
static profile_t staged, active;
static bool have_staged, ble, fault = true, scanning;
static WifiStationState state = WIFI_STATION_STATE__Disconnected;
static char ip[16];
static uint8_t bssid[6];
static int channel;
static ap_t aps[MAX_AP];
static size_t count;

static void controls(void *unused) {
    rmt_channel_handle_t tx;
    rmt_encoder_handle_t encoder;
    rmt_tx_channel_config_t cfg = {.clk_src = RMT_CLK_SRC_DEFAULT, .gpio_num = PIXEL,
        .mem_block_symbols = 64, .resolution_hz = 10000000, .trans_queue_depth = 1};
    rmt_copy_encoder_config_t copy = {};
    rmt_transmit_config_t send = {0};
    ESP_ERROR_CHECK(gpio_hold_dis(PIXEL));
    ESP_ERROR_CHECK(rmt_new_tx_channel(&cfg, &tx));
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&copy, &encoder));
    ESP_ERROR_CHECK(rmt_enable(tx));
    struct key_state key = {0};
    uint32_t prev = UINT32_MAX;
    for (;;) {
        int64_t ms = esp_timer_get_time() / 1000;
        xSemaphoreTake(lock, portMAX_DELAY);
        uint32_t rgb = status_rgb(fault, state == WIFI_STATION_STATE__Connected, ble, ms);
        xSemaphoreGive(lock);
        if (rgb != prev) {
            uint32_t grb = ((rgb & 0xff00) << 8) | ((rgb >> 8) & 0xff00) | (rgb & 255);
            rmt_symbol_word_t bits[24];
            for (int i = 0; i < 24; ++i) {
                bool one = grb & (1u << (23 - i));
                bits[i] = (rmt_symbol_word_t){.level0 = 1, .duration0 = one ? 8 : 3,
                                             .level1 = 0, .duration1 = one ? 4 : 9};
            }
            ESP_ERROR_CHECK(rmt_transmit(tx, encoder, bits, sizeof(bits), &send));
            ESP_ERROR_CHECK(rmt_tx_wait_all_done(tx, 100));
            prev = rgb;
        }
        if (held(&key, !gpio_get_level(KEY), ms)) {
            xSemaphoreTake(storage, portMAX_DELAY);
            esp_err_t rc = nvs_erase_key(nvs, "wifi");
            if ((rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND) && nvs_commit(nvs) == ESP_OK)
                esp_restart();
            xSemaphoreGive(storage);
            ESP_LOGE(TAG, "Profile reset failed");
            xSemaphoreTake(lock, portMAX_DELAY);
            fault = true;
            xSemaphoreGive(lock);
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

static esp_err_t pack(ProtobufCMessage *msg, uint8_t **out, ssize_t *len) {
    *len = protobuf_c_message_get_packed_size(msg);
    *out = malloc(*len);
    if (!*out) return ESP_ERR_NO_MEM;
    protobuf_c_message_pack(msg, *out);
    return ESP_OK;
}

static esp_err_t configure(uint32_t session, const uint8_t *in, ssize_t len,
                           uint8_t **out, ssize_t *outlen, void *ctx) {
    WiFiConfigPayload *q = wi_fi_config_payload__unpack(NULL, len, in);
    if (!q) return ESP_ERR_INVALID_ARG;
    WiFiConfigPayload r = WI_FI_CONFIG_PAYLOAD__INIT;
    RespSetConfig set = RESP_SET_CONFIG__INIT;
    RespApplyConfig apply = RESP_APPLY_CONFIG__INIT;
    RespGetStatus status = RESP_GET_STATUS__INIT;
    WifiConnectedState info = WIFI_CONNECTED_STATE__INIT;
    esp_err_t rc = ESP_ERR_INVALID_ARG;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (q->msg == WI_FI_CONFIG_MSG_TYPE__TypeCmdSetConfig &&
        q->payload_case == WI_FI_CONFIG_PAYLOAD__PAYLOAD_CMD_SET_CONFIG) {
        ProtobufCBinaryData name = q->cmd_set_config->ssid, pass = q->cmd_set_config->passphrase;
        memset(&staged, 0, sizeof(staged));
        have_staged = name.len && name.len <= 32 && !memchr(name.data, 0, name.len) &&
            (!pass.len || (pass.len >= 8 && pass.len <= 63 && !memchr(pass.data, 0, pass.len)));
        if (have_staged) {
            memcpy(staged.ssid, name.data, name.len);
            if (pass.len) memcpy(staged.pass, pass.data, pass.len);
        } else set.status = STATUS__InvalidArgument;
        r.msg = WI_FI_CONFIG_MSG_TYPE__TypeRespSetConfig;
        r.payload_case = WI_FI_CONFIG_PAYLOAD__PAYLOAD_RESP_SET_CONFIG;
        r.resp_set_config = &set;
    } else if (q->msg == WI_FI_CONFIG_MSG_TYPE__TypeCmdApplyConfig &&
               q->payload_case == WI_FI_CONFIG_PAYLOAD__PAYLOAD_CMD_APPLY_CONFIG) {
        if (!have_staged || scanning || state == WIFI_STATION_STATE__Connecting ||
            state == WIFI_STATION_STATE__Connected || !xQueueSend(requests, &staged, 0)) {
            apply.status = STATUS__InvalidArgument;
        } else {
            state = WIFI_STATION_STATE__Connecting;
            fault = have_staged = false;
            memset(&staged, 0, sizeof(staged));
        }
        r.msg = WI_FI_CONFIG_MSG_TYPE__TypeRespApplyConfig;
        r.payload_case = WI_FI_CONFIG_PAYLOAD__PAYLOAD_RESP_APPLY_CONFIG;
        r.resp_apply_config = &apply;
    } else if (q->msg == WI_FI_CONFIG_MSG_TYPE__TypeCmdGetStatus &&
               q->payload_case == WI_FI_CONFIG_PAYLOAD__PAYLOAD_CMD_GET_STATUS) {
        status.sta_state = state;
        if (state == WIFI_STATION_STATE__Connected) {
            info.ip4_addr = ip;
            info.ssid = (ProtobufCBinaryData){strlen(active.ssid), (uint8_t *)active.ssid};
            info.bssid = (ProtobufCBinaryData){6, bssid};
            info.auth_mode = active.pass[0] ? WIFI_AUTH_MODE__WPA3_PSK : WIFI_AUTH_MODE__Open;
            info.channel = channel;
            status.state_case = RESP_GET_STATUS__STATE_CONNECTED;
            status.connected = &info;
        } else if (state == WIFI_STATION_STATE__ConnectionFailed) {
            status.state_case = RESP_GET_STATUS__STATE_FAIL_REASON;
            status.fail_reason = WIFI_CONNECT_FAILED_REASON__NetworkNotFound;
        }
        r.msg = WI_FI_CONFIG_MSG_TYPE__TypeRespGetStatus;
        r.payload_case = WI_FI_CONFIG_PAYLOAD__PAYLOAD_RESP_GET_STATUS;
        r.resp_get_status = &status;
    }
    if (r.payload_case) rc = pack(&r.base, out, outlen);
    xSemaphoreGive(lock);
    wi_fi_config_payload__free_unpacked(q, NULL);
    return rc;
}

static void scanned(const struct mmwlan_scan_result *r, void *arg) {
    if (!r->ssid_len || r->ssid_len > 32) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    size_t j = 0;
    while (j < count && memcmp(aps[j].bssid, r->bssid, 6)) ++j;
    if (j < MAX_AP) {
        if (j == count) ++count;
        ap_t *a = &aps[j];
        memcpy(a->ssid, r->ssid, r->ssid_len);
        a->len = r->ssid_len;
        memcpy(a->bssid, r->bssid, 6);
        a->rssi = r->rssi;
        a->auth = (r->capability_info & 0x10) ? WIFI_AUTH_MODE__WPA3_PSK : WIFI_AUTH_MODE__Open;
        a->channel = r->channel_freq_hz >= 902000000 && r->channel_freq_hz <= 928000000 ?
            (r->channel_freq_hz - 902000000) / 500000 : 0;
    }
    xSemaphoreGive(lock);
}

static bool scan_failed;
static void scan_end(enum mmwlan_scan_state s, void *arg) {
    xSemaphoreTake(lock, portMAX_DELAY);
    scanning = false;
    scan_failed = s != MMWLAN_SCAN_SUCCESSFUL;
    xSemaphoreGive(scan_complete);
    xSemaphoreGive(lock);
}

static esp_err_t scan(uint32_t session, const uint8_t *in, ssize_t len,
                      uint8_t **out, ssize_t *outlen, void *ctx) {
    WiFiScanPayload *q = wi_fi_scan_payload__unpack(NULL, len, in);
    if (!q) return ESP_ERR_INVALID_ARG;
    WiFiScanPayload r = WI_FI_SCAN_PAYLOAD__INIT;
    RespScanStart start = RESP_SCAN_START__INIT;
    RespScanStatus status = RESP_SCAN_STATUS__INIT;
    RespScanResult result = RESP_SCAN_RESULT__INIT;
    WiFiScanResult entries[MAX_AP], *ptrs[MAX_AP];
    xSemaphoreTake(lock, portMAX_DELAY);
    switch (q->payload_case) {
    case WI_FI_SCAN_PAYLOAD__PAYLOAD_CMD_SCAN_START:
        r.msg = WI_FI_SCAN_MSG_TYPE__TypeRespScanStart;
        r.payload_case = WI_FI_SCAN_PAYLOAD__PAYLOAD_RESP_SCAN_START;
        r.resp_scan_start = &start;
        if (scanning || state == WIFI_STATION_STATE__Connecting || state == WIFI_STATION_STATE__Connected) {
            r.status = STATUS__InvalidArgument;
            break;
        }
        count = 0;
        scanning = true;
        scan_failed = false;
        xSemaphoreTake(scan_complete, 0);
        xSemaphoreGive(lock);
        struct mmhalow_scan_args args = {.rx_cb = scanned, .complete_cb = scan_end};
        if (mmhalow_scan(&args) != ESP_OK) {
            xSemaphoreTake(lock, portMAX_DELAY);
            scanning = false;
            scan_failed = true;
        } else {
            if (q->cmd_scan_start->blocking && !xSemaphoreTake(scan_complete, pdMS_TO_TICKS(15000)))
                r.status = STATUS__InternalError;
            xSemaphoreTake(lock, portMAX_DELAY);
        }
        if (scan_failed) r.status = STATUS__InternalError;
        break;
    case WI_FI_SCAN_PAYLOAD__PAYLOAD_CMD_SCAN_STATUS:
        r.msg = WI_FI_SCAN_MSG_TYPE__TypeRespScanStatus;
        r.payload_case = WI_FI_SCAN_PAYLOAD__PAYLOAD_RESP_SCAN_STATUS;
        r.resp_scan_status = &status;
        status.scan_finished = !scanning;
        status.result_count = count;
        if (scan_failed) r.status = STATUS__InternalError;
        break;
    case WI_FI_SCAN_PAYLOAD__PAYLOAD_CMD_SCAN_RESULT:
        r.msg = WI_FI_SCAN_MSG_TYPE__TypeRespScanResult;
        r.payload_case = WI_FI_SCAN_PAYLOAD__PAYLOAD_RESP_SCAN_RESULT;
        r.resp_scan_result = &result;
        result.entries = ptrs;
        for (size_t j = q->cmd_scan_result->start_index;
             j < count && result.n_entries < q->cmd_scan_result->count; ++j) {
            WiFiScanResult *e = &entries[result.n_entries];
            ptrs[result.n_entries++] = e;
            wi_fi_scan_result__init(e);
            e->ssid = (ProtobufCBinaryData){aps[j].len, aps[j].ssid};
            e->bssid = (ProtobufCBinaryData){6, aps[j].bssid};
            e->auth = aps[j].auth;
            e->channel = aps[j].channel;
            e->rssi = aps[j].rssi;
        }
        break;
    default: r.status = STATUS__InvalidArgument;
    }
    esp_err_t rc = pack(&r.base, out, outlen);
    xSemaphoreGive(lock);
    wi_fi_scan_payload__free_unpacked(q, NULL);
    return rc;
}

static void ble_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    xSemaphoreTake(lock, portMAX_DELAY);
    ble = id == PROTOCOMM_TRANSPORT_BLE_CONNECTED;
    if (!ble) {
        have_staged = false;
        memset(&staged, 0, sizeof(staged));
    }
    xSemaphoreGive(lock);
}

static esp_err_t provision(void) {
    static protocomm_ble_name_uuid_t endpoints[] = {
        {"prov-scan", 0xff50}, {"prov-session", 0xff51},
        {"prov-config", 0xff52}, {"proto-ver", 0xff53}
    };
    static protocomm_ble_config_t cfg = {
        .service_uuid = {0x07,0xed,0x9b,0x2d,0x0f,0x06,0x7c,0x87,
                         0x9b,0x43,0x43,0x6b,0x4d,0x24,0x75,0x17},
        .nu_lookup = endpoints, .nu_lookup_count = 4
    };
    static const protocomm_security1_params_t pop = {
        .data = (const uint8_t *)CONFIG_BENCH_POP, .len = sizeof(CONFIG_BENCH_POP)-1};
    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_efuse_mac_get_default(mac), TAG, "MAC");
    snprintf(cfg.device_name, sizeof(cfg.device_name), "PROV_%02X%02X%02X", mac[3], mac[4], mac[5]);
    ESP_RETURN_ON_ERROR(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT,
                        ESP_EVENT_ANY_ID, ble_event, NULL), TAG, "BLE events");
    ESP_RETURN_ON_ERROR(esp_hosted_connect_to_slave(), TAG, "C6 link");
    ESP_RETURN_ON_ERROR(esp_hosted_bt_controller_init(), TAG, "BT init");
    ESP_RETURN_ON_ERROR(esp_hosted_bt_controller_enable(), TAG, "BT enable");
    protocomm_t *pc = protocomm_new();
    if (!pc) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(protocomm_ble_start(pc, &cfg), TAG, "BLE");
    ESP_RETURN_ON_ERROR(protocomm_set_version(pc, "proto-ver",
        "{\"prov\":{\"ver\":\"v1.1\",\"sec_ver\":1,\"sec_patch_ver\":0,\"cap\":[\"wifi_scan\"]}}"), TAG, "version");
    ESP_RETURN_ON_ERROR(protocomm_set_security(pc, "prov-session", &protocomm_security1, &pop), TAG, "security");
    ESP_RETURN_ON_ERROR(protocomm_add_endpoint(pc, "prov-config", configure, NULL), TAG, "config");
    ESP_RETURN_ON_ERROR(protocomm_add_endpoint(pc, "prov-scan", scan, NULL), TAG, "scan");
    ESP_LOGI(TAG, "ESP BLE Prov ready: %s", cfg.device_name);
    return ESP_OK;
}

static esp_err_t radio_start(void) {
    gpio_config_t pins = {.pin_bit_mask = (1ULL<<45) | (1ULL<<5) | (1ULL<<4), .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&pins), TAG, "radio pins");
    gpio_set_level(4, 0);
    gpio_set_level(5, 1);
    gpio_set_level(45, 1);
    vTaskDelay(pdMS_TO_TICKS(60));
    gpio_set_level(4, 1);
    gpio_set_level(45, 0);
    vTaskDelay(pdMS_TO_TICKS(350));
    ESP_RETURN_ON_ERROR(usb_host_service_start(), TAG, "USB host");
    ESP_RETURN_ON_ERROR(mm8108_usb_start(), TAG, "MM8108");
    for (int i = 0; !mm8108_usb_is_ready(); ++i) {
        if (i >= 200) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_RETURN_ON_ERROR(mmhalow_init(NULL), TAG, "HaLow init");
    return mmwlan_set_listen_interval(0);
}

static bool online(esp_netif_ip_info_t *addr) {
    esp_netif_t *net = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    return net && mmwlan_get_sta_state() == MMWLAN_STA_CONNECTED && esp_netif_is_netif_up(net)
        && esp_netif_get_ip_info(net, addr) == ESP_OK && addr->ip.addr;
}

static void sta_changed(enum mmwlan_sta_state s) {
    ESP_LOGI(TAG, "HaLow station state %d", s);
}

static bool join(const profile_t *p, esp_netif_ip_info_t *addr) {
    struct mmwlan_sta_args sta = MMWLAN_STA_ARGS_INIT;
    sta.ssid_len = strlen(p->ssid);
    sta.passphrase_len = strlen(p->pass);
    memcpy(sta.ssid, p->ssid, sta.ssid_len);
    memcpy(sta.passphrase, p->pass, sta.passphrase_len);
    sta.security_type = sta.passphrase_len ? MMWLAN_SAE : MMWLAN_OPEN;
    sta.pmf_mode = sta.passphrase_len ? MMWLAN_PMF_REQUIRED : MMWLAN_PMF_DISABLED;
    if (mmwlan_sta_enable(&sta, sta_changed) != MMWLAN_SUCCESS) return false;
    for (int i = 0; i < 350; ++i) {
        if (online(addr)) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

void app_main(void) {
    lock = xSemaphoreCreateMutex();
    storage = xSemaphoreCreateMutex();
    scan_complete = xSemaphoreCreateBinary();
    requests = xQueueCreate(1, sizeof(profile_t));
    configASSERT(lock && storage && scan_complete && requests);
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nvs_open("bench", NVS_READWRITE, &nvs));
    gpio_config_t key = {.pin_bit_mask = 1ULL<<KEY, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&key));
    if (xTaskCreate(controls, "controls", 4096, NULL, 4, NULL) != pdPASS) abort();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_err_t rc = radio_start();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "HaLow startup failed: %d", rc);
        return;
    }
    profile_t saved = {0}, current = {0};
    size_t bytes = sizeof(saved);
    bool known = nvs_get_blob(nvs, "wifi", &saved, &bytes) == ESP_OK &&
        bytes == sizeof(saved) && saved.ssid[0] && !saved.ssid[32] && !saved.pass[63];
    if (!known && provision() != ESP_OK) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    fault = false;
    xSemaphoreGive(lock);
    for (;;) {
        if (known) {
            current = saved;
            xSemaphoreTake(lock, portMAX_DELAY);
            state = WIFI_STATION_STATE__Connecting;
            xSemaphoreGive(lock);
        } else if (!xQueueReceive(requests, &current, portMAX_DELAY)) continue;
        esp_netif_ip_info_t addr;
        if (join(&current, &addr)) {
            if (!known) {
                xSemaphoreTake(storage, portMAX_DELAY);
                rc = nvs_set_blob(nvs, "wifi", &current, sizeof(current));
                if (rc == ESP_OK) rc = nvs_commit(nvs);
                xSemaphoreGive(storage);
                if (rc == ESP_OK) {
                    saved = current;
                    known = true;
                } else ESP_LOGE(TAG, "NVS save failed");
            }
            uint8_t mac[6] = {0};
            mmwlan_get_bssid(mac);
            bool serving = receivers_start();
            xSemaphoreTake(lock, portMAX_DELAY);
            channel = 0;
            for (size_t i = 0; i < count; ++i)
                if (!memcmp(aps[i].bssid, mac, 6)) channel = aps[i].channel;
            memcpy(bssid, mac, 6);
            active = current;
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&addr.ip));
            state = WIFI_STATION_STATE__Connected;
            fault = !known || !serving;
            xSemaphoreGive(lock);
            if (serving) ESP_LOGI(TAG, "HaLow %s, iPerf 2 TCP/UDP port 5001", ip);
            else ESP_LOGE(TAG, "Receiver startup failed");
            while (online(&addr)) vTaskDelay(pdMS_TO_TICKS(500));
        }
        mmhalow_disconnect();
        xSemaphoreTake(lock, portMAX_DELAY);
        state = WIFI_STATION_STATE__ConnectionFailed;
        fault = true;
        xSemaphoreGive(lock);
        ESP_LOGW(TAG, "HaLow disconnected");
        if (known) vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

// The SPI shim asserts reset even on USB builds with CONFIG_MM_RESET_N=-1.
// USB reset is already complete before enumeration in radio_start().
void __wrap_mmhal_init(void) {
    esp_err_t rc = gpio_install_isr_service(0);
    if (rc != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(rc);
}
