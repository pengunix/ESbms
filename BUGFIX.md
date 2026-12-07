# Bug Fixes & Low-Power Deep Sleep Summary (`bms_c1`)

This document summarizes the root causes, firmware fixes, and hardware verification results completed on the **Libre Solar BMS C1** (`esp32c3` + `BQ76952`) board.

---

## 1. Battery Drain / Deep-Discharge Damage During Low-Voltage Fault

### Problem
When the battery ran out and triggered a cell undervoltage fault (`BMS_ERR_CELL_UNDERVOLTAGE`), the state machine entered `SM_ERROR` and remained there indefinitely. All high-draw peripherals (ESP32-C3 CPU, BLE radio, CAN transceiver, WS2812 LED strip, GPIO status LEDs, and BQ76952 in `NORMAL` mode) stayed powered on (~50–100+ mA), continuing to discharge the depleted pack until permanent cell damage.

### Root Causes
1. `SM_ERROR` in `app/src/bms_state_machine.c` had no timeout or sleep transition.
2. `SM_SHUTDOWN` repeatedly called `bms_ic_set_mode(..., BMS_IC_MODE_OFF)` from `bms_sm_thread` (racing on I2C with `main()`) and did not power down MCU peripherals or enter ESP32-C3 deep sleep.
3. `drivers/bms_ic/bq769x2/bq769x2.c` did not implement `BMS_IC_MODE_STANDBY` (`DEEPSLEEP`), did not exit `DEEPSLEEP` on activation, and only sent `SHUTDOWN` (`0x0010`) once instead of the required consecutive pair.
4. `err_entry()` did not update `bms->state`, leaving `leds.c` displaying the previous operating state (e.g., `BMS_STATE_NORMAL`) instead of error status.

### Fix
- **Configurable 1-minute UV fault timeout** (`app/Kconfig`, `app/src/bms_state_machine.c`):
  - Added `CONFIG_BMS_UV_DEEP_SLEEP_TIMEOUT_S` (default `60` s, range `10–3600` s).
  - Tracked how long `BMS_ERR_CELL_UNDERVOLTAGE` has been active in `SM_ERROR`; once elapsed ≥ 60 s, transitions to `SM_SHUTDOWN`.
  - Set `bms->state = BMS_STATE_OFF` in `err_entry()`.
- **Race-free peripheral & MCU deep sleep** (`app/src/deep_sleep.h`, `app/src/deep_sleep.c`, `app/src/main.c`, `app/src/CMakeLists.txt`, `app/boards/bms_c1.conf`):
  - Enabled `CONFIG_POWEROFF=y` for `bms_c1`.
  - Executed `bms_enter_deep_sleep()` from `main()` when `bms.state == BMS_STATE_SHUTDOWN` (eliminating I2C concurrency with `bms_sm_thread`).
  - Shutdown sequence before calling `sys_poweroff()`:
    1. Waits for the power button (`GPIO3`) to be released (`button_wait_release()`).
    2. Blanks WS2812 LEDs and halts SPI2 updates (`app/src/ws2812_led.c`), and drives GPIO red/green LEDs low.
    3. Stops BLE advertising and calls `bt_disable()` (powers down the ESP32-C3 BLE controller).
    4. Calls `can_stop()` (puts `SN65HVD230` transceiver into standby on `GPIO10`) and holds `GPIO10` across deep sleep via `gpio_hold_en()` / `gpio_deep_sleep_hold_en()` (automatically released at `POST_KERNEL` priority `0` on next boot).
    5. Forces all MOSFETs off and puts BQ76952 into `DEEPSLEEP` (`BMS_IC_MODE_STANDBY`).
    6. Arms ESP32-C3 deep-sleep wakeup sources (button + charger).
    7. Flushes console logs and enters ESP32-C3 deep sleep via `sys_poweroff()`.
- **BQ76952 `DEEPSLEEP` & `SHUTDOWN` protocol** (`drivers/bms_ic/bq769x2/bq769x2.c`, `bq769x2_registers.h`):
  - Implemented `bq769x2_enter_deepsleep()` (`BMS_IC_MODE_STANDBY`): sends `ALL_FETS_OFF`, waits 10 ms, sends `DEEPSLEEP` (`0x000F`) twice with a 20 ms gap per TI TRM, polls `CONTROL_STATUS (0x00)` bit 2 (`0x0004`) to confirm entry, with retry.
  - Updated `bq769x2_activate()` to clear latched alarms, detect `DEEPSLEEP` via `CONTROL_STATUS`, send `EXIT_DEEPSLEEP` (`0x000E`), wait 300 ms for the initial ADC scan, and always exit `CONFIG_UPDATE` mode even if cell detection fails.
  - Fixed `bq769x2_enter_shutdown()` (`BMS_IC_MODE_OFF`) to send `SHUTDOWN` (`0x0010`) twice consecutively.
