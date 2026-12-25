#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Sound of a video message: 16 kHz mono IMA ADPCM, copied on play so the caller may free `adpcm`.
bool buddy_msg_sound_play(const uint8_t *adpcm, uint32_t samples);
// Fades out in a few milliseconds.
void buddy_msg_sound_stop(void);
// Playback position in ms (0 while the speaker opens), or -1 when nothing is playing.
int32_t buddy_msg_sound_pos_ms(void);
