/*
 * Copyright (c) The Libre Solar Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Include ESP-IDF headers first to avoid BIT() macro redefinition warnings */
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32) || defined(CONFIG_SOC_SERIES_ESP32C3)
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>
#endif

#include "deep_sleep.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#if defined(CONFIG_BT)
#include <zephyr/bluetooth/bluetooth.h>
#endif

#if defined(CONFIG_CAN)
#include <zephyr/drivers/can.h>
#endif

#if defined(CONFIG_POWEROFF)
#include <zephyr/sys/poweroff.h>
#endif

#include "button.h"
#include "leds.h"

LOG_MODULE_REGISTER(deep_sleep, CONFIG_LOG_DEFAULT_LEVEL);

#if defined(CONFIG_CAN) && DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(thingset_can))
#define HAS_CAN_BUS  1
#define CAN_BUS_NODE DT_CHOSEN(thingset_can)
#if DT_NODE_HAS_PROP(CAN_BUS_NODE, phys)
#define CAN_PHY_NODE DT_PHANDLE(CAN_BUS_NODE, phys)
#if DT_NODE_HAS_PROP(CAN_PHY_NODE, standby_gpios)
#define HAS_CAN_STANDBY_GPIO 1
#define CAN_STANDBY_PIN      DT_GPIO_PIN(CAN_PHY_NODE, standby_gpios)
#endif
#endif
#endif

#if DT_NODE_HAS_PROP(DT_ALIAS(bms_ic), alert_gpios)
#define HAS_BMS_ALERT_GPIO 1
static const struct gpio_dt_spec bms_alert_gpio =
    GPIO_DT_SPEC_GET(DT_ALIAS(bms_ic), alert_gpios);
#endif

#if defined(CONFIG_SOC_SERIES_ESP32C3) && defined(HAS_CAN_STANDBY_GPIO)
static int deep_sleep_release_gpio_holds(void)
{
    /*
     * Release any GPIO hold latched before entering deep sleep so the CAN
     * transceiver driver can control its standby pin normally after wakeup.
     */
    gpio_hold_dis((gpio_num_t)CAN_STANDBY_PIN);
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_dis();
#endif
    return 0;
}

SYS_INIT(deep_sleep_release_gpio_holds, POST_KERNEL, 0);
#endif

void deep_sleep_log_wakeup_cause(void)
{
#if defined(CONFIG_SOC_SERIES_ESP32C3)
    bool woke_from_gpio = false;
    uint32_t causes = 0;

#if defined(SOC_GPIO_SUPPORT_HP_PERIPH_PD_SLEEP_WAKEUP)
    causes = esp_sleep_get_wakeup_causes();
    woke_from_gpio = (causes & BIT(ESP_SLEEP_WAKEUP_GPIO)) != 0;
#else
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    woke_from_gpio = (cause == ESP_SLEEP_WAKEUP_GPIO);
    if (cause != ESP_SLEEP_WAKEUP_UNDEFINED) {
        causes = BIT(cause);
    }
#endif

    if (woke_from_gpio) {
        uint64_t mask = esp_sleep_get_gpio_wakeup_status();
#if defined(HAS_BMS_ALERT_GPIO)
        if (mask & BIT64(bms_alert_gpio.pin)) {
            LOG_INF("Woke up from deep sleep via charger / BMS ALERT (GPIO %d, mask: 0x%llx)",
                    bms_alert_gpio.pin, (unsigned long long)mask);
        }
        else
#endif
        {
            LOG_INF("Woke up from deep sleep via power button (GPIO mask: 0x%llx)",
                    (unsigned long long)mask);
        }
    }
    else if (causes & ~BIT(ESP_SLEEP_WAKEUP_UNDEFINED)) {
        LOG_INF("Woke up from deep sleep (causes: 0x%08x)", causes);
    }
#endif
}

