// The classic ESP32 transport: a Pro Controller over Bluetooth Classic HID, paired from the Switch's
// Change Grip/Order, with the host on UART0 (docs/hardware_pad.md, The Bluetooth Classic side).
// Protocol: dekuNukem Nintendo_Switch_Reverse_Engineering (bluetooth_hid_notes, subcommands, spi_flash).
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_hidd_api.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_log.h"
#include "player.h"
#include "uart_link.h"
#include "pro_report.h"
#include "bt_input.h"
#include "bt_link_policy.h"

#define LED_GPIO 2
#define BOOT_GPIO 0
#define PAYLOAD 48 // 0x21 and 0x30 after the report ID

static const char *TAG = "pad"; // compiled out at CONFIG_LOG_DEFAULT_LEVEL_NONE

// Boot stages (pad_stage): 1 nvs, 2 controller, 3 bluedroid, 4 hid init, 5 app registered,
// 6 opened by a host, 7 paired (player lights set)

// The Pro Controller's Bluetooth report descriptor: input 0x21, 0x30 (48 bytes), 0x31-0x33, 0x3F;
// output 0x01, 0x10-0x12 (nxbt sdp/switch-controller.xml, attribute 0x0206).
static uint8_t descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x06, 0x01, 0xff, 0x85, 0x21, 0x09,
    0x21, 0x75, 0x08, 0x95, 0x30, 0x81, 0x02, 0x85, 0x30, 0x09, 0x30, 0x75,
    0x08, 0x95, 0x30, 0x81, 0x02, 0x85, 0x31, 0x09, 0x31, 0x75, 0x08, 0x96,
    0x69, 0x01, 0x81, 0x02, 0x85, 0x32, 0x09, 0x32, 0x75, 0x08, 0x96, 0x69,
    0x01, 0x81, 0x02, 0x85, 0x33, 0x09, 0x33, 0x75, 0x08, 0x96, 0x69, 0x01,
    0x81, 0x02, 0x85, 0x3f, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02, 0x05, 0x01, 0x09, 0x39,
    0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42, 0x05, 0x09,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
    0x09, 0x33, 0x09, 0x34, 0x16, 0x00, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x04, 0x81, 0x02, 0x06, 0x01, 0xff, 0x85, 0x01, 0x09,
    0x01, 0x75, 0x08, 0x95, 0x30, 0x91, 0x02, 0x85, 0x10, 0x09, 0x10, 0x75,
    0x08, 0x95, 0x30, 0x91, 0x02, 0x85, 0x11, 0x09, 0x11, 0x75, 0x08, 0x95,
    0x30, 0x91, 0x02, 0x85, 0x12, 0x09, 0x12, 0x75, 0x08, 0x95, 0x30, 0x91,
    0x02, 0xc0};

enum { CONNECT_FAILED = 1, HANDSHAKE_TIMEOUT, HID_FAILED = 5, LINK_LOST };

static atomic_bool open_, paired;
static atomic_uint session;
static atomic_uchar phase;
static uint8_t timer;
static uint8_t mac[6];
struct reply_frame {
    unsigned link;
    uint8_t payload[PAYLOAD];
};
static QueueHandle_t replies;
static SemaphoreHandle_t transport;
static atomic_bool sending;
static atomic_uchar completion, expected_report_id;
enum { SEND_WAITING, SEND_OK, SEND_FAILED };

static portMUX_TYPE peer_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t last_peer[6], connected_peer[6];
static bool known_peer, forget_pending, disconnect_issued, recycling_hid;
static unsigned acl_count;
static uint8_t fault, release_fault;
static uint8_t sent_hat = 8;
static bool sent_a;
static uint32_t right_down, right_up, left_down, left_up, hid_errors;
static uint32_t a_down, a_up;
static uint32_t fault_generation;
static atomic_uint opened_at;
static TickType_t phase_started, acl_started, retry_delay, next_retry;
static TickType_t outstanding_since;

