#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "bt_input.h"
#include "bt_link_policy.h"

const uint8_t pad_neutral[REPORT_LEN] = {0, 0, 8, 128, 128, 128, 128, 0};
static const uint8_t right[REPORT_LEN] = {0, 0, 2, 128, 128, 128, 128, 0};
static const uint8_t left[REPORT_LEN] = {0, 0, 6, 128, 128, 128, 128, 0};
static const uint8_t a_down[REPORT_LEN] = {4, 0, 8, 128, 128, 128, 128, 0};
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

static void sparse_direction(const uint8_t *direction, bool congestion)
{
    uint32_t start_at = now;
    assert(bt_input_write(direction, NULL));
    expect(direction);
    if (congestion) {
        bt_input_complete(false);
        now += 45;
        expect(direction);
    }
    bt_input_complete(true);
    uint32_t pressed_at = now;
    now = start_at + 150;
    assert(bt_input_write(pad_neutral, NULL));
    uint8_t out[REPORT_LEN];
    if (congestion) {
        assert(!bt_input_next(out));
        now = pressed_at + 149;
        assert(!bt_input_next(out));
        now++;
    }
    expect(pad_neutral);
    bt_input_complete(true);
    assert(now - pressed_at == 150);
    assert(bt_input_drained());
    now = start_at + 1000;
}

static void check_link_deadlines(void)
{
    struct bt_link_watch watch = {.phase = PAGING, .now = 10000, .known_peer = true};
    assert(bt_link_action(&watch) == END_PAGE);

    // An ACL held while the receiver boots only pauses paging. It does not recycle HID.
    watch.phase = DISCOVERABLE;
    watch.active_acl = true;
    watch.acl_started = watch.now;
    watch.next_retry = watch.now + 3000;
    watch.now += 7999;
    assert(bt_link_action(&watch) == WAIT_LINK);
    watch.now++;
    assert(bt_link_action(&watch) == START_PAGE);

    // Once HID actually opens, allow it time to perform the player-light handshake.
    watch.phase = HANDSHAKE;
    watch.phase_started = watch.now;
    watch.now += 9999;
    assert(bt_link_action(&watch) == WAIT_LINK);
    watch.now++;
    assert(bt_link_action(&watch) == FAIL_HANDSHAKE);

    watch.phase = RECOVERING;
    watch.phase_started = watch.now;
    assert(bt_link_action(&watch) == CLOSE_HID);
    watch.disconnect_issued = true;
    watch.now += 4000;
    assert(bt_link_action(&watch) == RECYCLE_HID);

    // A late completion may still arrive after CLOSE. Recycle just HID when it never arrives.
    watch.phase = DISCOVERABLE;
    watch.stale_submission = true;
    assert(bt_link_action(&watch) == RECYCLE_HID);
    watch.recycling_hid = true;
    watch.phase_started = watch.now;
    assert(bt_link_action(&watch) == WAIT_LINK);
}

static void rapid_a(unsigned interval)
{
    static const unsigned delays[] = {20, 6, 18, 9, 16, 13, 19, 8, 12};
    uint8_t out[REPORT_LEN];
    unsigned submissions = 0, callbacks = 0;
    unsigned callback_at = 0, last_submission = 0;
    const unsigned edges = 200;
    start();
    for (unsigned t = 0; t < edges * interval; t++, now++) {
        if (t % interval == 0)
            assert(bt_input_write(t / interval % 2 ? pad_neutral : a_down, NULL));
        if (callbacks < submissions && t == callback_at) {
            bt_input_complete(true);
            callbacks++;
        }
        // The HID sender can enqueue the next report only after completion and its poll.
        if (t % 3 == 0 && bt_input_next(out)) {
            assert(submissions < edges);
            assert(memcmp(out, submissions % 2 ? pad_neutral : a_down, REPORT_LEN) == 0);
            assert(t >= submissions * interval && t - submissions * interval <= 2);
            if (submissions)
                assert(t - last_submission >= interval - 5);
            last_submission = t;
            callback_at = t + delays[submissions % (sizeof(delays) / sizeof(delays[0]))];
            submissions++;
        }
    }
    assert(submissions == edges && callbacks == edges);
    assert(bt_input_drained());
    assert(!bt_input_fault());
}

int main(void)
{
    check_link_deadlines();
    uint8_t out[REPORT_LEN];
    now = UINT32_MAX - 1010;
    start();
    now += 100;
    bt_input_sniff();
    assert(!bt_input_next(out));  // idle repeats stay quiet
    assert(bt_input_write(right, NULL));
    expect(right);  // the first distinct edge is eligible even while the link is quiet
    bt_input_complete(false);
    now += 44;
    assert(!bt_input_next(out));
    now++;
    expect(right);
    bt_input_complete(true);
    now += 5;
    assert(bt_input_write(pad_neutral, NULL));
    now += 39;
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

    rapid_a(30);
    rapid_a(50);

    // Accept a report submitted before expiry even if its callback arrives after expiry.
    // A later edge that never left the queue still expires and forces a neutral report.
    start();
    assert(bt_input_write(a_down, NULL));
    now += 490;
    expect(a_down);
    assert(bt_input_write(pad_neutral, NULL));
    now += 20;
    bt_input_complete(true);
    assert(!bt_input_fault());
    bt_input_latest(out);
    assert(memcmp(out, a_down, REPORT_LEN) == 0);
    now += 480;
    expect(pad_neutral);
    assert(bt_input_fault() == BT_INPUT_EXPIRED);
    bt_input_complete(true);
    assert(bt_input_drained());
    bt_input_latest(out);
    assert(memcmp(out, pad_neutral, REPORT_LEN) == 0);

    // Entering low power mid-press must not stretch a 150 ms direction to 300 ms.
    bt_input_link(true);
    assert(bt_input_write(right, NULL));
    expect(right);
    bt_input_complete(true);
    now += 50;
    bt_input_sniff();
    now += 100;
    assert(bt_input_write(pad_neutral, NULL));
    expect(pad_neutral);
    bt_input_complete(true);
    assert(bt_input_drained());

    // The real reproduction uses 150 ms presses separated by 850 ms neutral intervals.
    // A transient HID rejection delays the affected press but does not shorten its dwell.
    bt_input_link(true);
    now += 1000;
    for (unsigned cycle = 0; cycle < 50; cycle++) {
        sparse_direction(right, cycle % 7 == 0);
        sparse_direction(left, cycle % 7 == 3);
        now += 1000;  // WAIT 1000 before the next round
    }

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
