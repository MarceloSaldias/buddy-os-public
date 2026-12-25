#include "buddy_board.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_co5300.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "esp_sleep.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"
#include "core/lv_global.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "bsp/touch.h"

static const char *TAG = "buddy_board";

// Write-only half-duplex QSPI clock on ESP32-S3 (80 MHz max over GPIO matrix)
#define BUDDY_LCD_QSPI_PCLK_HZ (80 * 1000 * 1000)

// Exact Waveshare ESP32-S3-Touch-AMOLED-2.16 CO5300 panel initialization sequence
static const co5300_lcd_init_cmd_t s_co5300_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 600}, // Sleep out
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0x00}, 1, 0}, // Emitters off until clean frame is in GRAM
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x36, (uint8_t[]){0xA0}, 1, 0},
    {0x29, (uint8_t[]){0x00}, 0, 600},
};

static buddy_board_caps_t s_caps = {
    .display_ok = false,
    .power_ok = false,
    .imu_ok = false,
    .audio_ok = false,
    .brightness_pct = 80,
};

static SemaphoreHandle_t s_board_lock = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_panel_io = NULL;
static volatile bool s_display_sleeping = false;
// True while buddy_board_set_display_sleep(false) is bringing the panel back: the touch IRQ
// is edge-triggered again, so touch_irq_cb must not mask it (see the wake path).
static volatile bool s_display_waking = false;
static volatile buddy_touch_wake_isr_cb_t s_touch_wake_cb = NULL;
#ifdef CONFIG_PM_ENABLE
static SemaphoreHandle_t s_cpu_boost_mutex = NULL;
static esp_pm_lock_handle_t s_cpu_boost_lock = NULL;
static bool s_cpu_boost_held = false;
static esp_pm_lock_handle_t s_no_ls_lock = NULL;
static bool s_no_ls_held = false;
#endif
static bool s_ls_allowed = false;

static esp_err_t write_panel_brightness_raw(uint8_t raw)
{
    if (!s_panel_io) return ESP_ERR_INVALID_STATE;
    uint32_t lcd_cmd = ((uint32_t)0x02 << 24) | ((uint32_t)0x51 << 8);
    return esp_lcd_panel_io_tx_param(s_panel_io, lcd_cmd, &raw, 1);
}

// LVGL's Kconfig caps LV_DRAW_THREAD_PRIO at enum 4 (FreeRTOS prio 4).
// Raise the software draw worker threads to match esp_lv_adapter (prio 6) so
// Wi-Fi / Tailscale / telemetry workers don't preempt frame rendering mid-flush.
static void boost_lvgl_draw_threads(UBaseType_t target_prio)
{
#if LV_USE_OS == LV_OS_FREERTOS && LV_USE_DRAW_SW
    lv_global_t *g = LV_GLOBAL_DEFAULT();
    if (!g) return;
    int boosted = 0;
    for (lv_draw_unit_t *u = g->draw_info.unit_head; u != NULL; u = u->next) {
        if (u->name && strncmp(u->name, "SW", 2) == 0) {
            lv_draw_sw_unit_t *sw = (lv_draw_sw_unit_t *)u;
            for (uint32_t i = 0; i < LV_DRAW_SW_DRAW_UNIT_CNT; i++) {
                TaskHandle_t h = sw->thread_dscs[i].thread.xTaskHandle;
                if (h) {
                    vTaskPrioritySet(h, target_prio);
                    boosted++;
                }
            }
        }
    }
    ESP_LOGI(TAG, "Boosted %d LVGL swdraw thread(s) to FreeRTOS prio %u",
             boosted, (unsigned)target_prio);
#else
    (void)target_prio;
#endif
}

static void IRAM_ATTR touch_irq_cb(esp_lcd_touch_handle_t tp, void *user_ctx)
{
    (void)tp;
    (void)user_ctx;
    if (s_display_sleeping && !s_display_waking) {
        // Disable touch IRQ until display wakes so level-triggered light-sleep wakeup
        // cannot storm while the finger remains on the glass.
        gpio_intr_disable(BSP_LCD_TOUCH_INT);
        buddy_touch_wake_isr_cb_t cb = s_touch_wake_cb;
        if (cb) {
            cb();
        }
    }
}

