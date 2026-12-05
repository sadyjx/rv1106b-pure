#!/bin/sh
# 订 MQTT_UP_TOPIC，收 COUNT 条 MQTT 消息（默认 1），原样拼接后打印 sha256。
# mosquitto_sub -N 不追加换行，便于和本地文件比对。
# 账号从 MQTT_ENV 读取。client id 与模组分开。
set -eu
ENV_FILE=${MQTT_ENV:-}
if [ -n "$ENV_FILE" ]; then
    set -a
    # shellcheck disable=SC1090
    . "$ENV_FILE"
    set +a
fi
: "${MQTT_HOST:?set MQTT_HOST or MQTT_ENV}"
: "${MQTT_USER:?set MQTT_USER or MQTT_ENV}"
: "${MQTT_PASSWD:?set MQTT_PASSWD or MQTT_ENV}"
PORT=${MQTT_PORT:-31193}
TOPIC=${MQTT_UP_TOPIC:-watch/ab5682c/data}
COUNT=${1:-1}
OUT=${2:-/tmp/recv_img.bin}
WAIT=${MQTT_SUB_WAIT:-120}
CID=${MQTT_SUB_CLIENT_ID:-worker-recv-img-$$}
: > "$OUT"
mosquitto_sub -h "$MQTT_HOST" -p "$PORT" -u "$MQTT_USER" -P "$MQTT_PASSWD" \
    -i "$CID" -t "$TOPIC" -C "$COUNT" -W "$WAIT" -N >> "$OUT"
echo "bytes=$(wc -c < "$OUT") file=$OUT topic=$TOPIC client=$CID"
sha256sum "$OUT"