- **Power-button wakeup** (`app/src/button.h`, `app/src/button.c`):
  - Added `button_wait_release()` and `button_enable_wakeup()` arming `GPIO3` (`sw-pwr`, active-HIGH) for ESP32-C3 deep-sleep wakeup (supporting both ESP-IDF 5.x `esp_deep_sleep_enable_gpio_wakeup` and ESP-IDF 6.x `esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown`).

---

## 2. Charger Wakeup from Deep Sleep & UV-Fault Recovery Charging

### Feature / Fix
- **Charger wakeup via BQ76952 `ALERT` (`GPIO2`)** (`boards/libresolar/bms_c1/bms_c1.dts`, `drivers/bms_ic/bq769x2/bq769x2.c`, `bq769x2_interface.h/.c`, `bq769x2_registers.h`, `app/src/deep_sleep.c`):
  - Configured BQ76952 `ALERT` pin (`0x92FC`) as **open-drain, active-LOW (`0x82`)** and updated `alert-gpios = <&gpio0 2 GPIO_ACTIVE_LOW>` so ESP32-C3 strapping pin `GPIO2` stays HIGH via pull-up during idle and button wakeup.
  - Added `bq769x2_direct_write_u2()` to set `Alarm Enable (0x66)` to `WAKE | FULLSCAN | INITCOMP` (`0x0281`) and clear `Alarm Status (0x62)` (`0xFFFF`) upon entering `DEEPSLEEP`.
  - When a charger pulls the BQ76952 `LD` pin > ~1.45 V (`DPSLP_PD = 1` in `Power Config`), BQ76952 exits `DEEPSLEEP` and drives `ALERT` (`GPIO2`) LOW, waking ESP32-C3 alongside button wakeup (`GPIO3` HIGH).
  - Added startup wakeup-cause logging distinguishing power-button wakeup vs. charger/BMS `ALERT` wakeup.
- **UV-fault recovery charging** (`app/src/bms_state_machine.c`):
  - In `SM_ERROR`, if **`BMS_ERR_CELL_UNDERVOLTAGE` is the only active fault** and a valid charger voltage is detected (`external_voltage > total_voltage + 0.5 V` and `<= pack_ov` for ~3 s), transitions to `SM_CHARGE`.
  - During UV recovery charging, `SM_CHARGE` enables **CHG/PCHG FETs only** (keeping DSG/PDSG off) and allows `SM_CHARGING` to continue until `BMS_ERR_CELL_UNDERVOLTAGE` clears in hardware, at which point the latched UV flag is cleared and normal FET operation resumes.

---

## 3. Overcurrent (`OCD1` / `OCC`) Fault Could Not Recover via 5-Second Long Press

### Problem
After an overcurrent fault triggered `SM_ERROR`, long-pressing the power button for 5 seconds failed to clear the fault and exit `SM_ERROR`.

### Root Cause
`err_run()` requires hardware fault flags to be clear (`bms->ic_data.error_flags == 0`) before a 5-second long press exits `SM_ERROR` to `SM_OFF`. However, `bq769x2.c` never configured the BQ76952 overcurrent recovery thresholds, leaving TI's factory defaults:
- `Protections:OCD:Recovery Threshold` (`0x928D`) = **`+200 mA`** (requires ≥ +200 mA **charge** current to clear `OCD1`).
- `Protections:OCC:Recovery Threshold` (`0x9288`) = **`-200 mA`** (requires ≤ −200 mA **discharge** current, or `PACK ≤ Stack − 2 V`, to clear `OCC`).

Because `SM_ERROR` disables **both** CHG and DSG FETs (`0 mA`), pack current could never reach `+200 mA` or `-200 mA`, permanently deadlocking `SAFETY_STATUS_A.OCD1` / `OCC` at `1`.

### Fix
- **`drivers/bms_ic/bq769x2/bq769x2.c`**:
  - In `bq769x2_configure_dis_ocp()`: set `BQ769X2_PROT_OCD_RECOV_THRESHOLD` (`0x928D`) = **`-200` mA**, so `OCD1` clears automatically 3 s after discharge stops (`0 mA >= -200 mA`).
  - In `bq769x2_configure_chg_ocp()`: set `BQ769X2_PROT_OCC_RECOVERY` (`0x9288`) = **`+200` mA**, so `OCC` clears automatically 3 s after charging stops (`0 mA <= +200 mA`).
  - All FETs remain forced OFF in `SM_ERROR` until the user explicitly performs the 5-second long press (which exits safely to `SM_OFF`).
- **`app/src/bms_state_machine.c`**:
  - Added warning logging when `BTN_EVT_LONG_PRESS_5S` is ignored because hardware `ic_data.error_flags` is still non-zero (showing the exact active flag mask).

---