static void deep_sleep_arm_charger_wakeup(void)
{
#if defined(CONFIG_SOC_SERIES_ESP32C3) && defined(HAS_BMS_ALERT_GPIO)
    if (!gpio_is_ready_dt(&bms_alert_gpio)) {
        LOG_WRN("BMS ALERT GPIO device not ready");
        return;
    }

    int err = gpio_pin_configure_dt(&bms_alert_gpio, GPIO_INPUT);
    if (err != 0) {
        LOG_WRN("Failed to configure BMS ALERT GPIO %d: %d", bms_alert_gpio.pin, err);
        return;
    }

    /* Allow ALERT line to settle after Alarm Status clear */
    k_sleep(K_MSEC(5));

    if (gpio_pin_get_dt(&bms_alert_gpio) == 1) {
        LOG_WRN("BMS ALERT GPIO %d is already active; skipping charger wakeup arm",
                bms_alert_gpio.pin);
        return;
    }

    esp_err_t esp_err;
    uint64_t pin_mask = BIT64(bms_alert_gpio.pin);

#if defined(SOC_GPIO_SUPPORT_HP_PERIPH_PD_SLEEP_WAKEUP)
    esp_err = esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown(
        pin_mask, (bms_alert_gpio.dt_flags & GPIO_ACTIVE_LOW) ? ESP_GPIO_WAKEUP_GPIO_LOW
                                                              : ESP_GPIO_WAKEUP_GPIO_HIGH);
#else
    esp_err = esp_deep_sleep_enable_gpio_wakeup(
        pin_mask, (bms_alert_gpio.dt_flags & GPIO_ACTIVE_LOW) ? ESP_GPIO_WAKEUP_GPIO_LOW
                                                              : ESP_GPIO_WAKEUP_GPIO_HIGH);
#endif
    if (esp_err != ESP_OK) {
        LOG_WRN("Failed to arm charger wakeup on ALERT GPIO %d: %d", bms_alert_gpio.pin, esp_err);
        return;
    }

    LOG_INF("Armed ESP32-C3 deep-sleep charger wakeup on BMS ALERT GPIO %d (level=%s)",
            bms_alert_gpio.pin, (bms_alert_gpio.dt_flags & GPIO_ACTIVE_LOW) ? "LOW" : "HIGH");
#endif
}

void bms_enter_deep_sleep(struct bms_context *bms)
{
    int err;

    LOG_INF("Preparing all peripherals for deep sleep...");

    /*
     * Wait for the power button to be released before arming level-triggered
     * deep-sleep wakeup, otherwise the MCU would wake up immediately.
     */
    button_wait_release();

    /*
     * Allow LED / WS2812 threads to finish applying the SHUTDOWN (all-off) state,
     * then force GPIO LEDs off explicitly.
     */
    k_sleep(K_MSEC(150));
    leds_chg_set(false);
    leds_dis_set(false);

#if defined(CONFIG_BT)
    if (bt_is_ready()) {
        (void)bt_le_adv_stop();
        err = bt_disable();
        if (err != 0 && err != -EALREADY) {
            LOG_WRN("Failed to disable Bluetooth: %d", err);
        }
        else {
            LOG_INF("Bluetooth disabled");
        }
    }
#endif

#if defined(HAS_CAN_BUS)
    const struct device *can_dev = DEVICE_DT_GET(CAN_BUS_NODE);
    if (device_is_ready(can_dev)) {
        err = can_stop(can_dev);
        if (err != 0 && err != -EALREADY) {
            LOG_WRN("Failed to stop CAN controller: %d", err);
        }
        else {
            LOG_INF("CAN controller stopped (transceiver in standby)");
        }
    }
#if DT_NODE_HAS_PROP(DT_ALIAS(bms_ic), alert_gpios)
#define HAS_BMS_ALERT_GPIO 1
static const struct gpio_dt_spec bms_alert_gpio =
    GPIO_DT_SPEC_GET(DT_ALIAS(bms_ic), alert_gpios);
#endif

#if defined(CONFIG_SOC_SERIES_ESP32C3) && defined(HAS_CAN_STANDBY_GPIO)
    /* Hold CAN transceiver standby GPIO high across ESP32-C3 deep sleep */
    gpio_hold_en((gpio_num_t)CAN_STANDBY_PIN);
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_en();
#endif
#endif
#endif

    /* Put BMS IC into DEEPSLEEP (MOSFETs off, low-power, I2C wakeable via EXIT_DEEPSLEEP) */
#ifdef CONFIG_BMS_IC_SWITCHES
    (void)bms_ic_set_switches(bms->ic_dev, 0);
#endif
    err = bms_ic_set_mode(bms->ic_dev, BMS_IC_MODE_STANDBY);
    if (err == -ENOTSUP) {
        LOG_WRN("BMS IC standby mode unsupported, falling back to OFF");
        err = bms_ic_set_mode(bms->ic_dev, BMS_IC_MODE_OFF);
    }
    if (err != 0) {
        LOG_ERR("Failed to put BMS IC into deep sleep: %d", err);
    }

    /* Configure power button and BMS IC ALERT (charger detect) as deep-sleep wakeup sources */
    err = button_enable_wakeup();
    if (err != 0) {
        LOG_ERR("Failed to configure button wakeup: %d", err);
    }
    deep_sleep_arm_charger_wakeup();

    LOG_INF("Entering MCU deep sleep (press power button or connect charger to wake)");
    /* Flush UART / USB serial logs before shutting down the digital domain */
    k_sleep(K_MSEC(100));

#if defined(CONFIG_POWEROFF)
    sys_poweroff();
#else
    LOG_WRN("CONFIG_POWEROFF not enabled; halting thread");
    k_sleep(K_FOREVER);
#endif
}
