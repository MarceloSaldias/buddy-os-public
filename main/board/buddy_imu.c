#include "buddy_imu.h"

#include <math.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// qmi8658.h defines M_PI unconditionally; avoid macro redefinition warnings.
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

static const char *TAG = "buddy_imu";

// Registers / commands the waveshare qmi8658 component does not expose
#define QMI_REG_CAL1_L      0x0B
#define QMI_REG_CAL1_H      0x0C
#define QMI_REG_STATUSINT   0x2D
#define QMI_CTRL1_INT1_EN   (1u << 3)
#define QMI_STATUSINT_CMD   (1u << 7)
#define QMI_STATUS1_WOM     (1u << 2)
#define QMI_CMD_ACK         0x00
#define QMI_CMD_WRITE_WOM   0x08

// Wake-on-motion: any axis changing by more than this (1 mg / LSB, max 255) fires INT1.
// The UI double-checks with the motion classifier before waking the panel, so this can
// be sensitive; desk taps are filtered out there.
#define IMU_WOM_THRESHOLD_MG 150
#define IMU_WOM_BLANKING     4     // accel samples ignored after arming

// CTRL5: bit0 aLPF_EN, bits2:1 aLPF_MODE (01 = 3.63% of ODR). Fine at 250 Hz (~9 Hz) for
// the Diag page, but at the 21 Hz low-power ODR it is a ~0.8 Hz low-pass that erases
// shakes, so gesture modes run without it.
#define IMU_CTRL5_DIAG       0x03
#define IMU_CTRL5_GESTURE    0x00

static qmi8658_dev_t s_imu_dev;
static bool s_ready = false;
static buddy_imu_mode_t s_mode = BUDDY_IMU_MODE_OFF;
static SemaphoreHandle_t s_lock = NULL;
static volatile buddy_imu_wake_isr_cb_t s_wake_cb = NULL;
static volatile uint32_t s_wom_irqs = 0;
static bool s_gpio_ok = false;
static bool s_sleep_wake_armed = false;
static float s_last_g[3];
static float s_peak_dev_g;   // largest |a| - 1 g deviation since the last stats read

static void IRAM_ATTR wom_gpio_isr(void *arg)
{
    (void)arg;
    // Disable INT1 immediately so level-triggered light-sleep wakeup cannot re-fire in a storm;
    // motion_task switches to MOTION or re-arms WOM afterwards.
    gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
    s_wom_irqs++;
    buddy_imu_wake_isr_cb_t cb = s_wake_cb;
    if (cb) cb();
}

static esp_err_t wr(uint8_t reg, uint8_t val)
{
    return qmi8658_write_register(&s_imu_dev, reg, val);
}

static esp_err_t rd(uint8_t reg, uint8_t *val)
{
    return qmi8658_read_register(&s_imu_dev, reg, val, 1);
}

// CTRL9 command handshake: write the command, wait for CmdDone, then acknowledge.
static esp_err_t ctrl9_cmd(uint8_t cmd)
{
    esp_err_t err = wr(QMI8658_CTRL9, cmd);
    if (err != ESP_OK) return err;
    uint8_t st = 0;
    int i;
    for (i = 0; i < 50; i++) {
        if (rd(QMI_REG_STATUSINT, &st) == ESP_OK && (st & QMI_STATUSINT_CMD)) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (i == 50) {
        ESP_LOGW(TAG, "CTRL9 cmd 0x%02X timed out", cmd);
        wr(QMI8658_CTRL9, QMI_CMD_ACK);
        return ESP_ERR_TIMEOUT;
    }
    err = wr(QMI8658_CTRL9, QMI_CMD_ACK);
    for (i = 0; i < 50; i++) {
        if (rd(QMI_REG_STATUSINT, &st) == ESP_OK && !(st & QMI_STATUSINT_CMD)) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return err;
}

static esp_err_t set_int1(bool enable)
{
    uint8_t c1 = 0;
    esp_err_t err = rd(QMI8658_CTRL1, &c1);
    if (err != ESP_OK) return err;
    c1 = enable ? (c1 | QMI_CTRL1_INT1_EN) : (c1 & (uint8_t)~QMI_CTRL1_INT1_EN);
    return wr(QMI8658_CTRL1, c1);
}

// threshold 0 disables the WoM engine. CAL1_H[7:6] = 00: INT1, initial level low.
static esp_err_t wom_write(uint8_t threshold_mg, uint8_t blanking)
{
    esp_err_t err = wr(QMI_REG_CAL1_L, threshold_mg);
    if (err == ESP_OK) err = wr(QMI_REG_CAL1_H, blanking & 0x3F);
    if (err == ESP_OK) err = ctrl9_cmd(QMI_CMD_WRITE_WOM);
    return err;
}

static void gpio_irq_enable(bool enable)
{
    if (!s_gpio_ok) return;
    if (enable) {
        gpio_intr_enable(BUDDY_IMU_INT1_GPIO);
    } else {
        gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
    }
}

static void init_int_gpio(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUDDY_IMU_INT1_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,  // INT1 is high-Z while disabled
        .intr_type = GPIO_INTR_ANYEDGE,        // WoM toggles the line
    };
    if (gpio_config(&io) != ESP_OK) return;
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio isr service: %s", esp_err_to_name(err));
        return;
    }
    if (gpio_isr_handler_add(BUDDY_IMU_INT1_GPIO, wom_gpio_isr, NULL) != ESP_OK) return;
    gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
    // Keep INT1 input + pulldown active during ESP32-S3 automatic light sleep
    gpio_sleep_sel_dis(BUDDY_IMU_INT1_GPIO);
    s_gpio_ok = true;
}

