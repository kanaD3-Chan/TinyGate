#include "fake_sdk.h"
#include "tg_ble.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const tg_ble_scan_config_t scan_config = {
    .duration_ms = 25, .interval_units = 160, .window_units = 80,
    .active = true, .filter_duplicates = true,
};

static tg_ble_status_t status(void)
{
    tg_ble_status_t status;
    assert(tg_ble_get_status(&status) == ESP_OK);
    return status;
}

static tg_ble_links_t links(void)
{
    tg_ble_links_t links;
    assert(tg_ble_get_links(&links) == ESP_OK);
    return links;
}

static void start(void)
{
    fake_reset();
    assert(tg_ble_init() == ESP_OK);
    assert(status().initialized && !status().ready);
    ble_hs_cfg.sync_cb();
    assert(status().ready);
}

static void end(void)
{
    assert(tg_ble_deinit() == ESP_OK);
    assert(fake.stop_calls == 1 && fake.delete_calls == 1 && fake.deinit_calls == 1);
    assert(!status().ready && !status().initialized);
    assert(tg_ble_deinit() == ESP_ERR_INVALID_STATE);
}

static tg_ble_event_t scan_event(uint8_t kind)
{
    tg_ble_event_t event;
    assert(tg_ble_poll_event(&event) == ESP_OK && event.kind == kind);
    return event;
}

static void scan_empty(void)
{
    tg_ble_event_t event;
    assert(tg_ble_poll_event(&event) == ESP_ERR_NOT_FOUND);
}

static tg_ble_gatt_event_t gatt_event(uint8_t kind, uint16_t conn, uint32_t id, int status)
{
    tg_ble_gatt_event_t event;
    assert(tg_ble_poll_gatt(&event) == ESP_OK && event.kind == kind);
    assert(event.connection == conn && event.request_id == id && event.status == status);
    return event;
}

static void gatt_empty(void)
{
    tg_ble_gatt_event_t event;
    assert(tg_ble_poll_gatt(&event) == ESP_ERR_NOT_FOUND);
}

static void report(fake_gap_t scan, uint8_t value)
{
    fake_gap_event(scan, &(struct ble_gap_event){
        .type = BLE_GAP_EVENT_DISC,
        .disc = {.rssi = -56, .event_type = 4, .length_data = 1, .data = &value},
    });
}

static void scan_complete(fake_gap_t scan, int reason)
{
    fake_gap_event(scan, &(struct ble_gap_event){
        .type = BLE_GAP_EVENT_DISC_COMPLETE, .disc_complete.reason = reason,
    });
}

static void reset_host(void)
{
    fake.scan_active = false;
    ble_hs_cfg.reset_cb(BLE_HS_ECONTROLLER);
}

static void link_result(fake_gap_t attempt, uint16_t conn)
{
    fake_gap_event(attempt, &(struct ble_gap_event){
        .type = BLE_GAP_EVENT_CONNECT, .connect.conn_handle = conn,
    });
}

static fake_gap_t connect_to(uint16_t conn)
{
    assert(tg_ble_connect((const uint8_t[6]){1}, 0) == ESP_OK);
    assert(links().connecting);
    fake_gap_t cb = fake.connect;
    link_result(cb, conn);
    assert(!links().connecting);
    gatt_event(TG_BLE_LINK, conn, 0, 0);
    return cb;
}

static void disconnect_event(fake_gap_t cb, uint16_t conn)
{
    fake_gap_event(cb, &(struct ble_gap_event){
        .type = BLE_GAP_EVENT_DISCONNECT,
        .disconnect = {.reason = 123, .conn.conn_handle = conn},
    });
}

static void notify(fake_gap_t cb, uint16_t conn, struct os_mbuf *om)
{
    fake_gap_event(cb, &(struct ble_gap_event){
        .type = BLE_GAP_EVENT_NOTIFY_RX,
        .notify_rx = {.conn_handle = conn, .attr_handle = 5, .om = om},
    });
}

static void test_task_create_failure(void)
{
    fake_reset();
    fake.nvs_error = ESP_ERR_NO_MEM;
    assert(tg_ble_init() == ESP_ERR_NO_MEM);
    assert(fake.create_calls == 0 && fake.deinit_calls == 0);

    fake.nvs_error = 0;
    fake.create_fails = true;
    assert(tg_ble_init() == ESP_ERR_NO_MEM);
    assert(fake.create_calls == 1 && fake.deinit_calls == 1);
    assert(fake.stop_calls == 0 && fake.delete_calls == 0);
    assert(!status().initialized && !status().ready);
    assert(tg_ble_deinit() == ESP_ERR_INVALID_STATE);

    fake_reset();
    fake.sync_during_create = true;
    assert(tg_ble_init() == ESP_OK && status().ready);
    assert(tg_ble_init() == ESP_ERR_INVALID_STATE);
    end();
}

