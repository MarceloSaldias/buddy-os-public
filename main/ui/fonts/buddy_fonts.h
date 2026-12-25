#pragma once

#include "lvgl.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_BUDDY_PLUGIN_MESSAGES

LV_FONT_DECLARE(buddy_font_es_18);
LV_FONT_DECLARE(buddy_font_es_22);
LV_FONT_DECLARE(buddy_font_es_24);
LV_FONT_DECLARE(buddy_font_es_28);

#define UI_FONT_ES_SMALL   (&buddy_font_es_18)
#define UI_FONT_ES_BODY    (&buddy_font_es_22)
#define UI_FONT_ES_TITLE   (&buddy_font_es_24)
#define UI_FONT_ES_HEADING (&buddy_font_es_28)

#else

#define UI_FONT_ES_SMALL   (&lv_font_montserrat_18)
#define UI_FONT_ES_BODY    (&lv_font_montserrat_22)
#define UI_FONT_ES_TITLE   (&lv_font_montserrat_24)
#define UI_FONT_ES_HEADING (&lv_font_montserrat_28)

#endif

#ifdef __cplusplus
}
#endif
