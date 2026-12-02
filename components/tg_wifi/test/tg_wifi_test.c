#include "tg_wifi.h"
#include "fake_sdk.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t first_bssid[6] = { 1, 2, 3, 4, 5, 6 };
static const uint8_t next_bssid[6] = { 1, 2, 3, 4, 5, 7 };
static const uint32_t first_ip = UINT32_C(0x0201a8c0);
static const uint32_t next_ip = UINT32_C(0x0301a8c0);

static tg_wifi_status_t status(void)
{
    tg_wifi_status_t current;
    assert(tg_wifi_get_status(&current) == ESP_OK);
    return current;
}

static void begin(void)
{
    fake_reset();
    assert(tg_wifi_init() == ESP_OK);
    fake_run_events();
    assert(status().initialized);
}

static void end(void)
{
    assert(tg_wifi_deinit() == ESP_OK);
    assert(tg_wifi_deinit() == ESP_ERR_INVALID_STATE);
    assert(!status().initialized);
    fake_expect_clean();
}

static void expect_fault(void)
{
    assert(!status().initialized);
    assert(tg_wifi_init() == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_connect("ssid", "") == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_disconnect() == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_scan_start() == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_ap_stop() == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_set_power_save(0) == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_set_tx_power(20) == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_save_credentials("ssid", "") == ESP_ERR_INVALID_STATE);
    assert(tg_wifi_forget_credentials() == ESP_ERR_INVALID_STATE);
}

static void test_init_and_cleanup(void)
{
    fake_reset();
    sdk.loop = sdk.netif_runtime = sdk.nvs_ready = true;
    assert(tg_wifi_init() == ESP_OK);
    assert(tg_wifi_init() == ESP_ERR_INVALID_STATE);
    assert(sdk.calls[WIFI_INIT] == 1);
    end();
    assert(sdk.loop && sdk.netif_runtime && sdk.nvs_ready);
    assert(tg_wifi_init() == ESP_OK);
    end();

    fake_reset();
    sdk.external_wifi = true;
    assert(tg_wifi_init() == ESP_ERR_INVALID_STATE);
    assert(sdk.calls[NETIF_INIT] == 0 && sdk.calls[LOOP_CREATE] == 0);
    assert(sdk.calls[STA_NEW] == 0 && sdk.calls[STA_ATTACH] == 0 && sdk.calls[WIFI_DEINIT] == 0);
    assert(tg_wifi_deinit() == ESP_ERR_INVALID_STATE);
    fake_expect_clean();

    static const enum sdk_step init_steps[] = {
        NVS_INIT, WIFI_INIT, NETIF_INIT, LOOP_CREATE, STA_NEW, STA_ATTACH, STA_DEFAULT,
        WIFI_REGISTER, IP_REGISTER, DRAIN_REGISTER, RAM_STORAGE, STA_MODE, WIFI_START,
    };
    for (size_t i = 0; i < sizeof(init_steps) / sizeof(init_steps[0]); ++i) {
        fake_reset();
        sdk.error[init_steps[i]] = ESP_ERR_NO_MEM;
        assert(tg_wifi_init() == ESP_ERR_NO_MEM);
        assert(sdk.calls[init_steps[i]] == 1);
        assert(tg_wifi_deinit() == ESP_ERR_INVALID_STATE);
        fake_expect_clean();
    }

    static const enum sdk_step cleanup_steps[] = {
        WIFI_UNREGISTER, IP_UNREGISTER, WIFI_STOP, POST, DRAIN_UNREGISTER, STA_CLEAR, WIFI_DEINIT,
    };
    for (size_t i = 0; i < sizeof(cleanup_steps) / sizeof(cleanup_steps[0]); ++i) {
        begin();
        enum sdk_step failed = cleanup_steps[i];
        sdk.error[failed] = ESP_ERR_INVALID_STATE;
        assert(tg_wifi_deinit() == ESP_FAIL);
        expect_fault();
        assert(status().last_error == ESP_FAIL);
        end();
        assert(sdk.calls[failed] == (failed == STA_CLEAR ? 1u : 2u));
        for (size_t j = 0; j < i; ++j) assert(sdk.calls[cleanup_steps[j]] == 1);
        assert(sdk.calls[STA_DESTROY] == 1);
    }

    fake_reset();
    sdk.error[IP_REGISTER] = ESP_ERR_INVALID_STATE;
    sdk.error[WIFI_UNREGISTER] = ESP_ERR_INVALID_STATE;
    assert(tg_wifi_init() == ESP_FAIL);
    assert(sdk.sta.allocated && sdk.initialized);
    expect_fault();
    end();
}

