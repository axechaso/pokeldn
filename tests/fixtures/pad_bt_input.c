#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "bt_input.h"

const uint8_t pad_neutral[REPORT_LEN] = {0, 0, 8, 128, 128, 128, 128, 0};
static const uint8_t right[REPORT_LEN] = {0, 0, 2, 128, 128, 128, 128, 0};
static const uint8_t left[REPORT_LEN] = {0, 0, 6, 128, 128, 128, 128, 0};
static uint32_t now;
uint32_t xTaskGetTickCount(void) { return now; }

static void expect_report(const uint8_t *report, unsigned line)
{
    uint8_t out[REPORT_LEN];
    bool available = bt_input_next(out);
    if (!available)
        fprintf(stderr, "expected a report at line %u, tick %u\n", line, now);
    assert(available);
    assert(memcmp(out, report, REPORT_LEN) == 0);
    assert(!bt_input_next(out));  // one outstanding 0x30
}

#define expect(report) expect_report((report), __LINE__)

static void start(void)
{
    bt_input_link(false);
    bt_input_link(true);
    assert(bt_input_drained());
}

int main(void)
{
    uint8_t out[REPORT_LEN];
    now = UINT32_MAX - 1010;
    start();
    now += 100;
    bt_input_sniff();
    assert(!bt_input_next(out));
    assert(bt_input_write(right, NULL));
    assert(!bt_input_next(out));
    now += 50;
    assert(bt_input_write(pad_neutral, NULL));  // a whole tap falls inside the stock sniff window
    now += 199;
    assert(!bt_input_next(out));
    now++;
    expect(right);
    bt_input_complete(false);
    now += 44;
    assert(!bt_input_next(out));
    now++;
    expect(right);
    bt_input_complete(true);
    now += 44;
    assert(!bt_input_next(out));
    now++;
    expect(pad_neutral);
    bt_input_complete(false);
    now += 45;
    expect(pad_neutral);
    bt_input_complete(true);
    now += 99;
    bt_input_replied();
    now += 99;
    assert(!bt_input_next(out));
    now++;
    expect(pad_neutral);
    bt_input_complete(true);

    bt_input_link(true);

    // A full queue invalidates an already submitted head and prioritizes release.
    uint32_t epoch;
    assert(bt_input_session(&epoch));
    for (unsigned i = 0; i < 32; i++)
        assert(bt_input_write(i % 2 ? left : right, NULL));
    assert(bt_input_write(left, NULL));  // a duplicate needs no slot
    expect(right);
    assert(!bt_input_write(right, NULL));
    assert(bt_input_fault() == BT_INPUT_FULL);
    assert(!bt_input_drained());
    assert(!bt_input_write(left, &epoch));
    bt_input_complete(true);
    expect(pad_neutral);
    bt_input_complete(true);
    assert(bt_input_drained());
    assert(!bt_input_next(out));

    // Recovery clears the old queue and cannot resume an old macro.
    bt_input_link(true);
    assert(!bt_input_write(right, &epoch));
    assert(bt_input_session(&epoch));
    assert(bt_input_write(right, &epoch));
    now += 500;
    expect(pad_neutral);
    assert(bt_input_fault() == BT_INPUT_EXPIRED);
    bt_input_complete(true);
    bt_input_link(true);

    // Sustained HID errors can invalidate the next edge while preserving a safety release.
    assert(bt_input_write(right, NULL));
    expect(right);
    bt_input_complete(false);
    bt_input_abort(5);
    assert(bt_input_fault() == 5);
    assert(!bt_input_write(left, NULL));
    now += 45;
    expect(pad_neutral);
    bt_input_complete(true);
    assert(bt_input_drained());
    bt_input_link(true);

    // STOP replaces an in-flight edge with a neutral and preserves newer valid writes.
    assert(bt_input_write(right, NULL));
    expect(right);
    bt_input_neutral();
    assert(bt_input_write(left, NULL));
    assert(!bt_input_drained());
    bt_input_complete(true);
    expect(pad_neutral);
    bt_input_complete(true);
    expect(left);
    bt_input_complete(true);
    assert(bt_input_drained());
    bt_input_link(true);

    // Alternating live reports at the EasyCon throttle must not accumulate transport jitter.
    unsigned delivered = 0;
    for (unsigned t = 0; t < 300010; t++, now++) {
        if (t < 300000 && t % 30 == 0)
            assert(bt_input_write(t / 30 % 2 ? left : right, NULL));
        if (t % 3 == 0 && bt_input_next(out)) {
            assert(memcmp(out, delivered % 2 ? left : right, REPORT_LEN) == 0);
            assert(t >= delivered * 30 && t - delivered * 30 <= 40);
            delivered++;
        }
        if (t % 3 == 2)
            bt_input_complete(true);
    }
    assert(delivered == 10000);

    assert(bt_input_write(right, NULL));
    bt_input_link(false);
    assert(!bt_input_next(out));
    assert(!bt_input_write(right, NULL));
    assert(bt_input_write(pad_neutral, NULL));
    bt_input_link(true);
    now += 100;
    expect(pad_neutral);
    return 0;
}