static void set_phase(uint8_t state, TickType_t now)
{
    phase = state;
    phase_started = now;
}

static void record_fault(uint8_t reason)
{
    fault = reason;
    fault_generation++;
}

static void retry_after(TickType_t now)
{
    next_retry = now + retry_delay;
    retry_delay *= 2;
    if (retry_delay > pdMS_TO_TICKS(3000))
        retry_delay = pdMS_TO_TICKS(3000);
    set_phase(DISCOVERABLE, now);
}

static void recover(uint8_t reason)
{
    taskENTER_CRITICAL(&peer_lock);
    if (open_ && phase != RECOVERING) {
        if (reason != release_fault)
            record_fault(reason);
        release_fault = 0;
        set_phase(RECOVERING, xTaskGetTickCount());
        disconnect_issued = false;
        bt_input_link(false);
    }
    taskEXIT_CRITICAL(&peer_lock);
}

// Called under peer_lock so STATUS and guarded REPORT see the same fault generation.
static uint8_t observe_queue_fault(void)
{
    uint8_t reason = bt_input_fault();
    if (reason && !release_fault) {
        release_fault = reason;
        record_fault(reason);
    }
    return reason;
}

static void reply(uint8_t ack, uint8_t sub, const uint8_t *data, size_t len)
{
    struct reply_frame response = {.link = session};
    uint8_t *p = response.payload;
    p[12] = ack;
    p[13] = sub;
    if (len > PAYLOAD - 14)
        len = PAYLOAD - 14;
    if (len)
        memcpy(p + 14, data, len);
    if (xQueueSend(replies, &response, 0) != pdTRUE)
        recover(HID_FAILED);
}

static void subcommand(const uint8_t *d, uint16_t len)
{
    if (len < 10)
        return;
    uint8_t sub = d[9];
    const uint8_t *arg = d + 10;
    switch (sub) {
    case 0x02: { // device info: firmware 4.00, Pro Controller, MAC, colours from SPI
        uint8_t info[12] = {0x04, 0x00, 0x03, 0x02, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], 0x01, 0x01};
        reply(0x82, sub, info, sizeof(info));
        break;
    }
    case 0x10: { // SPI flash read: address u32, length u8
        if (len < 15)
            return;
        uint32_t a = arg[0] | arg[1] << 8 | arg[2] << 16 | (uint32_t)arg[3] << 24;
        uint8_t n = arg[4] > 0x1D ? 0x1D : arg[4];
        uint8_t data[5 + 0x1D];
        memcpy(data, arg, 5);
        for (uint8_t i = 0; i < n; i++)
            data[5 + i] = pro_spi_byte(a + i);
        reply(0x90, sub, data, 5 + n);
        break;
    }
    case 0x03: // input report mode; 0x30 streams full reports
        reply(0x80, sub, NULL, 0);
        break;
    case 0x04: { // trigger buttons elapsed time, 10 ms units: L and R held 3 s
        static const uint8_t t[14] = {0x2C, 0x01, 0x2C, 0x01};
        reply(0x83, sub, t, sizeof(t));
        break;
    }
    case 0x21: { // NFC/IR MCU configuration (joycontrol protocol.py)
        uint8_t m[34] = {0x01, 0x00, 0xFF, 0x00, 0x08, 0x00, 0x1B, 0x01};
        m[33] = 0xC8;
        reply(0xA0, sub, m, sizeof(m));
        break;
    }
    case 0x30: // the stock controller marks itself ready when the receiver sets the player lights
        taskENTER_CRITICAL(&peer_lock);
        if (open_) {
            paired = true;
            pad_stage(7);
        }
        taskEXIT_CRITICAL(&peer_lock);
        reply(0x80, sub, NULL, 0);
        break;
    default: // shipment state, IMU, vibration, HOME light, MCU state and the rest: a plain ACK
        reply(0x80, sub, NULL, 0);
    }
}