esp_err_t buddy_imu_init(i2c_master_bus_handle_t i2c_bus)
{
    if (!i2c_bus) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) return ESP_ERR_NO_MEM;
    }

    memset(&s_imu_dev, 0, sizeof(s_imu_dev));
    esp_err_t err = qmi8658_init(&s_imu_dev, i2c_bus, QMI8658_ADDRESS_HIGH);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 init failed at 0x%02X: %s", QMI8658_ADDRESS_HIGH, esp_err_to_name(err));
        return err;
    }
    qmi8658_set_accel_unit_mps2(&s_imu_dev, true);
    qmi8658_set_gyro_unit_dps(&s_imu_dev, true);


    // Power down accel & gyro until the UI picks a mode
    qmi8658_enable_sensors(&s_imu_dev, QMI8658_DISABLE_ALL);
    wom_write(0, 0);
    set_int1(false);
    s_mode = BUDDY_IMU_MODE_OFF;

    init_int_gpio();

    s_ready = true;
    ESP_LOGI(TAG, "QMI8658 IMU ready in standby (addr=0x%02X, WoM INT1=GPIO%d %s)",
             QMI8658_ADDRESS_HIGH, BUDDY_IMU_INT1_GPIO, s_gpio_ok ? "ok" : "unavailable");
    return ESP_OK;
}

bool buddy_imu_is_ready(void)
{
    return s_ready;
}

