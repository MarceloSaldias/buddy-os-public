#!/usr/bin/env bash
# Builds the host face harness, prints the redraw/motion/blink report and writes
# face_sheet.html (contact sheet of every expression and reaction) next to the binary.
# Also runs the IMU motion classifier checks (motion_sim.c, synthetic accel scenarios) and
# renders the tone voice to WAV + voice.html (voice_sim.c, same synthesizer as the device).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-${TMPDIR:-/tmp}/face_sim}"
mkdir -p "$OUT"
gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/main/ui" \
    "$ROOT/tools/face_sim/face_sim.c" "$ROOT/main/ui/buddy_face.c" "$ROOT/main/ui/buddy_confetti.c" "$ROOT/main/ui/buddy_mood.c" -lm -o "$OUT/face_sim"
gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/main/ui" \
    "$ROOT/tools/face_sim/motion_sim.c" "$ROOT/main/ui/buddy_motion.c" -lm -o "$OUT/motion_sim"
gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/main/ui" -I"$ROOT/main/board" \
    "$ROOT/tools/face_sim/voice_sim.c" "$ROOT/main/ui/buddy_voice.c" "$ROOT/main/board/buddy_tone.c" \
    -lm -o "$OUT/voice_sim"
gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/main/ui" "$ROOT/tools/face_sim/standby_test.c" -o "$OUT/standby_test"
"$OUT/standby_test"
"$OUT/face_sim" check
echo
"$OUT/motion_sim"
echo
"$OUT/voice_sim" "$OUT"
"$OUT/face_sim" sheet | python3 "$ROOT/tools/face_sim/sheet.py" > "$OUT/face_sheet.html"
echo
echo "sheet: $OUT/face_sheet.html"
echo "voice: $OUT/voice.html"