static portMUX_TYPE s_sleep_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_auto_us, s_night_us;
static bool s_auto_tracked;

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
static esp_err_t IRAM_ATTR on_sleep_exit(int64_t elapsed_us, void *arg)
{
    (void)arg;
    if (elapsed_us > 0) {
        portENTER_CRITICAL(&s_sleep_stats_lock);
        s_auto_us += elapsed_us;
        portEXIT_CRITICAL(&s_sleep_stats_lock);
    }
    return ESP_OK;
}
#endif

bool buddy_board_sleep_times(int64_t *automatic_us, int64_t *night_us)
{
    portENTER_CRITICAL(&s_sleep_stats_lock);
    *automatic_us = s_auto_us;
    *night_us = s_night_us;
    portEXIT_CRITICAL(&s_sleep_stats_lock);
    return s_auto_tracked;
}

static void init_power_management(void)
{
#ifdef CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 40,
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
        .light_sleep_enable = true,
#else
        .light_sleep_enable = false,
#endif
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "buddy_active", &s_cpu_boost_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_lock_create(CPU_MAX) failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "buddy_no_ls", &s_no_ls_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_lock_create(NO_LS) failed: %s", esp_err_to_name(err));
    } else if (esp_pm_lock_acquire(s_no_ls_lock) == ESP_OK) {
        // Keep automatic light sleep blocked while display is on, on USB, or during audio/OTA.
        s_no_ls_held = true;
    }
    // Start in 240 MHz boost for fast boot & active UI; released when idle on battery.
    buddy_board_set_cpu_boost(true);
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t callbacks = {.exit_cb = on_sleep_exit};
    s_auto_tracked = esp_pm_light_sleep_register_cbs(&callbacks) == ESP_OK;
    if (!s_auto_tracked) ESP_LOGW(TAG, "Automatic sleep timing unavailable");
#endif
    ESP_LOGI(TAG, "Power management ready (DFS 240<->40 MHz + tickless auto light sleep)");
#endif
}

// CO5300 QSPI panel requires 2-pixel aligned dirty coordinates
static void co5300_rounder_event_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    area->x1 = (area->x1 >> 1) << 1;
    area->y1 = (area->y1 >> 1) << 1;
    area->x2 = ((area->x2 >> 1) << 1) + 1;
    area->y2 = ((area->y2 >> 1) << 1) + 1;
}

static esp_err_t init_display_and_touch(void)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.stack_in_psram = true; // Save 8 KB internal SRAM for Wi-Fi + MicroLink

    esp_err_t err = esp_lv_adapter_init(&adapter_cfg);
    if (err != ESP_OK) return err;
    boost_lvgl_draw_threads(6);

    // Double-buffered 24-line strips in internal DMA SRAM (45 KB total, 20 strips
    // per 480x480 frame, 23,040 B < 32 KB hardware SPI DMA max -> single transfer
    // per strip with zero PSRAM DMA alignment traps or bounce buffers).
    const size_t draw_buf_lines = 24;
    const size_t max_transfer_sz = BSP_LCD_H_RES * draw_buf_lines * BSP_LCD_BITS_PER_PIXEL / 8;
    const spi_bus_config_t buscfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BSP_LCD_PCLK,
        BSP_LCD_DATA0,
        BSP_LCD_DATA1,
        BSP_LCD_DATA2,
        BSP_LCD_DATA3,
        max_transfer_sz);
    err = spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    esp_lcd_panel_io_spi_config_t io_config = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_config.pclk_hz = BUDDY_LCD_QSPI_PCLK_HZ;
    io_config.trans_queue_depth = 3;

    esp_lcd_panel_io_handle_t io = NULL;
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &io);
    if (err != ESP_OK) return err;

    co5300_vendor_config_t vendor_config = {
        .init_cmds = s_co5300_init_cmds,
        .init_cmds_size = sizeof(s_co5300_init_cmds) / sizeof(s_co5300_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_config,
    };
    esp_lcd_panel_handle_t panel = NULL;
    err = esp_lcd_new_panel_co5300(io, &panel_config, &panel);
    if (err != ESP_OK) return err;

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    s_panel = panel;
    s_panel_io = io;
    ESP_LOGI(TAG, "CO5300 QSPI initialized at %d MHz (%u-line internal DMA strips)",
             BUDDY_LCD_QSPI_PCLK_HZ / 1000000, (unsigned)draw_buf_lines);

    esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = draw_buf_lines,
            .use_psram = false,
            .enable_ppa_accel = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };

    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp) return ESP_FAIL;
    lv_display_add_event_cb(disp, co5300_rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    bsp_display_cfg_t touch_bsp_cfg = {
        .lv_adapter_cfg = adapter_cfg,
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {
            .swap_xy = 1,
            .mirror_x = 0,
            .mirror_y = 1,
        },
    };
    esp_lcd_touch_handle_t tp = NULL;
    err = bsp_touch_new(&touch_bsp_cfg, &tp);
    if (err != ESP_OK) return err;

    esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    touch_cfg.callbacks.on_interrupt = touch_irq_cb;
    if (!esp_lv_adapter_register_touch(&touch_cfg)) return ESP_FAIL;

    return esp_lv_adapter_start();
}