static void emit_ip(int32_t id, esp_netif_t *netif, uint32_t address)
{
    ip_event_got_ip_t event = { .esp_netif = netif, .ip_info.ip.addr = address };
    fake_emit(IP_EVENT, id, &event);
}

static void emit_link(const char *ssid, const uint8_t bssid[6])
{
    wifi_event_sta_connected_t event = { .ssid_len = strlen(ssid) };
    memcpy(event.ssid, ssid, event.ssid_len);
    memcpy(event.bssid, bssid, sizeof(event.bssid));
    fake_emit(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &event);
}

static void associate(const char *ssid, const uint8_t bssid[6])
{
    memcpy(sdk.live_bssid, bssid, sizeof(sdk.live_bssid));
    sdk.live_link = sdk.sta.up = true;
    sdk.sta.addr = 0;
    emit_link(ssid, bssid);
    assert(status().associated);
}

static void emit_disconnected(const char *ssid, const uint8_t bssid[6], uint8_t reason)
{
    wifi_event_sta_disconnected_t event = { .ssid_len = strlen(ssid), .reason = reason };
    memcpy(event.ssid, ssid, event.ssid_len);
    memcpy(event.bssid, bssid, sizeof(event.bssid));
    fake_emit(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &event);
}

static void dhcp_before_disconnect_returns(void)
{
    sdk.sta.addr = first_ip;
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
}

static void stop_before_disconnect_returns(void)
{
    sdk.live_link = sdk.sta.up = false;
    fake_emit(WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL);
}

static void disconnect_event_before_failure(void)
{
    sdk.live_link = sdk.sta.up = false;
    emit_disconnected("ssid", first_bssid, WIFI_REASON_ASSOC_LEAVE);
}

static void test_station_events(void)
{
    begin();
    assert(tg_wifi_get_status(NULL) == ESP_ERR_INVALID_ARG);
    sdk.error[STA_CONFIG] = ESP_ERR_NO_MEM;
    assert(tg_wifi_connect("ssid", "") == ESP_ERR_NO_MEM);
    assert(!status().connecting && status().last_error == ESP_ERR_NO_MEM);
    assert(sdk.calls[STA_CONNECT] == 0);

    sdk.error[STA_CONNECT] = ESP_FAIL;
    assert(tg_wifi_connect("ssid", "") == ESP_FAIL);
    assert(!status().connecting && status().last_error == ESP_FAIL);

    assert(tg_wifi_connect("ssid", "password") == ESP_OK);
    sdk.sta.up = true;
    sdk.sta.addr = first_ip;
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
    assert(status().connecting && !status().has_ip);
    associate("ssid", first_bssid);

    sdk.error[STA_DISCONNECT] = ESP_FAIL;
    assert(tg_wifi_disconnect() == ESP_FAIL);
    assert(status().associated && !status().disconnecting && !status().has_ip);
    sdk.sta.addr = first_ip;
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.ap, first_ip);
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, next_ip);
    assert(!status().has_ip);
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
    assert(status().has_ip && status().rssi == -42);

    sdk.sta.addr = 0;
    emit_ip(IP_EVENT_STA_LOST_IP, &sdk.ap, 0);
    assert(status().has_ip);
    emit_ip(IP_EVENT_STA_LOST_IP, &sdk.sta, 0);
    assert(!status().has_ip);
    sdk.error[STA_DISCONNECT] = ESP_FAIL;
    sdk.before_return[STA_DISCONNECT] = dhcp_before_disconnect_returns;
    assert(tg_wifi_disconnect() == ESP_FAIL);
    assert(status().associated && status().has_ip && !status().disconnecting);

    assert(tg_wifi_disconnect() == ESP_OK);
    assert(status().disconnecting && !status().associated && !status().has_ip);
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
    assert(!status().has_ip);
    emit_disconnected("ssid", first_bssid, WIFI_REASON_ASSOC_LEAVE);
    assert(!status().disconnecting);
    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    emit_disconnected("ssid", first_bssid, WIFI_REASON_ASSOC_LEAVE);
    emit_disconnected("prior", first_bssid, WIFI_REASON_NO_AP_FOUND);
    assert(status().connecting);
    associate("ssid", next_bssid);
    sdk.sta.addr = next_ip;
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, next_ip);
    tg_wifi_status_t before = status();
    emit_disconnected("ssid", first_bssid, WIFI_REASON_ASSOC_LEAVE);
    emit_disconnected("ssid", next_bssid, WIFI_REASON_NO_AP_FOUND);
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
    emit_ip(IP_EVENT_STA_LOST_IP, &sdk.sta, 0);
    assert(status().generation == before.generation && status().has_ip && status().associated);
    assert(memcmp(status().ipv4, &next_ip, sizeof(next_ip)) == 0);

    sdk.error[STA_DISCONNECT] = ESP_FAIL;
    sdk.before_return[STA_DISCONNECT] = stop_before_disconnect_returns;
    assert(tg_wifi_disconnect() == ESP_FAIL);
    assert(!status().associated && !status().has_ip && !status().disconnecting);
    assert(status().last_error == ESP_OK);
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, next_ip);
    assert(!status().has_ip);

    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    emit_disconnected("ssid", first_bssid, WIFI_REASON_NO_AP_FOUND);
    assert(!status().connecting && status().disconnect_reason == WIFI_REASON_NO_AP_FOUND);

    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    associate("ssid", first_bssid);
    sdk.error[STA_DISCONNECT] = ESP_FAIL;
    sdk.before_return[STA_DISCONNECT] = disconnect_event_before_failure;
    assert(tg_wifi_disconnect() == ESP_FAIL);
    assert(!status().disconnecting && !status().associated);
    assert(status().disconnect_reason == WIFI_REASON_ASSOC_LEAVE);
    end();
}