static void callbacks_during_stop(void)
{
    assert(fake.stop_calls == 1 && fake.delete_calls == 0 && fake.deinit_calls == 0);
    ble_hs_cfg.reset_cb(42);
    ble_hs_cfg.sync_cb();
    assert(!status().ready && !status().scanning);
}

static void test_stop_waits_for_exit(void)
{
    start();
    fake.tick = UINT32_MAX - 3;
    fake.on_stop = callbacks_during_stop;
    fake.exit_on_stop = false;
    assert(tg_ble_deinit() == ESP_ERR_TIMEOUT);
    assert(fake.tick == 996 && fake.stop_calls == 1);
    assert(fake.delete_calls == 0 && fake.deinit_calls == 0);
    assert(tg_ble_init() == ESP_ERR_TIMEOUT);
    ble_hs_cfg.sync_cb();
    assert(!status().ready);
    fake_host_exit();
    end();
}

static void enable_host_on_delay(void)
{
    fake.host_enabled = true;
    ble_hs_cfg.sync_cb();
    assert(!status().ready);
}

static void test_stop_before_sync(void)
{
    fake_reset();
    fake.wait_to_start = true;
    assert(tg_ble_init() == ESP_OK);
    assert(tg_ble_deinit() == ESP_ERR_TIMEOUT);
    assert(fake.stop_calls == 0 && fake.deinit_calls == 0);
    assert(tg_ble_init() == ESP_ERR_TIMEOUT);
    fake.on_delay = enable_host_on_delay;
    end();
}

static void test_fatal_cleanup(const char *stage)
{
    fake_reset();
    bool create = !strcmp(stage, "create-cleanup");
    bool stop = !strcmp(stage, "stop");
    bool init = !strcmp(stage, "port-init");
    if (init) {
        fake.port_init_error = ESP_ERR_INVALID_STATE;
    } else if (stop) {
        fake.stop_error = BLE_HS_EALREADY;
    } else {
        fake.create_fails = create;
        fake.port_deinit_error = ESP_ERR_INVALID_STATE;
    }

    if (create || init) {
        assert(tg_ble_init() == ESP_FAIL);
    } else {
        assert(tg_ble_init() == ESP_OK);
        assert(tg_ble_deinit() == ESP_FAIL);
    }
    assert(!status().initialized && !status().ready);
    unsigned stops = !create && !init;
    unsigned deletes = stops && !stop;
    unsigned deinits = !stop && !init;
    assert(fake.stop_calls == stops && fake.delete_calls == deletes &&
           fake.deinit_calls == deinits);
    fake.create_fails = false;
    fake.port_init_error = fake.port_deinit_error = fake.stop_error = 0;
    assert(tg_ble_deinit() == ESP_FAIL);
    assert(tg_ble_init() == ESP_FAIL);
    assert(fake.stop_calls == stops && fake.delete_calls == deletes &&
           fake.deinit_calls == deinits && fake.create_calls == (unsigned)!init);
}

static void natural_completion_during_cancel(void)
{
    fake.scan_active = false;
    scan_complete(fake.scan, 73);
}

