// Classic HID input history. The UART and macro player can change state between radio polls.
#pragma once
#include "player.h"

enum { BT_INPUT_FULL = 3, BT_INPUT_EXPIRED = 4 };

// A live write passes NULL. A macro supplies its original input epoch.
bool bt_input_write(const uint8_t *report, const uint32_t *expected_epoch);
void bt_input_neutral(void);
void bt_input_latest(uint8_t *out);
void bt_input_link(bool up);
bool bt_input_session(uint32_t *out);
uint8_t bt_input_fault(void);
void bt_input_abort(uint8_t reason);
bool bt_input_drained(void);
void bt_input_sniff(void);
void bt_input_replied(void);
bool bt_input_next(uint8_t *out);
void bt_input_complete(bool accepted);