esp_err_t buddy_board_init(void)
{
    s_board_lock = xSemaphoreCreateMutex();
    if (!s_board_lock) return ESP_ERR_NO_MEM;
#ifdef CONFIG_PM_ENABLE
    s_cpu_boost_mutex = xSemaphoreCreateMutex();
    if (!s_cpu_boost_mutex) return ESP_ERR_NO_MEM;
#endif

    init_power_management();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_LOGI(TAG, "Starting Waveshare ESP32-S3-Touch-AMOLED-2.16 display & touch...");
    if (init_display_and_touch() != ESP_OK) {
        ESP_LOGE(TAG, "Display/touch init failed");
        return ESP_FAIL;
    }
    // Leave panel emitters at 0x00 (from s_co5300_init_cmds) until the UI renders
    // and flushes its first clean frame, then enables s_caps.brightness_pct.
    s_caps.display_ok = true;

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (i2c_bus) {
        if (buddy_power_init(i2c_bus) == ESP_OK) {
            s_caps.power_ok = true;
        }
        if (buddy_imu_init(i2c_bus) == ESP_OK) {
            s_caps.imu_ok = true;
        }
    } else {
        ESP_LOGW(TAG, "Shared I2C bus handle unavailable");
    }

    if (buddy_audio_init() == ESP_OK) {
        s_caps.audio_ok = true;
    }

    // CONFIG_PM_SLP_DISABLE_GPIO disables pins automatically during light sleep;
    // keep CO5300 RST/CS/PCLK, touch RST/INT, and speaker PA_EN pinned to their active config.
    gpio_sleep_sel_dis(BSP_LCD_RST);
    gpio_sleep_sel_dis(BSP_LCD_CS);
    gpio_sleep_sel_dis(BSP_LCD_PCLK);
    gpio_sleep_sel_dis(BSP_LCD_TOUCH_RST);
    gpio_sleep_sel_dis(BSP_LCD_TOUCH_INT);
    gpio_sleep_sel_dis(BSP_POWER_AMP_IO);

    ESP_LOGI(TAG, "BuddyOS HAL ready: display=%d power=%d imu=%d audio=%d",
             s_caps.display_ok, s_caps.power_ok, s_caps.imu_ok, s_caps.audio_ok);
    return ESP_OK;
}

const buddy_board_caps_t *buddy_board_get_caps(void)
{
    return &s_caps;
}

esp_err_t buddy_board_set_panel_brightness_raw(uint8_t raw)
{
    if (!s_panel_io || s_display_sleeping) {
        return ESP_OK;
    }
    return write_panel_brightness_raw(raw);
}

esp_err_t buddy_board_set_brightness(int percent)
{
    if (percent < 5) percent = 5;
    if (percent > 100) percent = 100;
    s_caps.brightness_pct = percent;
    if (s_display_sleeping) {
        return ESP_OK; // applied automatically when CO5300 wakes
    }
    uint8_t raw = (uint8_t)(percent * 255 / 100);
    return write_panel_brightness_raw(raw);
}