static void test_scan_cancellation_and_wrap(void)
{
    start();
    tg_ble_scan_config_t config = scan_config;
    config.duration_ms = INT32_MAX;
    assert(tg_ble_scan_start(&config) == ESP_ERR_INVALID_ARG);
    config.duration_ms = UINT32_MAX;
    assert(tg_ble_scan_start(&config) == ESP_ERR_INVALID_ARG);
    assert(!fake.scan_calls);

    fake.tick = UINT32_MAX - 10;
    config.duration_ms = INT32_MAX - 1;
    assert(tg_ble_scan_start(&config) == ESP_OK);
    assert(tg_ble_connect((const uint8_t[6]){0}, 0) == ESP_ERR_INVALID_STATE);
    fake_gap_t old = fake.scan;
    report(old, 8);
    fake_advance_scan(11);
    assert(status().scanning && fake.tick == 0);
    fake.scan_cancel_error = BLE_HS_ECONTROLLER;
    assert(tg_ble_scan_stop() == ESP_FAIL && status().scanning);
    assert(status().last_host_error == BLE_HS_ECONTROLLER);
    fake.scan_cancel_error = 0;
    assert(tg_ble_scan_stop() == ESP_OK && !status().scanning);
    assert(tg_ble_scan_stop() == ESP_OK && fake.scan_cancel_calls == 2);
    assert(tg_ble_scan_start(&scan_config) == ESP_ERR_INVALID_STATE);
    assert(scan_event(TG_BLE_EVENT_REPORT).data[0] == 8);
    assert(scan_event(TG_BLE_EVENT_COMPLETE).reason == 0);

    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    scan_complete(old, 19);
    report(old, 9);
    scan_empty();
    assert(status().scanning);
    fake.on_scan_cancel = natural_completion_during_cancel;
    assert(tg_ble_scan_stop() == ESP_OK);
    assert(scan_event(TG_BLE_EVENT_COMPLETE).reason == 73);
    scan_empty();

    fake.on_scan_cancel = NULL;
    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    fake.scan_active = false;
    assert(tg_ble_scan_stop() == ESP_OK); /* EALREADY with completion still in flight. */
    scan_complete(fake.scan, 73);
    assert(scan_event(TG_BLE_EVENT_COMPLETE).reason == 0);
    scan_empty();

    fake.tick = UINT32_MAX - 5;
    assert(tg_ble_scan_start(&scan_config) == ESP_OK && fake.scan_expiry == 19);
    fake_advance_scan(24);
    assert(status().scanning);
    fake_advance_scan(1);
    assert(!status().scanning && scan_event(TG_BLE_EVENT_COMPLETE).reason == 0);
    scan_empty();
    end();
}

static void test_reset_during_gap_calls(void)
{
    start();
    fake.on_infer = reset_host;
    assert(tg_ble_scan_start(&scan_config) == ESP_FAIL && fake.scan_calls == 0);
    assert(!status().ready && !status().scanning);
    scan_event(TG_BLE_EVENT_RESET);
    ble_hs_cfg.sync_cb();
    assert(tg_ble_connect((const uint8_t[6]){0}, 0) == ESP_FAIL && !fake.connect.cb);
    assert(!links().connecting);
    scan_event(TG_BLE_EVENT_RESET);
    ble_hs_cfg.sync_cb();
    fake.on_infer = NULL;
    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    fake.on_scan_cancel = reset_host;
    assert(tg_ble_scan_stop() == ESP_OK);
    assert(status().last_host_error == BLE_HS_ECONTROLLER);
    scan_event(TG_BLE_EVENT_RESET);
    scan_empty();

    ble_hs_cfg.sync_cb();
    connect_to(5);
    fake.on_submit = reset_host;
    assert(tg_ble_read(5, 3, 1) == ESP_OK);
    fake_attr_result(fake.gatt, BLE_HS_ENOTCONN, NULL);
    assert(!status().ready && links().links == 0);
    scan_event(TG_BLE_EVENT_RESET);
    gatt_empty();
    end();
}

