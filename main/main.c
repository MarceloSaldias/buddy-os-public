#include "esp_log.h"
#include "sdkconfig.h"
#include "buddy_board.h"
#include "buddy_wifi.h"
#include "buddy_tailscale.h"
#include "buddy_ota.h"
#include "buddy_osvaldo.h"
#include "buddy_msg_service.h"
#include "buddy_batlog.h"
#include "buddy_ui.h"

static const char *TAG = "buddy_main";

void app_main(void)
{
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  BuddyOS [%s] (ESP32-S3-AMOLED-2.16)", CONFIG_BUDDY_DEVICE_NAME);
    ESP_LOGI(TAG, "  Plugins: TS=%d T3=%d MSG=%d",
#ifdef CONFIG_BUDDY_PLUGIN_TAILSCALE
             1,
#else
             0,
#endif
#ifdef CONFIG_BUDDY_PLUGIN_T3
             1,
#else
             0,
#endif
             0,
#ifdef CONFIG_BUDDY_PLUGIN_MESSAGES
             1
#else
             0
#endif
    );
    ESP_LOGI(TAG, "========================================");

    ESP_ERROR_CHECK(buddy_board_init());
    if (buddy_wifi_init() != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi init failed; continuing without networking");
    }
    buddy_tailscale_init();
    buddy_ota_init();
    buddy_osvaldo_init();
    buddy_msg_service_init();
    buddy_batlog_init();
    ESP_ERROR_CHECK(buddy_ui_start());

    // Confirm OTA image once display, HAL, networking, and UI are running cleanly
    buddy_ota_confirm_boot();
}
