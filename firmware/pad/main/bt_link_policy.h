#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { STARTING, DISCOVERABLE, PAGING, HANDSHAKE, NEUTRAL_PENDING, READY, RECOVERING };
enum bt_link_action { WAIT_LINK, START_PAGE, END_PAGE, FAIL_HANDSHAKE, CLOSE_HID, RECYCLE_HID };

struct bt_link_watch {
    uint8_t phase;
    bool recycling_hid;
    bool disconnect_issued;
    bool stale_submission;
    bool known_peer;
    bool active_acl;
    bool press;
    bool long_press;
    uint32_t now;
    uint32_t phase_started;
    uint32_t acl_started;
    uint32_t next_retry;
};

// This controller configures FreeRTOS for a 1 kHz tick. All intervals fit in signed tick deltas.
static inline enum bt_link_action bt_link_action(const struct bt_link_watch *state)
{
    uint32_t age = state->now - state->phase_started;
    if (state->recycling_hid)
        return age >= 10000 ? RECYCLE_HID : WAIT_LINK;
    if (state->phase == RECOVERING) {
        if (!state->disconnect_issued)
            return CLOSE_HID;
        return age >= 4000 ? RECYCLE_HID : WAIT_LINK;
    }
    if (state->stale_submission && state->phase != READY)
        return RECYCLE_HID;
    if (state->phase == HANDSHAKE || state->phase == NEUTRAL_PENDING)
        return state->long_press || age >= 10000 ? FAIL_HANDSHAKE : WAIT_LINK;
    if (state->phase == PAGING)
        return age >= 10000 ? END_PAGE : WAIT_LINK;
    if (state->phase == DISCOVERABLE && state->known_peer &&
        (!state->active_acl || state->now - state->acl_started >= 8000) &&
        (state->press || (int32_t)(state->now - state->next_retry) >= 0))
        return START_PAGE;
    return WAIT_LINK;
}