static void test_reset_isolates_sessions(void)
{
    start();
    fake_gap_t link = connect_to(11);
    assert(tg_ble_read(11, 3, 7) == ESP_OK);
    fake_gatt_t op = fake.gatt;
    const uint8_t byte = 4;
    struct os_mbuf om = {.data = &byte, .length = 1, .pkt_len = 1};
    for (unsigned i = 0; i < 31; ++i) notify(link, 11, &om);

    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    fake_gap_t scan = fake.scan;
    for (unsigned i = 0; i < 33; ++i) report(scan, (uint8_t)i);
    assert(status().dropped_reports == 1);
    assert(links().dropped_events == 1);
    fake_advance_scan(scan_config.duration_ms);

    reset_host();
    assert(!status().ready && !status().scanning && links().links == 0);
    assert(tg_ble_read(11, 3, 7) == ESP_ERR_INVALID_STATE);
    assert(scan_event(TG_BLE_EVENT_RESET).reason == BLE_HS_ECONTROLLER);
    scan_empty();
    gatt_empty();
    assert(status().dropped_reports == 1 && links().dropped_events == 1);

    ble_hs_cfg.sync_cb();
    fake_gap_t new_link = connect_to(11);
    assert(tg_ble_read(11, 3, 7) == ESP_OK);
    fake_gatt_t new_op = fake.gatt;
    assert(op.arg != new_op.arg && new_link.arg != link.arg);
    fake_attr_result(op, BLE_HS_ENOTCONN, NULL);
    notify(link, 11, &om);
    disconnect_event(link, 11);
    assert(links().links == 1 && tg_ble_read(11, 3, 8) == ESP_ERR_INVALID_STATE);
    gatt_empty();

    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    report(scan, 42);
    scan_complete(scan, 42);
    assert(status().scanning);
    scan_empty();
    fake_advance_scan(scan_config.duration_ms);
    scan_event(TG_BLE_EVENT_COMPLETE);
    fake_attr_result(new_op, BLE_HS_ETIMEOUT, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 11, 7, BLE_HS_ETIMEOUT);

    /* Pending connect from a prior Host session must not claim a link. */
    assert(tg_ble_connect((const uint8_t[6]){0}, 0) == ESP_OK);
    assert(tg_ble_scan_start(&scan_config) == ESP_ERR_INVALID_STATE);
    fake_gap_t old_attempt = fake.connect;
    reset_host();
    ble_hs_cfg.sync_cb();
    scan_event(TG_BLE_EVENT_RESET);
    assert(tg_ble_connect((const uint8_t[6]){0}, 0) == ESP_OK);
    link_result(old_attempt, 12);
    assert(links().connecting && links().links == 0);
    gatt_empty();
    link_result(fake.connect, 12);
    gatt_event(TG_BLE_LINK, 12, 0, 0);
    end();
}

static void test_report_queue(void)
{
    start();
    assert(tg_ble_scan_start(&scan_config) == ESP_OK);
    for (unsigned i = 0; i < 34; ++i) report(fake.scan, (uint8_t)i);
    assert(status().dropped_reports == 2);
    fake_advance_scan(scan_config.duration_ms);
    for (unsigned i = 0; i < 32; ++i) {
        tg_ble_event_t event = scan_event(TG_BLE_EVENT_REPORT);
        assert(event.data[0] == i && event.data_len == 1 && event.rssi == -56);
    }
    scan_event(TG_BLE_EVENT_COMPLETE);
    scan_empty();
    end();
}

static void test_gatt_queue_and_disconnect(void)
{
    start();
    fake_gap_t first = connect_to(1);
    fake_gap_t second = connect_to(2);
    assert(links().links == 2);
    assert(tg_ble_connect((const uint8_t[6]){3}, 0) == ESP_ERR_INVALID_STATE);
    assert(tg_ble_read(1, 3, 10) == ESP_OK);
    fake_gatt_t first_op = fake.gatt;
    assert(tg_ble_read(2, 3, 20) == ESP_OK);
    fake_gatt_t second_op = fake.gatt;

    const uint8_t byte = 7;
    struct os_mbuf om = {.data = &byte, .length = 1, .pkt_len = 1};
    for (unsigned i = 0; i < 32; ++i) notify(second, 2, &om);
    fake_attr_result(first_op, BLE_HS_ENOTCONN, NULL);
    assert(links().links == 1 && tg_ble_read(1, 3, 11) == ESP_ERR_INVALID_STATE);
    disconnect_event(first, 1);
    fake_attr_result(second_op, BLE_HS_ETIMEOUT, NULL);
    assert(links().dropped_events == 3); /* 2 notifications and one unlink. */
    assert(tg_ble_connect((const uint8_t[6]){3}, 0) == ESP_ERR_INVALID_STATE);
    assert(tg_ble_read(2, 3, 21) == ESP_ERR_INVALID_STATE);
    for (unsigned i = 0; i < 30; ++i) {
        assert(gatt_event(TG_BLE_NOTIFICATION, 2, 0, 0).data[0] == 7);
    }
    gatt_event(TG_BLE_OPERATION_DONE, 1, 10, BLE_HS_ENOTCONN);
    gatt_event(TG_BLE_OPERATION_DONE, 2, 20, BLE_HS_ETIMEOUT);
    gatt_empty();

    fake_gap_t reused = connect_to(1);
    assert(tg_ble_read(1, 3, 10) == ESP_OK);
    fake_attr_result(first_op, BLE_HS_ENOTCONN, NULL);
    disconnect_event(first, 1);
    gatt_empty();
    assert(links().links == 2);
    assert(tg_ble_read(1, 3, 11) == ESP_ERR_INVALID_STATE);
    fake_attr_result(fake.gatt, BLE_HS_ENOTCONN, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 1, 10, BLE_HS_ENOTCONN);
    /* Even consumption of DONE cannot start a procedure before GAP disconnect. */
    assert(tg_ble_read(1, 3, 11) == ESP_ERR_INVALID_STATE);
    disconnect_event(reused, 1);
    gatt_event(TG_BLE_UNLINK, 1, 0, 123);
    disconnect_event(reused, 1);
    gatt_empty();
    end();
}

