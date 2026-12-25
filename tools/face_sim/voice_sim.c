// Host harness for the Pebble tone voice (main/ui/buddy_voice.c + main/board/buddy_tone.c):
// renders every clip at three moods to 16 kHz mono WAV with the exact device synthesizer,
// writes voice.html (audio players) and checks durations / headroom.
//   voice_sim <out_dir>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buddy_tone.h"
#include "buddy_voice.h"

#define RATE 16000

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void put16(FILE *f, uint16_t v) { fwrite(&v, 2, 1, f); }

static int render(const buddy_clip_t *c, const char *path, int *peak)
{
    static int16_t buf[RATE * 4];
    buddy_tone_synth_t s;
    buddy_tone_synth_init(&s, c, RATE, 1.0f);
    int n = 0, k;
    while ((k = buddy_tone_synth_next(&s, buf + n, 512)) > 0 && n < RATE * 3) n += k;
    *peak = 0;
    for (int i = 0; i < n; i++) if (abs(buf[i]) > *peak) *peak = abs(buf[i]);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite("RIFF", 1, 4, f); put32(f, 36 + n * 2); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 1); put16(f, 1); put32(f, RATE); put32(f, RATE * 2); put16(f, 2); put16(f, 16);
    fwrite("data", 1, 4, f); put32(f, n * 2); fwrite(buf, 2, n, f);
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : ".";
    static const struct { const char *name; float humor, energy; } moods[] = {
        { "neutral", 0.55f, 0.8f }, { "feliz", 0.9f, 0.9f }, { "cansado", 0.4f, 0.1f },
    };
    char path[512];
    snprintf(path, sizeof(path), "%s/voice.html", out);
    FILE *html = fopen(path, "w");
    if (!html) { perror(path); return 1; }
    fprintf(html, "<!doctype html><meta charset=utf-8><title>Pebble voice</title>"
                  "<style>body{font:15px system-ui;background:#111;color:#eee;padding:16px}"
                  "td{padding:4px 10px}audio{height:30px}</style><h1>Voz de Pebble</h1><table>"
                  "<tr><th></th><th>neutral</th><th>feliz</th><th>cansado</th></tr>");
    int fails = 0;
    uint32_t rng = 0x1234567u;
    printf("%-12s %8s %8s %8s   peak\n", "voz", "neutral", "feliz", "cansado");
    for (int k = 0; k < VOICE_COUNT; k++) {
        fprintf(html, "<tr><td>%s</td>", buddy_voice_name(k));
        printf("%-12s", buddy_voice_name(k));
        int worst = 0;
        for (int m = 0; m < 3; m++) {
            buddy_clip_t c;
            buddy_voice_clip(k, moods[m].humor, moods[m].energy, &rng, &c);
            snprintf(path, sizeof(path), "%s/voice_%s_%s.wav", out, buddy_voice_name(k), moods[m].name);
            int peak = 0;
            render(&c, path, &peak);
            if (peak > worst) worst = peak;
            uint32_t ms = buddy_clip_duration_ms(&c);
            printf(" %6ums", ms);
            if (ms > 1300 || c.count == 0) fails++;
            fprintf(html, "<td><audio controls src=\"voice_%s_%s.wav\"></audio></td>",
                    buddy_voice_name(k), moods[m].name);
        }
        printf("   %5d\n", worst);
        if (worst > 32000) fails++;
        fprintf(html, "</tr>");
    }
    fprintf(html, "</table>");
    fclose(html);
    printf("\n%s (%d failed)\n", fails ? "VOICE CHECK FAILED" : "voice check ok", fails);
    return fails ? 1 : 0;
}