// Some IDF builds restore a GAP bond without the HID virtual-cable flag. With multiple
// bonds, only page a receiver that completed the player-light handshake on this board.
static bool restore_peer(esp_bd_addr_t *address)
{
    int n = esp_bt_gap_get_bond_device_num();
    if (n == 1)
        return esp_bt_gap_get_bond_device_list(&n, address) == ESP_OK && n == 1;
    nvs_handle_t storage;
    if (n < 1 || nvs_open("pad_bt", NVS_READONLY, &storage) != ESP_OK)
        return false;
    size_t len = sizeof(esp_bd_addr_t);
    esp_err_t err = nvs_get_blob(storage, "last_host", *address, &len);
    nvs_close(storage);
    if (err != ESP_OK || len != sizeof(esp_bd_addr_t))
        return false;
    esp_bd_addr_t *bonds = calloc(n, sizeof(*bonds));
    bool found = false;
    if (bonds && esp_bt_gap_get_bond_device_list(&n, bonds) == ESP_OK) {
        for (int i = 0; i < n && !found; i++)
            found = memcmp(bonds[i], *address, len) == 0;
    }
    free(bonds);
    return found;
}

static void remember_peer(const uint8_t *address)
{
    nvs_handle_t storage;
    if (nvs_open("pad_bt", NVS_READWRITE, &storage) != ESP_OK)
        return;
    esp_bd_addr_t saved;
    size_t len = sizeof(saved);
    if (address && nvs_get_blob(storage, "last_host", saved, &len) == ESP_OK &&
        len == sizeof(saved) && memcmp(saved, address, len) == 0) {
        nvs_close(storage);
        return;
    }
    esp_err_t err = address ? nvs_set_blob(storage, "last_host", address, sizeof(saved))
                            : nvs_erase_key(storage, "last_host");
    if (err == ESP_OK)
        nvs_commit(storage);
    nvs_close(storage);
}

// One page at a time, with a discovery window between attempts.
static void maintain_link(void)
{
    static bool button_down;
    static TickType_t pressed_at;
    static int last_led = -1;
    bool pressed = gpio_get_level(BOOT_GPIO) == 0;
    bool manual = pressed && !button_down;
    uint8_t address[6];
    taskENTER_CRITICAL(&peer_lock);
    TickType_t now = xTaskGetTickCount();
    if (manual)
        pressed_at = now;
    bool long_press = !pressed && button_down && now - pressed_at >= pdMS_TO_TICKS(2000);
    button_down = pressed;
    bool forget = forget_pending;
    forget_pending = false;
    const struct bt_link_watch watch = {
        .phase = phase,
        .recycling_hid = recycling_hid,
        .disconnect_issued = disconnect_issued,
        .stale_submission = sending && completion == SEND_WAITING &&
                            now - outstanding_since >= pdMS_TO_TICKS(1500),
        .known_peer = known_peer,
        .active_acl = acl_count != 0,
        .press = manual,
        .long_press = long_press,
        .now = now,
        .phase_started = phase_started,
        .acl_started = acl_started,
        .next_retry = next_retry,
    };
    enum bt_link_action action = bt_link_action(&watch);
    switch (action) {
    case START_PAGE:
        memcpy(address, last_peer, sizeof(address));
        set_phase(PAGING, now);
        break;
    case END_PAGE:
        // A receiver that is off can miss a page or a completion event. Keep scan
        // enabled and let Bluedroid serialize any subsequent requests.
        record_fault(CONNECT_FAILED);
        retry_after(now);
        break;
    case CLOSE_HID:
        disconnect_issued = true;
        break;
    case RECYCLE_HID:
        if (open_)
            session++;
        open_ = paired = false;
        sent_hat = 8;
        bt_input_link(false);
        recycling_hid = true;
        set_phase(RECOVERING, now);
        break;
    default:
        break;
    }
    int led = phase != STARTING && (phase == READY || ((now / pdMS_TO_TICKS(open_ ? 125 : 500)) & 1));
    taskEXIT_CRITICAL(&peer_lock);

    if (forget)
        remember_peer(NULL);
    if (led != last_led) {
        gpio_set_level(LED_GPIO, led);
        last_led = led;
    }
    if (action == RECYCLE_HID) {
        xQueueReset(replies);
        esp_bt_hid_device_deinit();
    }
    if (action == FAIL_HANDSHAKE)
        recover(HANDSHAKE_TIMEOUT);
    if (action == CLOSE_HID || action == START_PAGE) {
        xSemaphoreTake(transport, portMAX_DELAY);
        if (action == CLOSE_HID && phase == RECOVERING)
            esp_bt_hid_device_disconnect();
        if (action == START_PAGE && phase == PAGING && esp_bt_hid_device_connect(address) != ESP_OK) {
            taskENTER_CRITICAL(&peer_lock);
            if (phase == PAGING) {
                retry_after(xTaskGetTickCount());
            }
            taskEXIT_CRITICAL(&peer_lock);
        }
        xSemaphoreGive(transport);
    }
}

