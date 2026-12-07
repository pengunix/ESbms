/*
 * Copyright (c) The Libre Solar Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DEEP_SLEEP_H_
#define DEEP_SLEEP_H_

#include <bms/bms.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Log wakeup reason if the MCU woke up from deep sleep.
 */
void deep_sleep_log_wakeup_cause(void);

/**
 * @brief Put all peripherals and the MCU into deep sleep mode.
 *
 * Shuts down LEDs/WS2812, BLE, CAN transceiver, and BMS IC (DEEPSLEEP),
 * configures the power button as the wake-up source, and enters MCU deep sleep.
 * Does not return on platforms with CONFIG_POWEROFF enabled.
 *
 * @param bms Pointer to the BMS context.
 */
void bms_enter_deep_sleep(struct bms_context *bms);

#ifdef __cplusplus
}
#endif

#endif /* DEEP_SLEEP_H_ */
