#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool present;
    bool vbus_in;
    bool battery_connected;
    bool charging;
    int battery_percent;   // 0..100, or -1 if no battery connected
    uint16_t vbat_mv;
    uint16_t vbus_mv;
    uint16_t vsys_mv;
    uint8_t chip_id;
} buddy_power_status_t;

esp_err_t buddy_power_init(i2c_master_bus_handle_t i2c_bus);
esp_err_t buddy_power_read(buddy_power_status_t *out);
bool buddy_power_is_ready(void);

#ifdef __cplusplus
}
#endif
