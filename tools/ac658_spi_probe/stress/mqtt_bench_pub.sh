#!/usr/bin/env bash
# Publish numbered downlink bench payloads. Credentials: MQTT_ENV file (not in git).
set -euo pipefail
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
# shellcheck disable=SC1090
source "$ENV_FILE"
HOST="${MQTT_HOST:?}"
PORT="${MQTT_PORT:-1883}"
USER="${MQTT_USER:?}"
PASS="${MQTT_PASSWD:?}"
TOPIC="${MQTT_DOWN_TOPIC:?}"
PAYLOAD_SIZE="${1:-64}"
INTERVAL_MS="${2:-100}"
COUNT="${3:-50}"
PAD=$(python3 -c "print('x'*max(0,int($PAYLOAD_SIZE)-20))")
for i in $(seq 1 "$COUNT"); do
  TS=$(date +%s%3N)
  MSG="B,$i,$TS,$PAD"
  mosquitto_pub -h "$HOST" -p "$PORT" -u "$USER" -P "$PASS" -t "$TOPIC" -m "$MSG" -q 0
  sleep "$(python3 -c "print($INTERVAL_MS/1000.0)")"
done
