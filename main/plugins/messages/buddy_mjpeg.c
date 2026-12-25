#include "buddy_mjpeg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_jpeg_dec.h"

static const char *TAG = "buddy_mjpeg";

#define BMJ_MAGIC_BYTES      "BMJ1"
#define BMJ_MAX_FILE_BYTES   (768 * 1024)
#define BMJ_MAX_FRAMES       64
#define BMJ_MAX_DIM          320
#define BMJ_FLAG_LOOP        (1U << 0)
#define BMJ_FLAG_SOUND       (1U << 1)   // after the last frame: "AUD1", u32 samples, IMA ADPCM

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t width;
    uint16_t height;
    uint16_t fps_x10;
    uint16_t frame_count;
    uint16_t flags;
    uint16_t reserved;
} bmj_header_t;

typedef struct __attribute__((packed)) {
    uint32_t offset;
    uint32_t size;
} bmj_entry_t;

struct buddy_mjpeg_player {
    uint8_t       *bmj_buf;
    size_t         bmj_len;
    uint8_t       *rgb_buf;      // 16-byte aligned PSRAM buffer for esp_new_jpeg
    size_t         rgb_size;
    jpeg_dec_handle_t dec;
    uint16_t       width;
    uint16_t       height;
    uint16_t       fps_x10;
    uint16_t       frame_count;
    uint16_t       cur_frame;
    bool           loop;
    bool           loaded;
    const uint8_t *snd;          // inside bmj_buf
    uint32_t       snd_samples;
    lv_image_dsc_t img_dsc;
};

static esp_err_t decode_frame(buddy_mjpeg_player_t *p, uint16_t idx)
{
    if (!p || !p->bmj_buf || !p->rgb_buf || !p->dec || idx >= p->frame_count) {
        return ESP_ERR_INVALID_STATE;
    }

    const bmj_entry_t *entries = (const bmj_entry_t *)(p->bmj_buf + sizeof(bmj_header_t));
    uint32_t off = entries[idx].offset;
    uint32_t sz = entries[idx].size;
    if (sz == 0 || (size_t)off + (size_t)sz > p->bmj_len) {
        return ESP_ERR_INVALID_SIZE;
    }

    jpeg_dec_io_t io = {
        .inbuf = p->bmj_buf + off,
        .inbuf_len = (int)sz,
        .inbuf_remain = (int)sz,
        .outbuf = p->rgb_buf,
        .out_size = (int)p->rgb_size,
    };
    jpeg_dec_header_info_t hdr = {0};

    jpeg_error_t ret = jpeg_dec_parse_header(p->dec, &io, &hdr);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "jpeg_dec_parse_header frame %u failed: %d", (unsigned)idx, (int)ret);
        return ESP_FAIL;
    }

    int out_needed = 0;
    ret = jpeg_dec_get_outbuf_len(p->dec, &out_needed);
    if (ret != JPEG_ERR_OK || out_needed <= 0 || (size_t)out_needed > p->rgb_size) {
        ESP_LOGW(TAG, "jpeg_dec_get_outbuf_len mismatch: need=%d cap=%u", out_needed, (unsigned)p->rgb_size);
        return ESP_ERR_NO_MEM;
    }

    io.outbuf = p->rgb_buf;
    io.out_size = out_needed;
    ret = jpeg_dec_process(p->dec, &io);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "jpeg_dec_process frame %u failed: %d", (unsigned)idx, (int)ret);
        return ESP_FAIL;
    }
    return ESP_OK;
}