// Bluedroid reports enqueue success first and dispatch success/failure later. A timed-out slot
// stays reserved until its callback arrives, even across CLOSE/OPEN, so it cannot confirm a
// different session's packet. Recovery drains the HID profile without restarting USB/UART.
static bool send_packet(uint8_t id, uint8_t *p, unsigned link)
{
    xSemaphoreTake(transport, portMAX_DELAY);
    if (link != session || !open_ || phase == RECOVERING || sending) {
        xSemaphoreGive(transport);
        return false;
    }
    completion = SEND_WAITING;
    expected_report_id = id;
    sending = true;
    outstanding_since = xTaskGetTickCount();
    esp_err_t result = esp_bt_hid_device_send_report(ESP_HIDD_REPORT_TYPE_INTRDATA, id, PAYLOAD, p);
    if (result != ESP_OK)
        sending = false;
    xSemaphoreGive(transport);
    if (result != ESP_OK) {
        taskENTER_CRITICAL(&peer_lock);
        hid_errors++;
        taskEXIT_CRITICAL(&peer_lock);
        return false;
    }

    while (link == session && phase != RECOVERING && completion == SEND_WAITING) {
        if (xTaskGetTickCount() - outstanding_since >= pdMS_TO_TICKS(phase == READY ? 500 : 2500)) {
            taskENTER_CRITICAL(&peer_lock);
            hid_errors++;
            taskEXIT_CRITICAL(&peer_lock);
            recover(phase == READY ? HID_FAILED : HANDSHAKE_TIMEOUT);
            return false;
        }
        vTaskDelay(1);
    }
    if (completion == SEND_WAITING)
        return false;
    bool ok = completion == SEND_OK;
    sending = false;
    return link == session && phase != RECOVERING && ok;
}

static bool send_input(const uint8_t *report, unsigned link)
{
    uint8_t p[PAYLOAD] = {0};
    pro_state(report, timer++, p);
    if (!send_packet(0x30, p, link))
        return false;

    uint8_t hat = report[2];
    bool a = (p[2] & 0x08) != 0;
    taskENTER_CRITICAL(&peer_lock);
    if (link == session && open_) {
        if (hat != sent_hat) {
            if (hat == 2)
                right_down++;
            else if (hat == 6)
                left_down++;
            if (sent_hat == 2)
                right_up++;
            else if (sent_hat == 6)
                left_up++;
            sent_hat = hat;
        }
        if (a != sent_a) {
            if (a)
                a_down++;
            else
                a_up++;
            sent_a = a;
        }
    }
    taskEXIT_CRITICAL(&peer_lock);
    return true;
}