static void force_link_up(void)
{
    sdk.live_link = true;
}

static void test_disconnect_timeout(void)
{
    begin();
    sdk.clock = UINT32_MAX - 500;
    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    associate("ssid", first_bssid);
    assert(tg_wifi_disconnect() == ESP_OK);
    sdk.clock += 1999;
    assert(status().disconnecting);
    sdk.clock += 1;
    assert(!status().disconnecting && status().last_error == ESP_ERR_TIMEOUT);
    assert(sdk.calls[POST] == 1);
    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    associate("ssid", first_bssid);
    sdk.before_return[STA_DISCONNECT] = force_link_up;
    assert(tg_wifi_disconnect() == ESP_OK);
    sdk.clock += 2000;
    assert(status().last_error == ESP_ERR_TIMEOUT);
    assert(!status().disconnecting);
    expect_fault();
    end();

    begin();
    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    associate("ssid", first_bssid);
    assert(tg_wifi_disconnect() == ESP_OK);
    sdk.live_link = false;
    fake_emit(WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL);
    assert(!status().disconnecting);
    assert(tg_wifi_connect("ssid", "") == ESP_OK);
    end();
}

static void check_scan(esp_err_t error, uint16_t total, uint16_t stored)
{
    tg_wifi_status_t current = status();
    assert(!current.scanning && current.scan_ready);
    assert(current.last_error == error && current.total_aps == total && current.stored_aps == stored);
}

static void complete_scan_at_start(void)
{
    fake_scan_done(0, 0);
}

static void queue_old_scan_at_stop(void)
{
    wifi_event_sta_scan_done_t old = { .status = 1, .scan_id = sdk.scan_id };
    fake_queue(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &old, sizeof(old));
    sdk.scan_list = true;
}

static void queue_scan_on_rejected_start(void)
{
    wifi_event_sta_scan_done_t old = { .scan_id = 100 };
    fake_queue(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &old, sizeof(old));
    sdk.scan_list = true;
}