buddy_mjpeg_player_t *buddy_mjpeg_create(void)
{
    return heap_caps_calloc(1, sizeof(buddy_mjpeg_player_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void buddy_mjpeg_unload(buddy_mjpeg_player_t *p)
{
    if (!p) return;
    if (p->dec) {
        jpeg_dec_close(p->dec);
        p->dec = NULL;
    }
    if (p->rgb_buf) {
        heap_caps_free(p->rgb_buf);
        p->rgb_buf = NULL;
    }
    if (p->bmj_buf) {
        heap_caps_free(p->bmj_buf);
        p->bmj_buf = NULL;
    }
    p->bmj_len = 0;
    p->rgb_size = 0;
    p->width = 0;
    p->height = 0;
    p->fps_x10 = 0;
    p->frame_count = 0;
    p->cur_frame = 0;
    p->loop = false;
    p->loaded = false;
    p->snd = NULL;
    p->snd_samples = 0;
    memset(&p->img_dsc, 0, sizeof(p->img_dsc));
}

void buddy_mjpeg_destroy(buddy_mjpeg_player_t *p)
{
    if (!p) return;
    buddy_mjpeg_unload(p);
    heap_caps_free(p);
}

esp_err_t buddy_mjpeg_load(buddy_mjpeg_player_t *p, uint8_t *buf, size_t fsize)
{
    if (!p || !buf) {
        heap_caps_free(buf);
        return ESP_ERR_INVALID_ARG;
    }
    buddy_mjpeg_unload(p);
    if (fsize < sizeof(bmj_header_t) || fsize > BMJ_MAX_FILE_BYTES) {
        ESP_LOGW(TAG, "Invalid .bmj size: %u", (unsigned)fsize);
        heap_caps_free(buf);
        return ESP_ERR_INVALID_SIZE;
    }

    bmj_header_t hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (memcmp(hdr.magic, BMJ_MAGIC_BYTES, 4) != 0 ||
        hdr.frame_count == 0 || hdr.frame_count > BMJ_MAX_FRAMES ||
        hdr.width == 0 || hdr.height == 0 ||
        hdr.width > BMJ_MAX_DIM || hdr.height > BMJ_MAX_DIM ||
        (hdr.width & 7) != 0 || (hdr.height & 7) != 0) {
        ESP_LOGW(TAG, "Corrupt .bmj header (%ux%u frames=%u)", hdr.width, hdr.height, hdr.frame_count);
        heap_caps_free(buf);
        return ESP_ERR_INVALID_ARG;
    }

    size_t table_end = sizeof(bmj_header_t) + (size_t)hdr.frame_count * sizeof(bmj_entry_t);
    if (table_end >= (size_t)fsize) {
        heap_caps_free(buf);
        return ESP_ERR_INVALID_SIZE;
    }
    const bmj_entry_t *entries = (const bmj_entry_t *)(buf + sizeof(bmj_header_t));
    size_t frames_end = table_end;
    for (uint16_t i = 0; i < hdr.frame_count; i++) {
        if (entries[i].offset < table_end ||
            entries[i].size == 0 ||
            (size_t)entries[i].offset + (size_t)entries[i].size > (size_t)fsize) {
            ESP_LOGW(TAG, "Out-of-bounds frame entry %u", (unsigned)i);
            heap_caps_free(buf);
            return ESP_ERR_INVALID_SIZE;
        }
        const size_t end = (size_t)entries[i].offset + (size_t)entries[i].size;
        if (end > frames_end) frames_end = end;
    }

    size_t rgb_sz = (size_t)hdr.width * (size_t)hdr.height * 2;
    // esp_new_jpeg requires 16-byte aligned output buffer; round size up to 16 B too
    size_t alloc_sz = (rgb_sz + 15U) & ~15U;
    uint8_t *rgb = heap_caps_aligned_alloc(16, alloc_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rgb) {
        heap_caps_free(buf);
        ESP_LOGE(TAG, "PSRAM alloc failed for %u B RGB565", (unsigned)alloc_sz);
        return ESP_ERR_NO_MEM;
    }

    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.block_enable = false;

    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || !dec) {
        heap_caps_free(rgb);
        heap_caps_free(buf);
        ESP_LOGE(TAG, "jpeg_dec_open failed");
        return ESP_FAIL;
    }

    p->bmj_buf = buf;
    p->bmj_len = (size_t)fsize;
    p->rgb_buf = rgb;
    p->rgb_size = alloc_sz;
    p->dec = dec;
    p->width = hdr.width;
    p->height = hdr.height;
    p->fps_x10 = hdr.fps_x10;
    p->frame_count = hdr.frame_count;
    p->cur_frame = 0;
    p->loop = (hdr.flags & BMJ_FLAG_LOOP) != 0 || (hdr.frame_count > 1);

    if ((hdr.flags & BMJ_FLAG_SOUND) && frames_end + 8 < (size_t)fsize &&
        memcmp(buf + frames_end, "AUD1", 4) == 0) {
        uint32_t samples;
        memcpy(&samples, buf + frames_end + 4, sizeof(samples));
        if (samples > 0 && samples / 2 + (samples & 1) <= (size_t)fsize - frames_end - 8) {
            p->snd = buf + frames_end + 8;
            p->snd_samples = samples;
        }
    }

    esp_err_t err = decode_frame(p, 0);
    if (err != ESP_OK) {
        buddy_mjpeg_unload(p);
        return err;
    }

    memset(&p->img_dsc, 0, sizeof(p->img_dsc));
    p->img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    p->img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    p->img_dsc.header.w = hdr.width;
    p->img_dsc.header.h = hdr.height;
    p->img_dsc.header.stride = hdr.width * 2;
    p->img_dsc.data_size = rgb_sz;
    p->img_dsc.data = p->rgb_buf;
    p->loaded = true;

    ESP_LOGI(TAG, "Loaded %ux%u, %u frames @ %.1f fps (%u B)",
             hdr.width, hdr.height, hdr.frame_count, hdr.fps_x10 / 10.0f, (unsigned)fsize);
    return ESP_OK;
}

bool buddy_mjpeg_step(buddy_mjpeg_player_t *p)
{
    if (!p || !p->loaded || p->frame_count <= 1) return false;
    uint16_t next = (uint16_t)(p->cur_frame + 1);
    if (next >= p->frame_count) {
        if (!p->loop) return false;
        next = 0;
    }
    if (decode_frame(p, next) == ESP_OK) {
        p->cur_frame = next;
        return true;
    }
    return false;
}

bool buddy_mjpeg_show(buddy_mjpeg_player_t *p, uint16_t idx)
{
    if (!p || !p->loaded || idx >= p->frame_count || idx == p->cur_frame) return false;
    if (decode_frame(p, idx) != ESP_OK) return false;
    p->cur_frame = idx;
    return true;
}

const uint8_t *buddy_mjpeg_sound(const buddy_mjpeg_player_t *p, uint32_t *samples)
{
    if (!p || !p->loaded || !p->snd) return NULL;
    if (samples) *samples = p->snd_samples;
    return p->snd;
}

uint16_t buddy_mjpeg_fps_x10(const buddy_mjpeg_player_t *p)
{
    return (p && p->loaded) ? p->fps_x10 : 0;
}

uint16_t buddy_mjpeg_frame_count(const buddy_mjpeg_player_t *p)
{
    return (p && p->loaded) ? p->frame_count : 0;
}

const lv_image_dsc_t *buddy_mjpeg_get_img_dsc(const buddy_mjpeg_player_t *p)
{
    return (p && p->loaded) ? &p->img_dsc : NULL;
}

bool buddy_mjpeg_is_loaded(const buddy_mjpeg_player_t *p)
{
    return p && p->loaded;
}

bool buddy_mjpeg_is_animated(const buddy_mjpeg_player_t *p)
{
    return p && p->loaded && p->frame_count > 1;
}

uint16_t buddy_mjpeg_frame_period_ms(const buddy_mjpeg_player_t *p)
{
    if (!p || !p->loaded || p->frame_count <= 1) return 0;
    uint16_t fps_x10 = p->fps_x10 ? p->fps_x10 : 100;
    uint32_t ms = 10000U / fps_x10;
    if (ms < 66) ms = 66;     // cap at ~15 FPS
    if (ms > 500) ms = 500;
    return (uint16_t)ms;
}

uint16_t buddy_mjpeg_width(const buddy_mjpeg_player_t *p)
{
    return (p && p->loaded) ? p->width : 0;
}

uint16_t buddy_mjpeg_height(const buddy_mjpeg_player_t *p)
{
    return (p && p->loaded) ? p->height : 0;
}