static void sender_task(void *arg)
{
    uint8_t r[REPORT_LEN];
    struct reply_frame response;
    bool retry_reply = false;
    TickType_t failed_since = 0, last_handshake_packet = 0;
    unsigned link = 0;
    unsigned failures = 0;
    for (;;) {
        maintain_link();
        if (sending) {
            if (completion != SEND_WAITING)
                sending = false;
            vTaskDelay(1);
            continue;
        }
        if (link != session) {
            link = session;
            retry_reply = false;
            failures = 0;
            last_handshake_packet = xTaskGetTickCount();
        }
        if (!open_ || phase == RECOVERING) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        bool ok;
        taskENTER_CRITICAL(&peer_lock);
        uint8_t input_fault = observe_queue_fault();
        taskEXIT_CRITICAL(&peer_lock);
        if (phase == READY && input_fault) {
            // Drop unsent edges before attempting a neutral report. No script or macro can
            // write until that neutral has completed and a fresh input epoch is enabled.
            ok = send_input(pad_neutral, link);
            taskENTER_CRITICAL(&peer_lock);
            if (link == session && phase == READY && ok) {
                release_fault = 0;
                bt_input_link(true);
            }
            taskEXIT_CRITICAL(&peer_lock);
        } else if (retry_reply || xQueueReceive(replies, &response, pdMS_TO_TICKS(2)) == pdTRUE) {
            if (response.link != link)
                continue;
            pad_get_report(r);
            pro_state(r, timer++, response.payload);
            ok = send_packet(0x21, response.payload, link);
            retry_reply = !ok;
            if (ok) {
                last_handshake_packet = xTaskGetTickCount();
                bt_input_replied();
                taskENTER_CRITICAL(&peer_lock);
                if (link == session && phase == HANDSHAKE && response.payload[13] == 0x30)
                    set_phase(NEUTRAL_PENDING, xTaskGetTickCount());
                taskEXIT_CRITICAL(&peer_lock);
            }
        } else if (phase == HANDSHAKE || phase == NEUTRAL_PENDING) {
            TickType_t now = xTaskGetTickCount();
            uint8_t send_phase = phase;
            if (now - opened_at < pdMS_TO_TICKS(1000) ||
                (send_phase == HANDSHAKE && now - last_handshake_packet < pdMS_TO_TICKS(100)))
                continue;
            ok = send_input(pad_neutral, link);
            if (ok)
                last_handshake_packet = xTaskGetTickCount();
            if (ok && send_phase == NEUTRAL_PENDING) {
                esp_bd_addr_t address;
                bool remember = false;
                taskENTER_CRITICAL(&peer_lock);
                if (link == session && phase == NEUTRAL_PENDING) {
                    memcpy(address, connected_peer, sizeof(address));
                    memcpy(last_peer, address, sizeof(last_peer));
                    known_peer = remember = true;
                    retry_delay = pdMS_TO_TICKS(450);
                    bt_input_link(true);
                    set_phase(READY, xTaskGetTickCount());
                }
                taskEXIT_CRITICAL(&peer_lock);
                if (remember)
                    remember_peer(address);
            }
        } else if (phase == READY && bt_input_next(r)) {
            ok = send_input(r, link);
            bt_input_complete(ok);
        } else {
            continue;
        }

        if (ok) {
            failures = 0;
        } else {
            TickType_t now = xTaskGetTickCount();
            if (failures++ == 0)
                failed_since = now;
            if (link == session && phase == READY && now - failed_since >= pdMS_TO_TICKS(450)) {
                if (!input_fault)
                    bt_input_abort(HID_FAILED);
                else
                    recover(input_fault);
            }
            vTaskDelay(pdMS_TO_TICKS(45));
        }
    }
}

// ---- Bluetooth ----

static esp_hidd_app_param_t app = {
    .name = "Wireless Gamepad",
    .description = "Gamepad",
    .provider = "Nintendo",
    .subclass = 0x08,
    .desc_list = descriptor,
    .desc_list_len = sizeof(descriptor),
};
static esp_hidd_qos_param_t qos = {0};