static void test_scans(void)
{
    begin();
    tg_wifi_ap_t ap;
    assert(tg_wifi_scan_get_ap(0, NULL) == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_scan_get_ap(0, &ap) == ESP_ERR_INVALID_STATE);
    wifi_event_sta_scan_done_t stray = { .scan_id = 99 };
    fake_emit(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &stray);
    assert(!status().scan_ready && sdk.calls[SCAN_NUM] == 0);
    sdk.error[SCAN_START] = ESP_ERR_NO_MEM;
    sdk.before_return[SCAN_START] = queue_scan_on_rejected_start;
    assert(tg_wifi_scan_start() == ESP_ERR_NO_MEM);
    assert(!status().scanning && !status().scan_ready && status().last_error == ESP_ERR_NO_MEM);

    sdk.before_return[SCAN_START] = complete_scan_at_start;
    assert(tg_wifi_scan_start() == ESP_OK);
    assert(sdk.calls[SCAN_NUM] == 0); // Rejected completion did not consume the list.
    check_scan(ESP_OK, 0, 0);
    assert(tg_wifi_scan_get_ap(0, &ap) == ESP_ERR_NOT_FOUND);

    static const uint16_t counts[] = { TG_WIFI_MAX_APS, TG_WIFI_MAX_APS + 5 };
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i) {
        memset(sdk.records, 0, sizeof(sdk.records));
        for (uint16_t j = 0; j < counts[i]; ++j) sdk.records[j].rssi = -70;
        wifi_ap_record_t *strongest = &sdk.records[counts[i] - 1];
        memset(strongest->ssid, 'X', 32);
        memcpy(strongest->bssid, first_bssid, sizeof(first_bssid));
        strongest->primary = 6;
        strongest->rssi = -42;
        strongest->authmode = WIFI_AUTH_WPA2_PSK;

        wifi_event_sta_scan_done_t old = { .scan_id = sdk.scan_id };
        assert(tg_wifi_scan_start() == ESP_OK);
        assert(status().scanning && !status().scan_ready);
        assert(tg_wifi_connect("ssid", "") == ESP_ERR_INVALID_STATE);
        unsigned reads = sdk.calls[SCAN_READ];
        fake_emit(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &old);
        assert(status().scanning && sdk.calls[SCAN_READ] == reads);
        fake_scan_done(0, counts[i]);
        assert(sdk.calls[SCAN_READ] == reads); // No driver IOCTL in the event callback.
        check_scan(ESP_OK, counts[i], TG_WIFI_MAX_APS);
        assert(sdk.calls[SCAN_READ] == reads + 1);
        assert(!sdk.scan_list);
        assert(tg_wifi_scan_get_ap(0, &ap) == ESP_OK);
        assert(ap.ssid_len == 32 && memcmp(ap.ssid, strongest->ssid, 32) == 0);
        assert(memcmp(ap.bssid, first_bssid, sizeof(first_bssid)) == 0);
        assert(ap.channel == 6 && ap.rssi == -42 && ap.auth_mode == WIFI_AUTH_WPA2_PSK);
        assert(tg_wifi_scan_get_ap(TG_WIFI_MAX_APS, &ap) == ESP_ERR_NOT_FOUND);
    }

    assert(tg_wifi_scan_start() == ESP_OK);
    fake_scan_done(1, 5);
    check_scan(ESP_FAIL, 0, 0);
    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.error[SCAN_NUM] = ESP_ERR_NO_MEM;
    fake_scan_done(0, 2);
    check_scan(ESP_ERR_NO_MEM, 0, 0);
    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.error[SCAN_READ] = ESP_ERR_NO_MEM;
    fake_scan_done(0, 2);
    check_scan(ESP_ERR_NO_MEM, 2, 0);
    assert(!sdk.scan_list);

    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.error[SCAN_CLEAR] = ESP_ERR_NO_MEM;
    fake_scan_done(0, 0);
    check_scan(ESP_ERR_NO_MEM, 0, 0);
    assert(sdk.scan_list);
    assert(tg_wifi_scan_start() == ESP_OK && !sdk.scan_list);

    sdk.before_return[SCAN_STOP] = queue_old_scan_at_stop;
    sdk.clock += 10000;
    check_scan(ESP_ERR_TIMEOUT, 0, 0);
    assert(sdk.calls[SCAN_STOP] == 1 && !sdk.scan_pending && !sdk.scan_list);
    wifi_event_sta_scan_done_t timed_out = { .scan_id = sdk.scan_id };
    assert(tg_wifi_scan_start() == ESP_OK);
    fake_emit(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &timed_out);
    assert(status().scanning);
    fake_scan_done(0, 0);
    check_scan(ESP_OK, 0, 0);

    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.clock += 10000;
    check_scan(ESP_ERR_TIMEOUT, 0, 0);
    assert(tg_wifi_scan_start() == ESP_OK);
    fake_scan_done(0, 0);
    check_scan(ESP_OK, 0, 0);
    end();

    begin();
    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.error[SCAN_STOP] = ESP_ERR_INVALID_STATE;
    sdk.clock += 10000;
    check_scan(ESP_ERR_INVALID_STATE, 0, 0);
    expect_fault();
    end();

    begin();
    assert(tg_wifi_scan_start() == ESP_OK);
    sdk.pause_loop = true;
    sdk.clock += 10000;
    check_scan(ESP_ERR_TIMEOUT, 0, 0);
    expect_fault();
    assert(sdk.clock == 10250);
    sdk.pause_loop = false;
    end();
}

