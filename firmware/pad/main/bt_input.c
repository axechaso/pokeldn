#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bt_input.h"

#define CAPACITY 32
#define MAX_AGE_MS 500

struct change {
    uint8_t report[REPORT_LEN];
    TickType_t at;
};

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static struct change changes[CAPACITY];
static uint32_t head, count, flight_head, epoch;
static uint8_t latest[REPORT_LEN], committed[REPORT_LEN];
static bool online, in_flight, flight_is_change, delivered, priority_neutral;
static uint8_t fault;
static TickType_t last_input, last_change, last_packet;
static TickType_t backoff_at, backoff_ticks, sniff_at, sniff_ticks;

static void append(TickType_t now)
{
    struct change *c = &changes[(head + count) % CAPACITY];
    memcpy(c->report, latest, REPORT_LEN);
    c->at = now;
    count++;
}

static void clear_history(void)
{
    head += count + 1;  // invalidate a pending completion even when STOP leaves a new head
    count = 0;
    delivered = false;
    memcpy(latest, pad_neutral, REPORT_LEN);
}

static void fail(uint8_t reason)
{
    fault = reason;
    epoch++;
    clear_history();
    priority_neutral = true;
}

bool bt_input_write(const uint8_t *r, const uint32_t *expected_epoch)
{
    taskENTER_CRITICAL(&lock);
    bool accepted = false;
    if (expected_epoch && (*expected_epoch != epoch || !online || fault)) {
        // A macro belongs to the input session in which it started.
    } else if (!online || fault) {
        accepted = !expected_epoch && memcmp(r, pad_neutral, REPORT_LEN - 1) == 0;
    } else if (memcmp(r, latest, REPORT_LEN - 1) == 0) {
        accepted = true;
    } else if (count == CAPACITY) {
        fail(BT_INPUT_FULL);
    } else {
        memcpy(latest, r, REPORT_LEN);
        append(xTaskGetTickCount());
        accepted = true;
    }
    taskEXIT_CRITICAL(&lock);
    return accepted;
}

void bt_input_neutral(void)
{
    taskENTER_CRITICAL(&lock);
    clear_history();
    priority_neutral = online;
    taskEXIT_CRITICAL(&lock);
}

void bt_input_latest(uint8_t *out)
{
    taskENTER_CRITICAL(&lock);
    memcpy(out, committed, REPORT_LEN);
    taskEXIT_CRITICAL(&lock);
}

void bt_input_link(bool up)
{
    taskENTER_CRITICAL(&lock);
    online = up;
    epoch++;
    clear_history();
    memcpy(committed, pad_neutral, REPORT_LEN);
    in_flight = priority_neutral = false;
    backoff_ticks = sniff_ticks = 0;
    fault = 0;
    last_packet = xTaskGetTickCount();
    taskEXIT_CRITICAL(&lock);
}

bool bt_input_session(uint32_t *out)
{
    taskENTER_CRITICAL(&lock);
    *out = epoch;
    bool ready = online && !fault;
    taskEXIT_CRITICAL(&lock);
    return ready;
}

uint8_t bt_input_fault(void)
{
    taskENTER_CRITICAL(&lock);
    uint8_t reason = fault;
    taskEXIT_CRITICAL(&lock);
    return reason;
}

void bt_input_abort(uint8_t reason)
{
    taskENTER_CRITICAL(&lock);
    if (online && !fault)
        fail(reason);
    taskEXIT_CRITICAL(&lock);
}

bool bt_input_drained(void)
{
    taskENTER_CRITICAL(&lock);
    bool drained = !count && !priority_neutral;
    taskEXIT_CRITICAL(&lock);
    return drained;
}

void bt_input_sniff(void)
{
    taskENTER_CRITICAL(&lock);
    sniff_at = xTaskGetTickCount();
    sniff_ticks = pdMS_TO_TICKS(250);
    taskEXIT_CRITICAL(&lock);
}

void bt_input_replied(void)
{
    taskENTER_CRITICAL(&lock);
    last_packet = xTaskGetTickCount();
    taskEXIT_CRITICAL(&lock);
}

static bool prepare(uint8_t *out, TickType_t now)
{
    if (!online || in_flight)
        return false;
    if (count && now - changes[head % CAPACITY].at >= pdMS_TO_TICKS(MAX_AGE_MS))
        fail(BT_INPUT_EXPIRED);
    if (now - backoff_at < backoff_ticks)
        return false;
    backoff_ticks = 0;
    bool quiet = now - sniff_at < sniff_ticks;
    if (priority_neutral) {
        memcpy(out, pad_neutral, REPORT_LEN);
    } else if (fault) {
        return false;
    } else if (count) {
        const struct change *c = &changes[head % CAPACITY];
        if (delivered) {
            // Preserve a sparse hold from successful delivery, including one delayed by
            // congestion. Fast streams get bounded slack so scheduler jitter cannot accumulate.
            TickType_t gap = c->at - last_input;
            TickType_t slack = pdMS_TO_TICKS(5);
            if (gap > slack && gap <= pdMS_TO_TICKS(50))
                gap -= slack;
            if (gap < pdMS_TO_TICKS(15))
                gap = pdMS_TO_TICKS(15);
            // Schedule from producer timestamps. HID callback latency must not accumulate.
            TickType_t due = c->at;
            if (gap > slack && gap <= pdMS_TO_TICKS(50))
                due -= slack;
            TickType_t guard = last_change + pdMS_TO_TICKS(15);
            if ((int32_t)(guard - due) > 0)
                due = guard;
            // A sparse input arriving after a long idle must not wait for the idle again.
            if ((int32_t)(due - now) > 0)
                return false;
        }
        memcpy(out, c->report, REPORT_LEN);
    } else {
        if (quiet || now - last_packet < pdMS_TO_TICKS(100))
            return false;
        memcpy(out, committed, REPORT_LEN);
    }
    if (now - sniff_at >= sniff_ticks)
        sniff_ticks = 0;
    flight_head = head;
    flight_is_change = count != 0 && !priority_neutral;
    in_flight = true;
    return true;
}

bool bt_input_next(uint8_t *out)
{
    taskENTER_CRITICAL(&lock);
    bool ready = prepare(out, xTaskGetTickCount());
    taskEXIT_CRITICAL(&lock);
    return ready;
}

void bt_input_complete(bool accepted)
{
    taskENTER_CRITICAL(&lock);
    if (in_flight) {
        TickType_t now = xTaskGetTickCount();
        in_flight = false;
        if (accepted) {
            last_packet = now;
            if (flight_head == head && priority_neutral && !flight_is_change) {
                memcpy(committed, pad_neutral, REPORT_LEN);
                priority_neutral = false;
            } else if (flight_is_change && flight_head == head && count) {
                struct change *c = &changes[head % CAPACITY];
                // The in-flight report was transmitted, even if its confirmation arrived late.
                if (now - c->at >= pdMS_TO_TICKS(MAX_AGE_MS)) {
                    fail(BT_INPUT_EXPIRED);
                } else {
                    memcpy(committed, c->report, REPORT_LEN);
                    last_change = now;
                    last_input = c->at;
                    head++;
                    count--;
                    delivered = true;
                }
            }
        } else {
            backoff_at = now;
            backoff_ticks = pdMS_TO_TICKS(45);
        }
    }
    taskEXIT_CRITICAL(&lock);
}