static void discoverable(bool on)
{
    esp_bt_gap_set_scan_mode(on ? ESP_BT_CONNECTABLE : ESP_BT_NON_CONNECTABLE,
                             on ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
}

static void close_link(bool forget_peer)
{
    xSemaphoreTake(transport, portMAX_DELAY);
    taskENTER_CRITICAL(&peer_lock);
    if (open_) {
        observe_queue_fault();
        if (phase == READY)
            record_fault(LINK_LOST);
        release_fault = 0;
        open_ = paired = false;
        sent_hat = 8;  // link loss is not a successful release
        session++;
        bt_input_link(false);
        acl_started = xTaskGetTickCount();
        retry_after(acl_started);
    }
    if (forget_peer) {
        known_peer = false;
        forget_pending = true;
    }
    taskEXIT_CRITICAL(&peer_lock);
    xSemaphoreGive(transport);
    xQueueReset(replies);
    pad_stage(5);
    discoverable(true);
}

static void hidd_cb(esp_hidd_cb_event_t event, esp_hidd_cb_param_t *param)
{
    static uint32_t sent, failed;
    if (event == ESP_HIDD_SEND_REPORT_EVT) {
        if (sending && completion == SEND_WAITING &&
            (!param->send_report.report_id || param->send_report.report_id == expected_report_id)) {
            if (param->send_report.status != ESP_HIDD_SUCCESS) {
                taskENTER_CRITICAL(&peer_lock);
                hid_errors++;
                taskEXIT_CRITICAL(&peer_lock);
            }
            completion = param->send_report.status == ESP_HIDD_SUCCESS ? SEND_OK : SEND_FAILED;
        }
        if (param->send_report.status != ESP_HIDD_SUCCESS && failed++ % 50 == 0)
            ESP_LOGW(TAG, "send %02x failed status %d reason %d (%lu ok)", param->send_report.report_id,
                     param->send_report.status, param->send_report.reason, (unsigned long)sent);
        else if (param->send_report.status == ESP_HIDD_SUCCESS && sent++ % 500 == 0)
            ESP_LOGI(TAG, "sent %lu reports, %lu failed", (unsigned long)sent, (unsigned long)failed);
    } else if (event == ESP_HIDD_INTR_DATA_EVT) {
        if (param->intr_data.report_id != 0x10)
            ESP_LOGI(TAG, "out report %02x len %u", param->intr_data.report_id, param->intr_data.len);
    } else {
        ESP_LOGI(TAG, "hidd event %d", event);
    }
    switch (event) {
    case ESP_HIDD_INIT_EVT:
        if (param->init.status == ESP_HIDD_SUCCESS)
            esp_bt_hid_device_register_app(&app, &qos, &qos);
        break;
    case ESP_HIDD_DEINIT_EVT:
        if (param->deinit.status == ESP_HIDD_SUCCESS || param->deinit.status == ESP_HIDD_NEED_INIT) {
            // Bluedroid delivers send callbacks and this profile barrier through BTC in FIFO order.
            // The disabled profile cannot complete an earlier request after the next init.
            sending = false;
            esp_bt_hid_device_init();
        }
        break;
    case ESP_HIDD_REGISTER_APP_EVT: {
        if (param->register_app.status != ESP_HIDD_SUCCESS)
            break;
        esp_bd_addr_t address;
        bool have_address = param->register_app.in_use;
        if (have_address)
            memcpy(address, param->register_app.bd_addr, sizeof(address));
        else
            have_address = restore_peer(&address);
        esp_bt_cod_t cod = {.service = 1, .major = 5, .minor = 2}; // 0x002508, a gamepad
        esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);
        discoverable(true);
        taskENTER_CRITICAL(&peer_lock);
        known_peer = have_address;
        if (known_peer)
            memcpy(last_peer, address, sizeof(last_peer));
        retry_delay = pdMS_TO_TICKS(450);
        recycling_hid = false;
        TickType_t now = xTaskGetTickCount();
        next_retry = now + (param->register_app.in_use ? 0 : retry_delay);
        set_phase(DISCOVERABLE, now);
        taskEXIT_CRITICAL(&peer_lock);
        esp_bt_gap_set_page_timeout(3200); // 0.625 ms per slot
        pad_stage(5);
        break;
    }
    case ESP_HIDD_OPEN_EVT:
        ESP_LOGI(TAG, "open status %d conn %d", param->open.status, param->open.conn_status);
        if (param->open.status == ESP_HIDD_SUCCESS && param->open.conn_status == ESP_HIDD_CONN_STATE_CONNECTED) {
            xSemaphoreTake(transport, portMAX_DELAY);
            taskENTER_CRITICAL(&peer_lock);
            if (!open_ && !recycling_hid) {
                bt_input_link(false);
                memcpy(connected_peer, param->open.bd_addr, sizeof(connected_peer));
                session++;
                paired = false;
                sent_a = false;
                opened_at = xTaskGetTickCount();
                open_ = true;
                set_phase(HANDSHAKE, opened_at);
            }
            taskEXIT_CRITICAL(&peer_lock);
            xSemaphoreGive(transport);
            pad_stage(6);
            discoverable(false);
        } else if (param->open.conn_status == ESP_HIDD_CONN_STATE_DISCONNECTED) {
            taskENTER_CRITICAL(&peer_lock);
            if (phase == PAGING) {
                retry_after(xTaskGetTickCount());
            }
            taskEXIT_CRITICAL(&peer_lock);
        }
        break;
    case ESP_HIDD_CLOSE_EVT:
        ESP_LOGI(TAG, "close status %d conn %d", param->close.status, param->close.conn_status);
        if (param->close.conn_status == ESP_HIDD_CONN_STATE_DISCONNECTED && open_)
            close_link(false);
        break;
    case ESP_HIDD_VC_UNPLUG_EVT:
        if (param->vc_unplug.status == ESP_HIDD_SUCCESS)
            close_link(true);
        break;
    case ESP_HIDD_INTR_DATA_EVT:
        if (param->intr_data.report_id == 0x01)
            subcommand(param->intr_data.data, param->intr_data.len);
        break;
    default:
        break;
    }
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        ESP_LOGI(TAG, "auth status %d", param->auth_cmpl.stat);
        break;
    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
        ESP_LOGI(TAG, "acl up status %d", param->acl_conn_cmpl_stat.stat);
        taskENTER_CRITICAL(&peer_lock);
        if (param->acl_conn_cmpl_stat.stat == ESP_BT_STATUS_SUCCESS) {
            if (acl_count++ == 0)
                acl_started = xTaskGetTickCount();
        } else if (phase == PAGING && memcmp(last_peer, param->acl_conn_cmpl_stat.bda, sizeof(last_peer)) == 0) {
            retry_after(xTaskGetTickCount());
        }
        taskEXIT_CRITICAL(&peer_lock);
        break;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT: {
        ESP_LOGI(TAG, "acl down reason 0x%02x", param->acl_disconn_cmpl_stat.reason);
        taskENTER_CRITICAL(&peer_lock);
        if (acl_count)
            acl_count--;
        bool lost_hid = open_ && memcmp(connected_peer, param->acl_disconn_cmpl_stat.bda, sizeof(connected_peer)) == 0;
        if (phase == PAGING && memcmp(last_peer, param->acl_disconn_cmpl_stat.bda, sizeof(last_peer)) == 0) {
            retry_after(xTaskGetTickCount());
        }
        taskEXIT_CRITICAL(&peer_lock);
        if (lost_hid)
            close_link(false);
        break;
    }
    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGI(TAG, "mode %d", param->mode_chg.mode);
        if (param->mode_chg.mode != ESP_BT_PM_MD_ACTIVE)
            bt_input_sniff();
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {0};
        if (param->pin_req.min_16_digit) {
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin);
        } else {
            memcpy(pin, "0000", 4);
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        }
        break;
    }
    default:
        break;
    }
}