static void fail_stopping_partial_start(void)
{
    sdk.error[WIFI_STOP] = ESP_ERR_NO_MEM;
}

static void fail_sta_restart(void)
{
    sdk.error[WIFI_START] = ESP_ERR_TIMEOUT;
}

static void test_apsta(void)
{
    static const enum sdk_step stages[] = {
        AP_NEW, AP_ATTACH, AP_DEFAULT, WIFI_STOP, APSTA_MODE, AP_CONFIG, WIFI_START,
    };
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
        begin();
        sdk.error[stages[i]] = ESP_ERR_NO_MEM;
        assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_NO_MEM);
        assert(status().initialized && !status().ap_active && status().last_error == ESP_ERR_NO_MEM);
        assert(sdk.started && sdk.mode == WIFI_MODE_STA);
        assert(tg_wifi_ap_start("setup", "password", 1) == ESP_OK);
        fake_run_events();
        assert(status().ap_active && sdk.mode == WIFI_MODE_APSTA);
        end();
    }

    begin();
    sdk.error[AP_ATTACH] = ESP_ERR_NO_MEM;
    sdk.error[AP_CLEAR] = ESP_ERR_INVALID_STATE;
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_NO_MEM);
    expect_fault();
    end();
    assert(sdk.calls[AP_CLEAR] == 1 && sdk.calls[AP_DESTROY] == 1);

    begin();
    sdk.error[AP_CONFIG] = ESP_ERR_NO_MEM;
    sdk.error[STA_MODE] = ESP_ERR_INVALID_STATE;
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_NO_MEM);
    assert(!sdk.started && sdk.calls[WIFI_START] == 1);
    assert(status().last_error == ESP_ERR_INVALID_STATE);
    expect_fault();
    end();

    begin();
    sdk.error[AP_CONFIG] = ESP_ERR_NO_MEM;
    sdk.before_return[AP_CONFIG] = fail_sta_restart;
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_NO_MEM);
    assert(status().last_error == ESP_ERR_TIMEOUT);
    expect_fault();
    end();

    begin();
    sdk.error[WIFI_START] = ESP_ERR_NO_MEM;
    sdk.before_return[WIFI_START] = fail_stopping_partial_start;
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_ERR_NO_MEM);
    expect_fault();
    end();

    begin();
    assert(tg_wifi_ap_stop() == ESP_OK);
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_OK);
    fake_run_events();
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, NULL);
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, NULL);
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, NULL);
    assert(status().ap_clients == 1);
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STOP, NULL);
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, NULL);
    fake_emit(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, NULL);
    assert(!status().ap_active && status().ap_clients == 0);

    sdk.error[STA_MODE] = ESP_ERR_NO_MEM;
    assert(tg_wifi_ap_stop() == ESP_ERR_NO_MEM);
    assert(tg_wifi_ap_stop() == ESP_OK);
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_OK);
    fake_run_events();
    assert(status().ap_active);
    assert(tg_wifi_connect("ssid", "password") == ESP_OK);
    assert(tg_wifi_ap_stop() == ESP_OK);
    assert(status().connecting);
    associate("ssid", first_bssid);
    assert(tg_wifi_disconnect() == ESP_OK);
    emit_disconnected("ssid", first_bssid, WIFI_REASON_ASSOC_LEAVE);
    assert(tg_wifi_ap_start("setup", "password", 1) == ESP_OK);
    assert(tg_wifi_connect("ssid", "password") == ESP_OK);
    associate("ssid", first_bssid);
    sdk.sta.addr = first_ip;
    emit_ip(IP_EVENT_STA_GOT_IP, &sdk.sta, first_ip);
    assert(tg_wifi_ap_stop() == ESP_OK);
    fake_run_events();
    assert(status().associated && status().has_ip && !status().ap_active);
    assert(sdk.calls[AP_NEW] == 1);
    end();
}