static void fail_callback_during_submit(void)
{
    fake_attr_result(fake.gatt, BLE_HS_ENOMEM, NULL);
}

static void disconnect_during_submit(void)
{
    fake_attr_result(fake.gatt, BLE_HS_ENOTCONN, NULL);
    disconnect_event(fake.connect, fake.gatt.conn);
}

static void test_submission_and_discovery(void)
{
    start();
    fake_gap_t link = connect_to(7);
    fake.on_submit = fail_callback_during_submit;
    fake.submit_error = BLE_HS_ENOMEM;
    assert(tg_ble_read(7, 8, 17) == ESP_FAIL);
    fake_gatt_t rejected = fake.gatt;
    gatt_empty();
    fake.on_submit = NULL;
    fake.submit_error = 0;
    assert(tg_ble_services(7, 17) == ESP_OK);
    fake_attr_result(rejected, BLE_HS_ENOTCONN, NULL);
    gatt_empty();

    fake_gatt_t svc = fake.gatt;
    assert(svc.svc(7, &(struct ble_gatt_error){0},
                   &(struct ble_gatt_svc){.start_handle = 1, .end_handle = 12,
                                           .uuid.u.value = 0x180a}, svc.arg) == 0);
    assert(svc.svc(7, &(struct ble_gatt_error){.status = BLE_HS_EDONE}, NULL, svc.arg) == 0);
    tg_ble_gatt_event_t event = gatt_event(TG_BLE_SERVICE, 7, 17, 0);
    assert(event.handle == 1 && event.end_handle == 12 && !strcmp(event.uuid, "0x180a"));
    gatt_event(TG_BLE_OPERATION_DONE, 7, 17, 0);

    assert(tg_ble_characteristics(7, 1, 12, 18) == ESP_OK);
    fake_gatt_t chr = fake.gatt;
    assert(chr.chr(7, &(struct ble_gatt_error){0},
                   &(struct ble_gatt_chr){.def_handle = 1, .val_handle = 2, .properties = 3},
                   chr.arg) == 0);
    assert(chr.chr(7, &(struct ble_gatt_error){.status = BLE_HS_EDONE}, NULL, chr.arg) == 0);
    event = gatt_event(TG_BLE_CHARACTERISTIC, 7, 18, 0);
    assert(event.handle == 2 && event.end_handle == 1 && event.properties == 3);
    gatt_event(TG_BLE_OPERATION_DONE, 7, 18, 0);

    assert(tg_ble_descriptors(7, 2, 12, 19) == ESP_OK);
    fake_gatt_t dsc = fake.gatt;
    assert(dsc.dsc(7, &(struct ble_gatt_error){0}, 2,
                   &(struct ble_gatt_dsc){.handle = 3, .uuid.u.value = 0x2902}, dsc.arg) == 0);
    assert(dsc.dsc(7, &(struct ble_gatt_error){.status = BLE_HS_EDONE}, 2, NULL, dsc.arg) == 0);
    event = gatt_event(TG_BLE_DESCRIPTOR, 7, 19, 0);
    assert(event.handle == 3 && !strcmp(event.uuid, "0x2902"));
    gatt_event(TG_BLE_OPERATION_DONE, 7, 19, 0);

    fake.on_submit = disconnect_during_submit;
    assert(tg_ble_read(7, 8, 20) == ESP_OK);
    gatt_event(TG_BLE_OPERATION_DONE, 7, 20, BLE_HS_ENOTCONN);
    gatt_event(TG_BLE_UNLINK, 7, 0, 123);
    gatt_empty();

    fake.on_submit = NULL;
    link = connect_to(7);
    assert(tg_ble_read(7, 8, 21) == ESP_OK);
    disconnect_event(link, 7); /* GAP without a separate procedure callback. */
    gatt_event(TG_BLE_OPERATION_DONE, 7, 21, BLE_HS_ENOTCONN);
    gatt_event(TG_BLE_UNLINK, 7, 0, 123);
    fake_attr_result(fake.gatt, BLE_HS_ENOTCONN, NULL);
    gatt_empty();
    end();
}

