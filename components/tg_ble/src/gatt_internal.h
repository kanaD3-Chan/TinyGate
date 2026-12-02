#pragma once

#include "freertos/FreeRTOS.h"
#include "tg_ble.h"

/* Protects both halves of the session. No SDK calls while holding this lock. */
extern portMUX_TYPE tg_ble_lock;
bool tg_ble_ready_locked(void);
bool tg_ble_scanning_locked(void);
bool tg_ble_initialized_locked(void);
uintptr_t tg_ble_next_token_locked(void);
bool tg_gatt_connecting_locked(void);
void tg_gatt_clear_locked(bool clear_statistics);