size_t bt_status(uint8_t *out, size_t cap)
{
    uint8_t extension[48] = {0x42, 0x52, 1};
    memcpy(extension + 12, "HD\x01\x00", 4);
    memcpy(extension + 36, "AK\x01\x00", 4);
    taskENTER_CRITICAL(&peer_lock);
    uint8_t input_fault = observe_queue_fault();
    bool mounted = paired && phase != RECOVERING;
    extension[3] = input_fault ? RECOVERING : phase;
    extension[4] = fault;
    extension[5] = phase == READY && !input_fault;
    if (extension[5] && bt_input_drained())
        extension[5] |= 2;
    uint16_t link = session;
    memcpy(extension + 6, &link, sizeof(link));
    memcpy(extension + 8, &fault_generation, sizeof(fault_generation));
    uint32_t counters[] = {right_down, right_up, left_down, left_up, hid_errors};
    memcpy(extension + 16, counters, sizeof(counters));
    uint32_t a_counters[] = {a_down, a_up};
    memcpy(extension + 40, a_counters, sizeof(a_counters));
    taskEXIT_CRITICAL(&peer_lock);
    size_t len = pad_status(out, cap, mounted);
    if (!len || cap - len < sizeof(extension))
        return 0;
    memcpy(out + len, extension, sizeof(extension));
    return len + sizeof(extension);
}