static void test_gatt_reads(void)
{
    start();
    connect_to(5);
    const uint8_t head[] = {1, 2};
    uint8_t tail[127];
    memset(tail, 3, sizeof(tail));
    struct os_mbuf second = {.data = tail, .length = sizeof(tail)};
    struct os_mbuf first = {
        .next = &second, .data = head, .length = sizeof(head),
        .pkt_len = sizeof(head) + sizeof(tail),
    };
    struct ble_gatt_attr attr = {.handle = 3, .om = &first};

    assert(tg_ble_read(5, 3, 1) == ESP_OK);
    fake_attr_result(fake.gatt, 0, &attr);
    tg_ble_gatt_event_t event = gatt_event(TG_BLE_VALUE, 5, 1, 0);
    assert(event.truncated && event.data_len == 128 && event.handle == 3);
    assert(!memcmp(event.data, head, sizeof(head)) && event.data[127] == 3);
    gatt_event(TG_BLE_OPERATION_DONE, 5, 1, 0);

    second.length = 1; /* Declared packet length exceeds the mbuf chain. */
    assert(tg_ble_read(5, 3, 2) == ESP_OK);
    fake_attr_result(fake.gatt, 0, &attr);
    event = gatt_event(TG_BLE_VALUE, 5, 2, BLE_HS_EBADDATA);
    assert(!event.data_len && !event.truncated && event.data[0] == 0);
    gatt_event(TG_BLE_OPERATION_DONE, 5, 2, BLE_HS_EBADDATA);

    assert(tg_ble_read(5, 3, 3) == ESP_OK);
    fake_attr_result(fake.gatt, 0, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 5, 3, BLE_HS_EBADDATA);
    gatt_empty();
    end();
}

static void test_att_write_limits(void)
{
    start();
    connect_to(4);
    uint8_t value[129];
    memset(value, 0xa5, sizeof(value));
    assert(fake.mtu == 23);
    assert(tg_ble_write(4, 9, value, 21, 3) == ESP_ERR_INVALID_SIZE && !fake.write_calls);
    assert(tg_ble_write(4, 9, value, 20, 3) == ESP_OK && fake.write_calls == 1);
    assert(fake.mtu_calls == 2 && fake.mtu_conn == 4);
    assert(fake.write_len == 20 && fake.write_conn == 4 && fake.write_handle == 9);
    assert(!memcmp(fake.write_data, value, 20));
    fake_attr_result(fake.gatt, 0, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 4, 3, 0);

    fake.mtu = 131;
    assert(tg_ble_write(4, 9, value, 129, 4) == ESP_ERR_INVALID_SIZE && fake.write_calls == 1);
    assert(tg_ble_write(4, 9, value, 128, 4) == ESP_OK && fake.write_calls == 2);
    assert(fake.write_len == 128 && !memcmp(fake.write_data, value, 128));
    fake_attr_result(fake.gatt, 0, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 4, 4, 0);
    fake.mtu = 256;
    assert(tg_ble_write(4, 9, value, 129, 5) == ESP_ERR_INVALID_SIZE);

    fake.mtu = 3;
    assert(tg_ble_write(4, 9, value, 1, 5) == ESP_ERR_INVALID_SIZE);
    fake.mtu = 0;
    assert(tg_ble_write(4, 9, value, 1, 5) == ESP_ERR_INVALID_SIZE);
    assert(fake.write_calls == 2);
    gatt_empty();

    fake.mtu = 23;
    assert(tg_ble_subscribe(4, 12, 2, 5) == ESP_OK && fake.write_calls == 3);
    assert(fake.write_len == 2 && fake.write_handle == 12 &&
           fake.write_data[0] == 2 && fake.write_data[1] == 0);
    fake_attr_result(fake.gatt, 0, NULL);
    gatt_event(TG_BLE_OPERATION_DONE, 4, 5, 0);
    gatt_empty();
    end();
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        test_fatal_cleanup(argv[1]);
        printf("tg_ble host tests passed (%s failure)\n", argv[1]);
        return 0;
    }
    test_task_create_failure();
    test_stop_waits_for_exit();
    test_stop_before_sync();
    test_scan_cancellation_and_wrap();
    test_reset_during_gap_calls();
    test_reset_isolates_sessions();
    test_report_queue();
    test_gatt_queue_and_disconnect();
    test_submission_and_discovery();
    test_gatt_reads();
    test_att_write_limits();
    puts("tg_ble host tests passed");
    return 0;
}