void buddy_board_set_cpu_boost(bool high_perf)
{
#ifdef CONFIG_PM_ENABLE
    if (!s_cpu_boost_lock || !s_cpu_boost_mutex) return;
    xSemaphoreTake(s_cpu_boost_mutex, portMAX_DELAY);
    if (high_perf && !s_cpu_boost_held) {
        if (esp_pm_lock_acquire(s_cpu_boost_lock) == ESP_OK) {
            s_cpu_boost_held = true;
        }
    } else if (!high_perf && s_cpu_boost_held) {
        if (esp_pm_lock_release(s_cpu_boost_lock) == ESP_OK) {
            s_cpu_boost_held = false;
        }
    }
    xSemaphoreGive(s_cpu_boost_mutex);
#else
    (void)high_perf;
#endif
}

// Runs esp_light_sleep_start() on a guaranteed internal-SRAM stack because IDF suspends
// external cache and puts Octal PSRAM into half-sleep during light sleep.
typedef struct {
    SemaphoreHandle_t done;
    StaticSemaphore_t done_buf;
    esp_err_t err;
    esp_sleep_wakeup_cause_t cause;
} night_sleep_exec_t;

static night_sleep_exec_t s_night_exec;

static void night_sleep_internal_task(void *arg)
{
    night_sleep_exec_t *ctx = (night_sleep_exec_t *)arg;
    int64_t start_us = esp_timer_get_time();
    ctx->err = esp_light_sleep_start();
    if (ctx->err == ESP_OK) {
        int64_t elapsed_us = esp_timer_get_time() - start_us;
        portENTER_CRITICAL(&s_sleep_stats_lock);
        s_night_us += elapsed_us;
        portEXIT_CRITICAL(&s_sleep_stats_lock);
    }
    ctx->cause = (ctx->err == ESP_OK) ? esp_sleep_get_wakeup_cause() : ESP_SLEEP_WAKEUP_UNDEFINED;
    xSemaphoreGive(ctx->done);
    // Never vTaskDelete(NULL) here: a task created WithCaps that deletes itself leaks its
    // TCB + 3 KB internal stack (IDF only frees them in vTaskDeleteWithCaps). Park and let
    // the caller free it; one leak per 240 s chunk drained internal SRAM within ~30 min.
    vTaskSuspend(NULL);
}

static bool set_light_sleep_locked(bool allow)
{
    bool want = allow && s_display_sleeping;
    if (want == s_ls_allowed) return true;

    if (want) {
        // If finger is already touching the glass, report back so caller wakes in task context
        // instead of invoking an ISR callback here.
        if (gpio_get_level(BSP_LCD_TOUCH_INT) == 0) {
            return false;
        }
        gpio_intr_disable(BSP_LCD_TOUCH_INT);
        gpio_wakeup_enable(BSP_LCD_TOUCH_INT, GPIO_INTR_LOW_LEVEL);
        gpio_intr_enable(BSP_LCD_TOUCH_INT);
        buddy_imu_set_light_sleep_wakeup(true);
        esp_sleep_enable_gpio_wakeup();
#ifdef CONFIG_PM_ENABLE
        if (s_no_ls_lock && s_no_ls_held) {
            if (esp_pm_lock_release(s_no_ls_lock) == ESP_OK) {
                s_no_ls_held = false;
            }
        }
#endif
        s_ls_allowed = true;
        ESP_LOGI(TAG, "Automatic light sleep enabled (panel off, battery)");
    } else {
#ifdef CONFIG_PM_ENABLE
        if (s_no_ls_lock && !s_no_ls_held) {
            if (esp_pm_lock_acquire(s_no_ls_lock) == ESP_OK) {
                s_no_ls_held = true;
            }
        }
#endif
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        buddy_imu_set_light_sleep_wakeup(false);
        gpio_intr_disable(BSP_LCD_TOUCH_INT);
        gpio_wakeup_disable(BSP_LCD_TOUCH_INT);
        gpio_sleep_sel_dis(BSP_LCD_TOUCH_INT);
        gpio_set_intr_type(BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE);
        gpio_intr_enable(BSP_LCD_TOUCH_INT);
        s_ls_allowed = false;
    }
    return true;
}

bool buddy_board_set_light_sleep_allowed(bool allow)
{
    if (!s_board_lock) return true;
    xSemaphoreTake(s_board_lock, portMAX_DELAY);
    bool ok = set_light_sleep_locked(allow);
    xSemaphoreGive(s_board_lock);
    return ok;
}