## 4. Zephyr 4.5 / ThingSet SDK Build Compatibility Fixes

To build and flash against the installed Zephyr `4.5.99` and latest `thingset-zephyr-sdk` / `thingset-node-c`:
- Added required `full_name` field to all `boards/libresolar/*/board.yml` files.
- Updated `boards/libresolar/bms_c1/bms_c1.dts` (`espressif/esp32c3/esp32c3.dtsi`, `sram1`, 4 MB `&flash0` `reg`/`ranges`) and `boards/libresolar/bms_c1/Kconfig.bms_c1` (`select SOC_ESP32C3`).
- Updated `data_objects_update_conf()` signature in `app/src/data_objects.h` and `app/src/data_objects.c` to match `thingset-node-c` (`int (*)(enum thingset_callback_reason, const struct thingset_data_object *)`).

---

## 5. Hardware Verification & Remaining Notes

### Verified on Connected `bms_c1` v0.4 Board
- Undervoltage fault (`SM_ERROR`) → after 60 s enters `SM_SHUTDOWN` → disables BLE, stops CAN transceiver, confirms `BMS IC entered DEEPSLEEP (control_status=0x0004)`, arms `GPIO3` (HIGH) and `GPIO2` (LOW), and enters ESP32-C3 deep sleep (`/dev/ttyACM0` disconnects with zero spurious wakeups).
- Power-button press wakes ESP32-C3 cleanly and re-activates BQ76952 from `DEEPSLEEP`.
- Updated `OCC_RECOVERY` (`+200 mA`) and `OCD_RECOV_THRESHOLD` (`-200 mA`) flashed and verified to configure without I2C errors.

### Hardware Notes to Keep in Mind
- **BQ76952 I2C CRC (`crc-enabled`)**: `boards/libresolar/bms_c1/bms_c1.dts` still has `crc-enabled;` (matching `BQ7695202`), whereas the connected test board's BQ76952 has `COMM_TYPE = 0x00` (non-CRC I2C). The test build used a temporary overlay (`/tmp/no_crc.overlay` deleting `crc-enabled`). Remove `crc-enabled;` from `bms_c1.dts` if all target boards use non-CRC `BQ76952` chips.
- **Pin sharing in `bms_c1.dts`**: `twai_default` RX (`TWAI_RX_GPIO4`) and `spim2_default` MOSI (`SPIM2_MOSI_GPIO4` for WS2812) currently both reference `GPIO4`.

---

## Modified & Added Files

| File | Purpose |
| --- | --- |
| `app/src/deep_sleep.h`, `app/src/deep_sleep.c` | Peripheral teardown, CAN standby hold/release, dual GPIO wakeup, wakeup-cause logging, `sys_poweroff()` |
| `app/src/bms_state_machine.c` | 60 s UV deep-sleep timeout, UV-only charger recovery, `err_entry` state fix, long-press diagnostic log |
| `app/src/main.c` | Startup wakeup-cause log, main-thread `BMS_STATE_SHUTDOWN` → `bms_enter_deep_sleep()` handoff |
| `app/src/button.h`, `app/src/button.c` | `button_wait_release()` and `button_enable_wakeup()` for ESP32-C3 deep-sleep wakeup |
| `app/src/ws2812_led.c` | Blank strip and halt SPI updates in `SM_SHUTDOWN` |
| `app/src/CMakeLists.txt` | Added `deep_sleep.c` |
| `app/Kconfig`, `app/boards/bms_c1.conf` | `CONFIG_BMS_UV_DEEP_SLEEP_TIMEOUT_S=60`, `CONFIG_POWEROFF=y` |
| `app/src/data_objects.h`, `app/src/data_objects.c` | Updated `data_objects_update_conf()` signature for `thingset-node-c` |
| `drivers/bms_ic/bq769x2/bq769x2.c` | `DEEPSLEEP`/`EXIT_DEEPSLEEP`, `ALERT` wake-alarm arming, double-write `SHUTDOWN`, `OCD`/`OCC` recovery thresholds |
| `drivers/bms_ic/bq769x2/bq769x2_registers.h` | `BQ769X2_CTRL_STATUS_DEEPSLEEP` and `BQ769X2_ALARM_*` bit definitions |
| `drivers/bms_ic/bq769x2/bq769x2_interface.h/.c` | Added `bq769x2_direct_write_u2()` |
| `boards/libresolar/bms_c1/bms_c1.dts` | `alert-pin-config = <0x82>`, `GPIO_ACTIVE_LOW` on `alert-gpios`, Zephyr 4.5 ESP32-C3 DTS updates |
| `boards/libresolar/bms_c1/Kconfig.bms_c1` | Updated `select SOC_ESP32C3` for Zephyr 4.5 |
| `boards/libresolar/*/board.yml` | Added `full_name` for Zephyr 4.5 board schema |
