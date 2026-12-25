#!/usr/bin/env bash
set -euo pipefail

IDF_DIR="${IDF_PATH:-$HOME/esp/esp-idf}"
if [ ! -f "$IDF_DIR/export.sh" ]; then
  echo "Error: ESP-IDF not found at $IDF_DIR" >&2
  echo "Expected export script at $IDF_DIR/export.sh" >&2
  exit 1
fi

# Source ESP-IDF environment quietly
# shellcheck disable=SC1091
source "$IDF_DIR/export.sh" >/dev/null

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$PROJECT_ROOT"

PROFILE="${BUDDY_PROFILE:-}"
while [ $# -gt 0 ]; do
  case "$1" in
    -p|--profile)
      if [ $# -lt 2 ]; then
        echo "Error: $1 requires a profile name (e.g., minivaldo, companion)" >&2
        exit 1
      fi
      PROFILE="$2"
      shift 2
      ;;
    *)
      break
      ;;
  esac
done

IDF_FLAGS=()
if [ -n "$PROFILE" ]; then
  PROFILE_FILE="$PROJECT_ROOT/profiles/$PROFILE.defaults"
  if [ ! -f "$PROFILE_FILE" ]; then
    echo "Error: Profile '$PROFILE' not found ($PROFILE_FILE)" >&2
    exit 1
  fi
  BUILD_DIR="$PROJECT_ROOT/build-$PROFILE"
  SDKCONFIG_FILE="$PROJECT_ROOT/sdkconfig.$PROFILE"
  IDF_FLAGS=(-B "$BUILD_DIR" -D "SDKCONFIG=$SDKCONFIG_FILE" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;profiles/$PROFILE.defaults")
else
  BUILD_DIR="$PROJECT_ROOT/build"
  SDKCONFIG_FILE="$PROJECT_ROOT/sdkconfig"
fi

detect_port() {
  if [ -n "${ESPPORT:-}" ]; then
    echo "$ESPPORT"
    return 0
  fi
  for dev in /dev/ttyACM* /dev/ttyUSB*; do
    if [ -e "$dev" ]; then
      echo "$dev"
      return 0
    fi
  done
  return 1
}

# Relay admin calls (companion's private OTA channel); the token never shows up in `ps`.
relay_url() {
  if [ -n "${OTA_SERVER_URL:-}" ]; then echo "$OTA_SERVER_URL"
  elif curl -fsS --max-time 2 http://127.0.0.1:8788/health >/dev/null 2>&1; then echo "http://127.0.0.1:8788"
  else echo "https://buddy.example.com"; fi
}
relay_admin() {
  local secrets="${BUDDY_RELAY_SECRETS:-$HOME/.config/buddy-relay/secrets.json}"
  if [ ! -f "$secrets" ]; then
    echo "Error: $secrets not found (start buddy-relay.service first)." >&2
    return 1
  fi
  python3 -c 'import json,sys; print("header = \"Authorization: Bearer " + json.load(open(sys.argv[1]))["admin_token"] + "\"")' "$secrets" \
    | curl -K - "$@"
}

cmd="${1:-build}"
shift || true

case "$cmd" in
  build)
    if [ ! -f "$SDKCONFIG_FILE" ]; then
      exec idf.py "${IDF_FLAGS[@]}" set-target esp32s3 build "$@"
    else
      exec idf.py "${IDF_FLAGS[@]}" build "$@"
    fi
    ;;
  rebuild)
    rm -f "$SDKCONFIG_FILE" "$SDKCONFIG_FILE.old"
    exec idf.py "${IDF_FLAGS[@]}" set-target esp32s3 fullclean build "$@"
    ;;
  flash)
    PORT="$(detect_port)" || { echo "Error: No ESP32-S3 USB serial port found (/dev/ttyACM* or /dev/ttyUSB*). Plug in the board or set ESPPORT." >&2; exit 1; }
    echo "Flashing BuddyOS${PROFILE:+ [$PROFILE]} on $PORT..."
    exec idf.py "${IDF_FLAGS[@]}" -p "$PORT" flash "$@"
    ;;
  monitor)
    PORT="$(detect_port)" || { echo "Error: No ESP32-S3 USB serial port found (/dev/ttyACM* or /dev/ttyUSB*). Plug in the board or set ESPPORT." >&2; exit 1; }
    exec idf.py "${IDF_FLAGS[@]}" -p "$PORT" monitor "$@"
    ;;
  flash-monitor)
    PORT="$(detect_port)" || { echo "Error: No ESP32-S3 USB serial port found (/dev/ttyACM* or /dev/ttyUSB*). Plug in the board or set ESPPORT." >&2; exit 1; }
    echo "Flashing & monitoring BuddyOS${PROFILE:+ [$PROFILE]} on $PORT..."
    exec idf.py "${IDF_FLAGS[@]}" -p "$PORT" flash monitor "$@"
    ;;
  port)
    detect_port || { echo "No ESP32-S3 serial device detected." >&2; exit 1; }
    ;;
  ota)
    HOST="${1:-}"
    if [ -z "$HOST" ]; then
      echo "Usage: ./scripts/idf.sh [-p profile] ota <device-wifi-or-tailscale-ip>" >&2
      exit 1
    fi
    BIN="$BUILD_DIR/buddy_os.bin"
    if [ ! -f "$BIN" ]; then
      echo "Error: $BIN not found. Run ./scripts/idf.sh${PROFILE:+ -p $PROFILE} build first." >&2
      exit 1
    fi
    echo "Pushing $BIN to http://$HOST/api/ota ..."
    curl --fail --progress-bar -X POST --data-binary "@$BIN" "http://$HOST/api/ota"
    echo ""
    ;;
  publish-ota)
    NOTES="${1:-BuddyOS OTA build}"
    BIN="$BUILD_DIR/buddy_os.bin"
    VER="$(tr -d '[:space:]' < "$PROJECT_ROOT/version.txt" 2>/dev/null || echo '0.2.1')"
    if [ ! -f "$BIN" ]; then
      echo "Error: $BIN not found. Run ./scripts/idf.sh${PROFILE:+ -p $PROFILE} build first." >&2
      exit 1
    fi
    ENC_NOTES="$(python3 -c 'import sys,urllib.parse; print(urllib.parse.quote(sys.argv[1]))' "$NOTES")"
    if [ "$PROFILE" = "companion" ]; then
      SERVER="$(relay_url)"
      # Private channel: publish only if strangers cannot download it.
      for base in "$SERVER" https://buddy.example.com; do
        CODE="$(curl -s -o /dev/null -w '%{http_code}' --max-time 15 "$base/ota/companion/buddy_os.bin" || true)"
        if [ "$CODE" != "401" ]; then
          echo "Error: $base/ota/companion/ answers $CODE to anonymous requests (expected 401). Not publishing." >&2
          exit 1
        fi
      done
      echo "Publishing BuddyOS [companion] v$VER to $SERVER (private channel) ..."
      relay_admin --fail-with-body --progress-bar -X POST --data-binary "@$BIN" \
        "$SERVER/ota/companion/publish?version=$VER&notes=$ENC_NOTES"
      echo ""
    else
      SERVER="${OTA_SERVER_URL:-https://ota.example.com}"
      if [ -z "$PROFILE" ] || [ "$PROFILE" = "minivaldo" ]; then
        python3 "$PROJECT_ROOT/scripts/archive-symbols.py" "$BUILD_DIR"
      fi
      echo "Publishing BuddyOS${PROFILE:+ [$PROFILE]} v$VER to $SERVER ..."
      curl --fail --progress-bar -X POST --data-binary "@$BIN" "$SERVER/publish?version=$VER&notes=$ENC_NOTES"
      echo ""
    fi
    ;;
  withdraw-ota)
    relay_admin -fsS -X POST "$(relay_url)/ota/companion/withdraw"
    echo ""
    ;;
  fleet)
    relay_admin -fsS "$(relay_url)/api/fleet" | python3 "$PROJECT_ROOT/tools/buddy_relay/fleet.py"
    ;;
  *)
    exec idf.py "${IDF_FLAGS[@]}" "$cmd" "$@"
    ;;
esac
