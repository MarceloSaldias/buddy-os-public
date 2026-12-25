#include "buddy_power.h"

#include <string.h>
#include "esp_log.h"

static const char *TAG = "buddy_power";

#define AXP2101_I2C_ADDR          0x34
#define AXP2101_REG_STATUS1       0x00
#define AXP2101_REG_STATUS2       0x01
#define AXP2101_REG_IC_TYPE       0x03
#define AXP2101_REG_IIN_LIM       0x16
#define AXP2101_REG_CHG_GAUGE     0x18
#define AXP2101_REG_ADC_CTRL      0x30
#define AXP2101_REG_VBAT_H        0x34
#define AXP2101_REG_VBAT_L        0x35
#define AXP2101_REG_VBUS_H        0x38
#define AXP2101_REG_VBUS_L        0x39
#define AXP2101_REG_VSYS_H        0x3A
#define AXP2101_REG_VSYS_L        0x3B
#define AXP2101_REG_ICC_CHG_SET   0x62
#define AXP2101_REG_CV_CHG_VOL    0x64
#define AXP2101_REG_BAT_PERCENT   0xA4

// AXP2101 VBUS input current limit (REG 0x16 bits[2:0]): 3 = 1000 mA
#define AXP2101_IIN_LIM_1000MA    0x03
// AXP2101 constant-current charge (REG 0x62 bits[4:0]): 11 = 500 mA (~0.5C for 1000 mAh LiPo)
#define AXP2101_ICC_500MA         0x0B

#define AXP2101_I2C_TIMEOUT_MS    50

static i2c_master_dev_handle_t s_pmu_dev = NULL;
static bool s_ready = false;
static uint8_t s_chip_id = 0;

static esp_err_t pmu_read_reg(uint8_t reg, uint8_t *val)
{
    if (!s_pmu_dev || !val) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_pmu_dev, &reg, 1, val, 1, AXP2101_I2C_TIMEOUT_MS);
}

static esp_err_t pmu_write_reg(uint8_t reg, uint8_t val)
{
    if (!s_pmu_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_pmu_dev, buf, sizeof(buf), AXP2101_I2C_TIMEOUT_MS);
}

static esp_err_t pmu_read_h5l8(uint8_t reg_h, uint8_t reg_l, uint16_t *out)
{
    uint8_t hi = 0, lo = 0;
    esp_err_t err = pmu_read_reg(reg_h, &hi);
    if (err != ESP_OK) return err;
    err = pmu_read_reg(reg_l, &lo);
    if (err != ESP_OK) return err;
    *out = (uint16_t)(((hi & 0x1F) << 8) | lo);
    return ESP_OK;
}

static esp_err_t pmu_read_h6l8(uint8_t reg_h, uint8_t reg_l, uint16_t *out)
{
    uint8_t hi = 0, lo = 0;
    esp_err_t err = pmu_read_reg(reg_h, &hi);
    if (err != ESP_OK) return err;
    err = pmu_read_reg(reg_l, &lo);
    if (err != ESP_OK) return err;
    *out = (uint16_t)(((hi & 0x3F) << 8) | lo);
    return ESP_OK;
}