int bt_live_report(const uint8_t *report, size_t len)
{
    if (len != REPORT_LEN && len != REPORT_LEN + 6)
        return PAD_BAD_LENGTH;

    taskENTER_CRITICAL(&peer_lock);
    int rc = PAD_REFUSED;
    bool failed = observe_queue_fault() != 0;
    if (len == REPORT_LEN) {
        rc = pad_live_report(report);
    } else {
        uint16_t link;
        uint32_t generation;
        memcpy(&link, report + REPORT_LEN, sizeof(link));
        memcpy(&generation, report + REPORT_LEN + sizeof(link), sizeof(generation));
        if (!failed && !pad_playing() && phase == READY && link == (uint16_t)session && generation == fault_generation)
            rc = pad_live_report(report);
    }
    observe_queue_fault();
    taskEXIT_CRITICAL(&peer_lock);
    return rc;
}

// Classic boards reset into the ROM loader through their serial chip's DTR/RTS; a restart is enough.
void pad_enter_loader(void)
{
    esp_restart();
}

void app_main(void)
{
    pad_init();
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_GPIO, 0);
    gpio_reset_pin(BOOT_GPIO);
    gpio_set_direction(BOOT_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOOT_GPIO, GPIO_PULLUP_ONLY);
    replies = xQueueCreate(8, sizeof(struct reply_frame));
    transport = xSemaphoreCreateMutex();
    configASSERT(replies && transport);
    bt_input_link(false);
    uart_link_start();

    esp_err_t err = nvs_flash_init(); // Bluedroid keeps the Switch's link key here
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    pad_stage(1);
    esp_read_mac(mac, ESP_MAC_BT);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bt_sleep_disable(); // friendmaker: modem sleep breaks pairing with a Switch Lite
    pad_stage(2);
    esp_bluedroid_config_t bcfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bcfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    pad_stage(3);

    esp_bt_gap_register_callback(gap_cb);
    esp_bt_gap_set_device_name("Pro Controller");
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_bt_pin_code_t pin = {0};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);
    esp_bt_hid_device_register_callback(hidd_cb);
    ESP_ERROR_CHECK(esp_bt_hid_device_init());
    pad_stage(4);
    xTaskCreate(sender_task, "pad_bt", 4096, NULL, 5, NULL);
}
