#!/usr/bin/env bash
# Runs the guided tour on the PC with the real LVGL and writes sheet.png (every screen).
#   ./tools/tutorial_sim/run.sh [out_dir]      (needs managed_components/, i.e. one firmware build)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-${TMPDIR:-/tmp}/tutorial_sim}"
SIM="$ROOT/tools/tutorial_sim"
LVGL="$ROOT/managed_components/lvgl__lvgl"
mkdir -p "$OUT/obj"
sed -n '/^typedef enum {/,/^typedef void (\*buddy_pebble_coach_cb_t)/p' "$ROOT/main/ui/buddy_ui_pebble.h" \
    | awk '/PEBBLE_COACH_TAP/ {on=1; print "typedef enum {"} on' > "$OUT/coach_types.h"
INC=(-I"$SIM/stubs" -I"$OUT" -I"$LVGL" -I"$ROOT/main/ui" -I"$ROOT/main/plugins/messages" -I"$ROOT/main/plugins/tutorial" -DLV_CONF_INCLUDE_SIMPLE)
if [ ! -f "$OUT/liblvgl.a" ] || [ "$SIM/stubs/lv_conf.h" -nt "$OUT/liblvgl.a" ]; then
    find "$LVGL/src" -name '*.c' -print0 | OUT="$OUT" xargs -0 -P 6 -n 16 bash -c '
        for f in "$@"; do o="$OUT/obj/$(echo "${f#*lvgl__lvgl/}" | tr / _).o"
            gcc -O1 -w -DLV_CONF_INCLUDE_SIMPLE -I"'"$SIM"'/stubs" -I"'"$LVGL"'" -c "$f" -o "$o"; done' _
    ar rcs "$OUT/liblvgl.a" "$OUT"/obj/*.o
fi
gcc -std=gnu11 -O1 -g -fsanitize=address,undefined -Wall -Wno-cpp "${INC[@]}" "$SIM/tutorial_sim.c" \
    "$ROOT/main/plugins/tutorial/buddy_plugin_tutorial.c" "$ROOT"/main/ui/fonts/buddy_font_es_*.c \
    "$OUT/liblvgl.a" -lm -o "$OUT/tutorial_sim"
"$OUT/tutorial_sim" "$OUT/frames.rgb565"
ffmpeg -y -v error -f rawvideo -pix_fmt rgb565le -s 480x480 -i "$OUT/frames.rgb565" \
    -vf "scale=300:300,tile=6x4:padding=8:color=gray" -frames:v 1 "$OUT/sheet.png"
rm -f "$OUT/frames.rgb565"
echo "$OUT/sheet.png"
