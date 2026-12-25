#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;
    float accel_x;   // m/s^2
    float accel_y;   // m/s^2
    float accel_z;   // m/s^2
    float gyro_x;    // deg/s
    float gyro_y;    // deg/s
    float gyro_z;    // deg/s
    float temp_c;    // Celsius
    float pitch_deg; // -90..90
    float roll_deg;  // -180..180
} buddy_imu_data_t;

// QMI8658 interrupt lines (Waveshare schematic: QMI_INT1 -> GPIO17, QMI_INT2 -> GPIO21).
// INT2 doubles as data-ready on the QMI8658, so wake-on-motion uses INT1.
#define BUDDY_IMU_INT1_GPIO 17
#define BUDDY_IMU_INT2_GPIO 21

typedef enum {
    BUDDY_IMU_MODE_OFF = 0,  // accel + gyro powered down
    BUDDY_IMU_MODE_MOTION,   // accel only, low-power 21 Hz, +-4 g (face gestures)
    BUDDY_IMU_MODE_WOM,      // accel only, low-power wake-on-motion on INT1
    BUDDY_IMU_MODE_FULL,     // accel + gyro 250 Hz (Diag page)
} buddy_imu_mode_t;

typedef struct {
    buddy_imu_mode_t mode;
    float ax_g, ay_g, az_g;   // last accel sample (sensor frame, g)
    uint32_t wom_irqs;        // wake-on-motion interrupts since boot
    float peak_dev_g;         // largest ||a| - 1 g| since the previous stats read (resets it)
} buddy_imu_stats_t;

// Called from the GPIO ISR when wake-on-motion fires (keep it IRAM-safe and short).
typedef void (*buddy_imu_wake_isr_cb_t)(void);

esp_err_t buddy_imu_init(i2c_master_bus_handle_t i2c_bus);
bool buddy_imu_is_ready(void);

// Switches the sensor mode. Thread-safe; does I2C work, never call from an ISR or
// an LVGL callback.
esp_err_t buddy_imu_set_mode(buddy_imu_mode_t mode);
buddy_imu_mode_t buddy_imu_get_mode(void);

// Full sample (accel m/s^2 + gyro + temperature), meaningful in MODE_FULL.
esp_err_t buddy_imu_read(buddy_imu_data_t *out);
// Accel only, in g (sensor frame: X right, Y up, Z out of the PCB per the silkscreen).
esp_err_t buddy_imu_read_accel_g(float *x, float *y, float *z);

// Wake-on-motion: register the ISR callback, then clear the latched event after it fires.
void buddy_imu_set_wake_cb(buddy_imu_wake_isr_cb_t cb);
esp_err_t buddy_imu_wom_ack(void);

// Arms/disarms GPIO17 level-triggered wakeup for ESP32-S3 Light Sleep while in WOM mode.
void buddy_imu_set_light_sleep_wakeup(bool enable);
int buddy_imu_get_int1_level(void);

void buddy_imu_get_stats(buddy_imu_stats_t *out);

#ifdef __cplusplus
}
#endif