buddy_night_wake_t buddy_board_night_light_sleep(uint32_t sleep_s)
{
    if (!s_board_lock || sleep_s == 0) return BUDDY_NIGHT_WAKE_OTHER;

    xSemaphoreTake(s_board_lock, portMAX_DELAY);
    // Hold NO_LIGHT_SLEEP while we manage explicit light sleep and wake pins.
    set_light_sleep_locked(false);

    bool imu_armed = (buddy_imu_get_mode() == BUDDY_IMU_MODE_WOM && buddy_imu_get_int1_level() >= 0);
    int imu_lvl = imu_armed ? buddy_imu_get_int1_level() : 0;

    gpio_intr_disable(BSP_LCD_TOUCH_INT);
    if (imu_armed) {
        gpio_intr_disable(BUDDY_IMU_INT1_GPIO);
    }

    if (gpio_get_level(BSP_LCD_TOUCH_INT) == 0) {
        gpio_set_intr_type(BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE);
        gpio_intr_enable(BSP_LCD_TOUCH_INT);
        if (imu_armed) {
            gpio_set_intr_type(BUDDY_IMU_INT1_GPIO, GPIO_INTR_ANYEDGE);
            gpio_intr_enable(BUDDY_IMU_INT1_GPIO);
        }
        xSemaphoreGive(s_board_lock);
        return BUDDY_NIGHT_WAKE_TOUCH;
    }

    // Never disable ESP_SLEEP_WAKEUP_ALL: that clears RTC_WIFI_TRIG_EN set once by esp_wifi_init().
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    gpio_wakeup_enable(BSP_LCD_TOUCH_INT, GPIO_INTR_LOW_LEVEL);
    if (imu_armed) {
        gpio_wakeup_enable(BUDDY_IMU_INT1_GPIO, imu_lvl ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
    }
    esp_sleep_enable_gpio_wakeup();
    esp_sleep_enable_timer_wakeup((uint64_t)sleep_s * 1000000ULL);
    fflush(stdout);

    // Execute esp_light_sleep_start() on an internal-SRAM stack (never a PSRAM task stack).
    if (!s_night_exec.done) {
        s_night_exec.done = xSemaphoreCreateBinaryStatic(&s_night_exec.done_buf);
    }
    xSemaphoreTake(s_night_exec.done, 0);
    s_night_exec.err = ESP_ERR_NO_MEM;
    s_night_exec.cause = ESP_SLEEP_WAKEUP_UNDEFINED;
    TaskHandle_t ls_task = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(night_sleep_internal_task, "night_ls", 3072, &s_night_exec,
                                        4, &ls_task, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS) {
        xSemaphoreTake(s_night_exec.done, portMAX_DELAY);
        // night_ls (prio 4) suspends itself right after giving `done`; free its TCB + stack.
        while (eTaskGetState(ls_task) != eSuspended) {
            vTaskDelay(1);
        }
        vTaskDeleteWithCaps(ls_task);
    } else {
        ESP_LOGW(TAG, "night_ls task create failed (internal free=%u B)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    esp_err_t err = s_night_exec.err;
    esp_sleep_wakeup_cause_t cause = s_night_exec.cause;

    bool touch_low = (gpio_get_level(BSP_LCD_TOUCH_INT) == 0);
    bool imu_changed = (imu_armed && buddy_imu_get_int1_level() != imu_lvl);

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    gpio_wakeup_disable(BSP_LCD_TOUCH_INT);
    gpio_sleep_sel_dis(BSP_LCD_TOUCH_INT);
    gpio_set_intr_type(BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE);
    gpio_intr_enable(BSP_LCD_TOUCH_INT);

    if (imu_armed) {
        gpio_wakeup_disable(BUDDY_IMU_INT1_GPIO);
        gpio_sleep_sel_dis(BUDDY_IMU_INT1_GPIO);
        gpio_set_intr_type(BUDDY_IMU_INT1_GPIO, GPIO_INTR_ANYEDGE);
        gpio_intr_enable(BUDDY_IMU_INT1_GPIO);
    }
    xSemaphoreGive(s_board_lock);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_light_sleep_start failed: %s", esp_err_to_name(err));
        return BUDDY_NIGHT_WAKE_OTHER;
    }
    if (touch_low) return BUDDY_NIGHT_WAKE_TOUCH;
    if (imu_changed) return BUDDY_NIGHT_WAKE_IMU;
    if (cause == ESP_SLEEP_WAKEUP_TIMER) return BUDDY_NIGHT_WAKE_TIMER;
    if (cause == ESP_SLEEP_WAKEUP_GPIO) return BUDDY_NIGHT_WAKE_TOUCH;
    return BUDDY_NIGHT_WAKE_OTHER;
}

void buddy_board_set_touch_wake_cb(buddy_touch_wake_isr_cb_t cb)
{
    s_touch_wake_cb = cb;
}

bool buddy_board_is_display_sleeping(void)
{
    return s_display_sleeping;
}

static buddy_panel_stats_t s_panel_stats;
static portMUX_TYPE s_panel_stats_lock = portMUX_INITIALIZER_UNLOCKED;

buddy_panel_stats_t buddy_board_panel_stats(void)
{
    portENTER_CRITICAL(&s_panel_stats_lock);
    buddy_panel_stats_t stats = s_panel_stats;
    portEXIT_CRITICAL(&s_panel_stats_lock);
    return stats;
}

// Called only after the worker acknowledged pause and with the display lock.
// Keep the IRQ usable during CO5300 reset even if a finger is already down.
static esp_err_t wake_panel_locked(void)
{
    s_display_waking = true;
    set_light_sleep_locked(false);
    gpio_set_intr_type(BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE);
    gpio_intr_enable(BSP_LCD_TOUCH_INT);

    esp_err_t err = esp_lcd_panel_disp_sleep(s_panel, false);
    if (err == ESP_OK) err = write_panel_brightness_raw(0);
    if (err == ESP_OK) err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err == ESP_OK) {
        // Deep standby cleared GRAM. One owner must submit the entire first
        // frame AND 0x51. A delay alone cannot exclude a new LVGL flush.
        lv_obj_t *scr = lv_screen_active();
        if (scr) lv_obj_invalidate(scr);
        lv_refr_now(NULL);
        vTaskDelay(pdMS_TO_TICKS(20));
        err = write_panel_brightness_raw((uint8_t)(s_caps.brightness_pct * 255 / 100));
    }
    if (err == ESP_OK) err = esp_lv_adapter_resume();
    if (err == ESP_OK) s_display_sleeping = false;
    s_display_waking = false;
    gpio_intr_enable(BSP_LCD_TOUCH_INT);
    return err;
}

static esp_err_t transition_panel(bool sleep)
{
    // Pause first. The worker itself may be waiting for the display mutex.
    if (sleep) {
        esp_err_t err = esp_lv_adapter_pause(1000);
        if (err != ESP_OK) return err;
    }
    if (!buddy_display_lock(1000)) {
        if (sleep) esp_lv_adapter_resume();
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err;
    if (sleep) {
        vTaskDelay(pdMS_TO_TICKS(25));
        err = esp_lcd_panel_disp_on_off(s_panel, false);
        if (err == ESP_OK) err = esp_lcd_panel_disp_sleep(s_panel, true);
        if (err == ESP_OK) {
            s_display_sleeping = true;
        } else {
            // SLPIN may have succeeded before deep standby failed.
            esp_lcd_panel_disp_sleep(s_panel, false);
            esp_lcd_panel_disp_on_off(s_panel, true);
            esp_lv_adapter_resume();
        }
    } else {
        err = wake_panel_locked();
    }
    buddy_display_unlock();
    return err;
}

esp_err_t buddy_board_set_display_sleep(bool sleep)
{
    if (!s_board_lock || !s_panel) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_board_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (sleep != s_display_sleeping) {
        err = transition_panel(sleep);
        portENTER_CRITICAL(&s_panel_stats_lock);
        if (err != ESP_OK) s_panel_stats.errors++;
        else if (sleep) s_panel_stats.sleeps++;
        else s_panel_stats.wakes++;
        portEXIT_CRITICAL(&s_panel_stats_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Panel %s failed: %s", sleep ? "sleep" : "wake", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "AMOLED panel %s", sleep ? "asleep" : "awake");
        }
    }
    xSemaphoreGive(s_board_lock);
    return err;
}

bool buddy_display_lock(int32_t timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

void buddy_display_unlock(void)
{
    esp_lv_adapter_unlock();
}
