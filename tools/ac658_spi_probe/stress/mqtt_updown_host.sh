#!/usr/bin/env bash
set -euo pipefail
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
SEC="${1:-60}"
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
UPLOG=$(mktemp)
mosquitto_sub -h "$MQTT_HOST" -p "$MQTT_PORT" -u "$MQTT_USER" -P "$MQTT_PASSWD" -t "$MQTT_UP_TOPIC" -v >"$UPLOG" 2>&1 &
SUBPID=$!
sleep 0.5
( MQTT_ENV="$ENV_FILE" bash "$(dirname "$0")/mqtt_bench_pub.sh" 64 100 "$((SEC*10))" ) &
D1=$!
( MQTT_ENV="$ENV_FILE" bash "$(dirname "$0")/mqtt_bench_pub.sh" 1024 500 "$((SEC*2))" ) &
D2=$!
$ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-updown-mix $SEC" >"$LOG" 2>&1 &
PID=$!
wait "$PID" || true
kill "$SUBPID" 2>/dev/null || true
wait "$D1" 2>/dev/null || true
wait "$D2" 2>/dev/null || true
UP_RX=$(rg -c '^U,' "$UPLOG" 2>/dev/null || echo 0)
echo "host_up_topic_lines=$UP_RX"
rg 'mqtt_updown_mix_summary|bringup fail|miso_magic|retry_stats|pub_wait_down_urc' "$LOG" || true
rm -f "$LOG" "$UPLOG"