static void test_credentials(void)
{
    fake_reset();
    char ssid[34], password[65];
    memset(ssid, 'S', sizeof(ssid));
    memset(password, 'P', sizeof(password));
    ssid[33] = '\0';
    password[64] = '\0';
    assert(tg_wifi_save_credentials(ssid, "") == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_save_credentials("S", password) == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_save_credentials("", "") == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_save_credentials("S", "1234567") == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_save_credentials(NULL, "12345678") == ESP_ERR_INVALID_ARG);
    assert(tg_wifi_load_credentials(NULL) == ESP_ERR_INVALID_ARG);
    ssid[32] = '\0';
    password[63] = '\0';
    assert(tg_wifi_save_credentials(ssid, password) == ESP_OK);
    assert(sdk.blob_size == 98 && sdk.blob[97] == 1 && sdk.blob[32] == 0 && sdk.blob[96] == 0);
    tg_wifi_credentials_t saved, zero = {0};
    assert(tg_wifi_load_credentials(&saved) == ESP_OK);
    assert(strcmp(saved.ssid, ssid) == 0 && strcmp(saved.password, password) == 0);

    sdk.error[NVS_COMMIT] = ESP_FAIL;
    assert(tg_wifi_save_credentials("other", "") == ESP_FAIL && !sdk.nvs_open);
    assert(sdk.calls[NVS_CLOSE] == 3 && sdk.calls[NVS_COMMIT] == 2);
    sdk.error[NVS_SET] = ESP_ERR_NO_MEM;
    assert(tg_wifi_save_credentials("other", "") == ESP_ERR_NO_MEM && !sdk.nvs_open);
    assert(sdk.calls[NVS_COMMIT] == 2);

    const size_t bad_offsets[] = { 0, 32, 96, 97 };
    for (size_t i = 0; i < sizeof(bad_offsets) / sizeof(bad_offsets[0]); ++i) {
        uint8_t original = sdk.blob[bad_offsets[i]];
        sdk.blob[bad_offsets[i]] = bad_offsets[i] ? 2 : 0;
        memset(&saved, 0xa5, sizeof(saved));
        assert(tg_wifi_load_credentials(&saved) == ESP_ERR_INVALID_RESPONSE);
        assert(memcmp(&saved, &zero, sizeof(saved)) == 0);
        sdk.blob[bad_offsets[i]] = original;
    }
    --sdk.blob_size;
    assert(tg_wifi_load_credentials(&saved) == ESP_ERR_INVALID_RESPONSE);
    assert(memcmp(&saved, &zero, sizeof(saved)) == 0);
    sdk.blob_size += 2;
    assert(tg_wifi_load_credentials(&saved) == ESP_ERR_NVS_INVALID_LENGTH);
    assert(memcmp(&saved, &zero, sizeof(saved)) == 0);

    sdk.error[NVS_OPEN] = ESP_ERR_NO_MEM;
    assert(tg_wifi_save_credentials("other", "") == ESP_ERR_NO_MEM && !sdk.nvs_open);
    assert(tg_wifi_save_credentials("open", "") == ESP_OK);
    assert(tg_wifi_load_credentials(&saved) == ESP_OK && saved.password[0] == '\0');

    sdk.error[NVS_COMMIT] = ESP_FAIL;
    assert(tg_wifi_forget_credentials() == ESP_FAIL && !sdk.nvs_open);
    assert(tg_wifi_forget_credentials() == ESP_OK);
    assert(tg_wifi_forget_credentials() == ESP_OK);
    assert(tg_wifi_load_credentials(&saved) == ESP_ERR_NVS_NOT_FOUND);
    assert(memcmp(&saved, &zero, sizeof(saved)) == 0);
    fake_expect_clean();
}

int main(void)
{
    test_init_and_cleanup();
    test_station_events();
    test_disconnect_timeout();
    test_scans();
    test_apsta();
    test_credentials();
    puts("tg_wifi host tests passed");
    return 0;
}
