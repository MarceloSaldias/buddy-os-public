#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct buddy_mjpeg_player buddy_mjpeg_player_t;

// Creates a lightweight player struct (allocated in PSRAM). Does not allocate framebuffers until load().
buddy_mjpeg_player_t *buddy_mjpeg_create(void);

// Releases buffers and frees the player struct.
void buddy_mjpeg_destroy(buddy_mjpeg_player_t *p);

// Opens a .bmj held in PSRAM: validates the header, allocates a 16-byte-aligned RGB565_LE
// framebuffer in PSRAM and decodes frame 0. Always takes ownership of `buf`.
esp_err_t buddy_mjpeg_load(buddy_mjpeg_player_t *p, uint8_t *buf, size_t len);

// Frees file buffer + RGB565 framebuffer + JPEG decoder handle.
void buddy_mjpeg_unload(buddy_mjpeg_player_t *p);

// Decodes the next frame into the RGB565 framebuffer (loops automatically when animated).
// Returns true if a new frame was decoded.
bool buddy_mjpeg_step(buddy_mjpeg_player_t *p);

// Decodes frame `idx` unless it is already the current one. Returns true if the image changed.
bool buddy_mjpeg_show(buddy_mjpeg_player_t *p, uint16_t idx);

// Sound that travels with the clip (16 kHz mono IMA ADPCM inside the loaded file), or NULL.
const uint8_t *buddy_mjpeg_sound(const buddy_mjpeg_player_t *p, uint32_t *samples);
uint16_t buddy_mjpeg_fps_x10(const buddy_mjpeg_player_t *p);
uint16_t buddy_mjpeg_frame_count(const buddy_mjpeg_player_t *p);

// Returns pointer to LVGL image descriptor backed by the PSRAM RGB565 framebuffer (NULL if unloaded).
const lv_image_dsc_t *buddy_mjpeg_get_img_dsc(const buddy_mjpeg_player_t *p);

bool buddy_mjpeg_is_loaded(const buddy_mjpeg_player_t *p);
bool buddy_mjpeg_is_animated(const buddy_mjpeg_player_t *p);
uint16_t buddy_mjpeg_frame_period_ms(const buddy_mjpeg_player_t *p);
uint16_t buddy_mjpeg_width(const buddy_mjpeg_player_t *p);
uint16_t buddy_mjpeg_height(const buddy_mjpeg_player_t *p);

#ifdef __cplusplus
}
#endif
