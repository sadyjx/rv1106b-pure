#!/usr/bin/env bash
# One down-bench round: wait for probe ready, flood publish, wait probe exit.
set -euo pipefail
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
PAYLOAD="${1:-64}"
SEC="${2:-12}"
INTERVAL_MS="${3:-50}"
COUNT="${4:-300}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
# shellcheck disable=SC1090
source "$ENV_FILE"
PUSH_ENV=$(mktemp)
grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$PUSH_ENV" || true
if [[ -n "${AC658_MQTT_CLIENT_ID:-}" ]]; then
  echo "MQTT_CLIENT_ID=$AC658_MQTT_CLIENT_ID" >>"$PUSH_ENV"
else
  grep '^MQTT_CLIENT_ID=' "$ENV_FILE" >>"$PUSH_ENV" || true
fi
$ADB push "$PUSH_ENV" /tmp/mqtt.env >/dev/null
rm -f "$PUSH_ENV"
LOG=$(mktemp)
$ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-bench $SEC --mqtt-down-payload $PAYLOAD --mqtt-cached-mode 0" >"$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 60); do
  if grep -q 'mqtt_down_bench: ready' "$LOG"; then
    break
  fi
  sleep 0.2
done
MQTT_ENV="$ENV_FILE" bash "$(dirname "$0")/mqtt_bench_pub.sh" "$PAYLOAD" "$INTERVAL_MS" "$COUNT" &
PUB_PID=$!
wait "$PID" || true
wait "$PUB_PID" 2>/dev/null || true
if rg -q 'mqtt_down_bench_summary|bringup fail' "$LOG"; then
  rg 'mqtt_down_bench_summary|bringup fail|boot:' "$LOG" || true
else
  echo "mqtt_down_host: probe log tail (no summary):" >&2
  tail -15 "$LOG" >&2
fi
rm -f "$LOG"
sleep 30
