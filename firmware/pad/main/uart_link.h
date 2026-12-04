#pragma once
#include <stddef.h>
#include <stdint.h>

void uart_link_start(void);
size_t bt_status(uint8_t *out, size_t cap);
int bt_live_report(const uint8_t *report, size_t len);