esp_err_t buddy_power_init(i2c_master_bus_handle_t i2c_bus)
{
    if (!i2c_bus) {
        return ESP_ERR_INVALID_ARG;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_I2C_ADDR,
        .scl_speed_hz = 400000,
    };

    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_pmu_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to attach AXP2101 on I2C: %s", esp_err_to_name(err));
        return err;
    }

    err = pmu_read_reg(AXP2101_REG_IC_TYPE, &s_chip_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not responding at 0x%02X: %s", AXP2101_I2C_ADDR, esp_err_to_name(err));
        return err;
    }

    // Configure ADC channels:
    //   bit 0: VBAT measure ON
    //   bit 1: TS pin measure OFF (required on boards without battery thermistor)
    //   bit 2: VBUS measure ON
    //   bit 3: VSYS measure ON
    uint8_t adc_ctrl = 0;
    if (pmu_read_reg(AXP2101_REG_ADC_CTRL, &adc_ctrl) == ESP_OK) {
        adc_ctrl |= (1U << 0) | (1U << 2) | (1U << 3);
        adc_ctrl &= ~(1U << 1);
        pmu_write_reg(AXP2101_REG_ADC_CTRL, adc_ctrl);
    }

    // Ensure fuel gauge & battery charger remain enabled
    uint8_t chg_gauge = 0;
    if (pmu_read_reg(AXP2101_REG_CHG_GAUGE, &chg_gauge) == ESP_OK) {
        chg_gauge |= (1U << 1) | (1U << 3); // cell battery charge + fuel gauge
        pmu_write_reg(AXP2101_REG_CHG_GAUGE, chg_gauge);
    }

    // Configure VBUS input limit (1000 mA) and CC charge current (500 mA, ~0.5C for 1000 mAh cell)
    uint8_t prev_iin = 0, prev_icc = 0, cv_reg = 0;
    if (pmu_read_reg(AXP2101_REG_IIN_LIM, &prev_iin) == ESP_OK) {
        uint8_t next_iin = (uint8_t)((prev_iin & 0xF8U) | AXP2101_IIN_LIM_1000MA);
        pmu_write_reg(AXP2101_REG_IIN_LIM, next_iin);
    }
    if (pmu_read_reg(AXP2101_REG_ICC_CHG_SET, &prev_icc) == ESP_OK) {
        uint8_t next_icc = (uint8_t)((prev_icc & 0xE0U) | AXP2101_ICC_500MA);
        pmu_write_reg(AXP2101_REG_ICC_CHG_SET, next_icc);
    }
    (void)pmu_read_reg(AXP2101_REG_CV_CHG_VOL, &cv_reg);

    s_ready = true;
    ESP_LOGI(TAG, "AXP2101 initialized (chip_id=0x%02X, iin 0x%02X->1000mA, icc 0x%02X->500mA, cv=0x%02X)",
             s_chip_id, (unsigned)(prev_iin & 0x07U), (unsigned)(prev_icc & 0x1FU), (unsigned)(cv_reg & 0x07U));
    return ESP_OK;
}

bool buddy_power_is_ready(void)
{
    return s_ready;
}

esp_err_t buddy_power_read(buddy_power_status_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->battery_percent = -1;

    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t status1 = 0, status2 = 0;
    esp_err_t err = pmu_read_reg(AXP2101_REG_STATUS1, &status1);
    if (err != ESP_OK) return err;
    err = pmu_read_reg(AXP2101_REG_STATUS2, &status2);
    if (err != ESP_OK) return err;

    bool vbus_good = (status1 & (1U << 5)) != 0;
    out->present = true;
    out->chip_id = s_chip_id;
    out->battery_connected = (status1 & (1U << 3)) != 0;
    out->vbus_in = vbus_good && ((status2 & (1U << 3)) == 0);
    out->charging = ((status2 >> 5) & 0x03) == 0x01;

    pmu_read_h6l8(AXP2101_REG_VSYS_H, AXP2101_REG_VSYS_L, &out->vsys_mv);

    if (out->vbus_in) {
        pmu_read_h6l8(AXP2101_REG_VBUS_H, AXP2101_REG_VBUS_L, &out->vbus_mv);
    }

    if (out->battery_connected) {
        pmu_read_h5l8(AXP2101_REG_VBAT_H, AXP2101_REG_VBAT_L, &out->vbat_mv);
        uint8_t pct = 0;
        if (pmu_read_reg(AXP2101_REG_BAT_PERCENT, &pct) == ESP_OK) {
            out->battery_percent = (pct > 100) ? 100 : (int)pct;
        }
    }

    return ESP_OK;
}