static void arm_int1_irq_locked(void)
{
    if (!s_gpio_ok) return;
    gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
    if (s_sleep_wake_armed) {
        int lvl = gpio_get_level(BUDDY_IMU_INT1_GPIO);
        gpio_wakeup_enable(BUDDY_IMU_INT1_GPIO, lvl ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
    } else {
        gpio_wakeup_disable(BUDDY_IMU_INT1_GPIO);
        gpio_sleep_sel_dis(BUDDY_IMU_INT1_GPIO);
        gpio_set_intr_type(BUDDY_IMU_INT1_GPIO, GPIO_INTR_ANYEDGE);
    }
    gpio_intr_enable(BUDDY_IMU_INT1_GPIO);
}

static esp_err_t apply_mode(buddy_imu_mode_t mode)
{
    esp_err_t err = qmi8658_enable_sensors(&s_imu_dev, QMI8658_DISABLE_ALL);
    if (err != ESP_OK) return err;

    if (s_mode == BUDDY_IMU_MODE_WOM) {
        gpio_irq_enable(false);
        if (s_gpio_ok) {
            gpio_wakeup_disable(BUDDY_IMU_INT1_GPIO);
            gpio_sleep_sel_dis(BUDDY_IMU_INT1_GPIO);
            gpio_set_intr_type(BUDDY_IMU_INT1_GPIO, GPIO_INTR_ANYEDGE);
        }
        set_int1(false);
        wom_write(0, 0);
    }

    switch (mode) {
    case BUDDY_IMU_MODE_OFF:
        break;
    case BUDDY_IMU_MODE_MOTION:
        // Low-power ODRs are accel-only; the gyro stays off
        err = wr(QMI8658_CTRL5, IMU_CTRL5_GESTURE);
        if (err == ESP_OK) err = qmi8658_set_accel_range(&s_imu_dev, QMI8658_ACCEL_RANGE_4G);
        if (err == ESP_OK) err = qmi8658_set_accel_odr(&s_imu_dev, QMI8658_ACCEL_ODR_LOWPOWER_21HZ);
        if (err == ESP_OK) err = qmi8658_enable_sensors(&s_imu_dev, QMI8658_ENABLE_ACCEL);
        break;
    case BUDDY_IMU_MODE_WOM: {
        if (!s_gpio_ok) return ESP_ERR_NOT_SUPPORTED;
        err = wr(QMI8658_CTRL5, IMU_CTRL5_GESTURE);
        if (err == ESP_OK) err = qmi8658_set_accel_range(&s_imu_dev, QMI8658_ACCEL_RANGE_4G);
        if (err == ESP_OK) err = qmi8658_set_accel_odr(&s_imu_dev, QMI8658_ACCEL_ODR_LOWPOWER_21HZ);
        if (err == ESP_OK) err = wom_write(IMU_WOM_THRESHOLD_MG, IMU_WOM_BLANKING);
        if (err == ESP_OK) err = set_int1(true);
        if (err == ESP_OK) err = qmi8658_enable_sensors(&s_imu_dev, QMI8658_ENABLE_ACCEL);
        uint8_t st1;
        rd(QMI8658_STATUS1, &st1);  // clear a stale WoM flag
        if (err == ESP_OK) arm_int1_irq_locked();
        break;
    }
    case BUDDY_IMU_MODE_FULL:
        err = wr(QMI8658_CTRL5, IMU_CTRL5_DIAG);
        if (err == ESP_OK) err = qmi8658_set_accel_range(&s_imu_dev, QMI8658_ACCEL_RANGE_8G);
        if (err == ESP_OK) err = qmi8658_set_accel_odr(&s_imu_dev, QMI8658_ACCEL_ODR_250HZ);
        if (err == ESP_OK) err = qmi8658_set_gyro_range(&s_imu_dev, QMI8658_GYRO_RANGE_512DPS);
        if (err == ESP_OK) err = qmi8658_set_gyro_odr(&s_imu_dev, QMI8658_GYRO_ODR_250HZ);
        if (err == ESP_OK) err = qmi8658_enable_sensors(&s_imu_dev, QMI8658_ENABLE_ACCEL | QMI8658_ENABLE_GYRO);
        break;
    }
    return err;
}

esp_err_t buddy_imu_set_mode(buddy_imu_mode_t mode)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (mode != s_mode) {
        err = apply_mode(mode);
        if (err == ESP_OK) {
            s_mode = mode;
        } else {
            ESP_LOGW(TAG, "set mode %d failed: %s", (int)mode, esp_err_to_name(err));
            qmi8658_enable_sensors(&s_imu_dev, QMI8658_DISABLE_ALL);
            s_mode = BUDDY_IMU_MODE_OFF;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

buddy_imu_mode_t buddy_imu_get_mode(void)
{
    return s_mode;
}

esp_err_t buddy_imu_read(buddy_imu_data_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    qmi8658_data_t raw;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = qmi8658_read_sensor_data(&s_imu_dev, &raw);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    out->valid = true;
    out->accel_x = raw.accelX;
    out->accel_y = raw.accelY;
    out->accel_z = raw.accelZ;
    out->gyro_x = raw.gyroX;
    out->gyro_y = raw.gyroY;
    out->gyro_z = raw.gyroZ;
    out->temp_c = raw.temperature;

    const float rad2deg = 57.2957795f;
    out->roll_deg = atan2f(raw.accelY, raw.accelZ) * rad2deg;
    out->pitch_deg = atan2f(-raw.accelX, sqrtf(raw.accelY * raw.accelY + raw.accelZ * raw.accelZ)) * rad2deg;
    return ESP_OK;
}

esp_err_t buddy_imu_read_accel_g(float *x, float *y, float *z)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    uint8_t b[6];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = qmi8658_read_register(&s_imu_dev, QMI8658_AX_L, b, sizeof(b));
    float div = (float)(s_imu_dev.accel_lsb_div ? s_imu_dev.accel_lsb_div : 8192);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) return err;
    s_last_g[0] = (float)(int16_t)((b[1] << 8) | b[0]) / div;
    s_last_g[1] = (float)(int16_t)((b[3] << 8) | b[2]) / div;
    s_last_g[2] = (float)(int16_t)((b[5] << 8) | b[4]) / div;
    float dev = fabsf(sqrtf(s_last_g[0] * s_last_g[0] + s_last_g[1] * s_last_g[1] +
                            s_last_g[2] * s_last_g[2]) - 1.0f);
    if (dev > s_peak_dev_g) s_peak_dev_g = dev;
    if (x) *x = s_last_g[0];
    if (y) *y = s_last_g[1];
    if (z) *z = s_last_g[2];
    return ESP_OK;
}

void buddy_imu_set_wake_cb(buddy_imu_wake_isr_cb_t cb)
{
    s_wake_cb = cb;
}

esp_err_t buddy_imu_wom_ack(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    uint8_t st1 = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = rd(QMI8658_STATUS1, &st1);
    xSemaphoreGive(s_lock);
    return err;
}

void buddy_imu_set_light_sleep_wakeup(bool enable)
{
    if (!s_ready || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_sleep_wake_armed = enable;
    if (s_gpio_ok) {
        if (s_mode == BUDDY_IMU_MODE_WOM) {
            arm_int1_irq_locked();
        } else if (!enable) {
            gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
            gpio_wakeup_disable(BUDDY_IMU_INT1_GPIO);
            gpio_sleep_sel_dis(BUDDY_IMU_INT1_GPIO);
            gpio_set_intr_type(BUDDY_IMU_INT1_GPIO, GPIO_INTR_ANYEDGE);
        }
    }
    xSemaphoreGive(s_lock);
}

int buddy_imu_get_int1_level(void)
{
    return s_gpio_ok ? gpio_get_level(BUDDY_IMU_INT1_GPIO) : -1;
}

void buddy_imu_get_stats(buddy_imu_stats_t *out)
{
    if (!out) return;
    out->mode = s_mode;
    out->ax_g = s_last_g[0];
    out->ay_g = s_last_g[1];
    out->az_g = s_last_g[2];
    out->wom_irqs = s_wom_irqs;
    out->peak_dev_g = s_peak_dev_g;
    s_peak_dev_g = 0.0f;
}
