#!/usr/bin/env bash
# QoS0 numbered downlink; log every published seq to PUB_SEQ_LOG.
set -euo pipefail
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
PUB_SEQ_LOG="${PUB_SEQ_LOG:?set PUB_SEQ_LOG}"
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
: >"$PUB_SEQ_LOG"
for i in $(seq 1 "$COUNT"); do
  # 暂停时不能跳过序号，否则设备会把空号当成 loss_gap。
  while [[ -n "${PUB_PAUSE_FILE:-}" ]] && [[ -f "$PUB_PAUSE_FILE" ]]; do
    sleep 0.05
  done
  TS=$(date +%s%3N)
  MSG="B,$i,$TS,$PAD"
  echo "$i,$TS" >>"$PUB_SEQ_LOG"
  mosquitto_pub -h "$HOST" -p "$PORT" -u "$USER" -P "$PASS" -t "$TOPIC" -m "$MSG" -q 0
  sleep "$(python3 -c "print($INTERVAL_MS/1000.0)")"
done
