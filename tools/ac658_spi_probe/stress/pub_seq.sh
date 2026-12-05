#!/bin/sh
# 每 100ms 向 MQTT_DOWN_TOPIC 发一行 seq,epoch_ms，连续 60 秒。
# 账号从 MQTT_ENV（默认不猜路径）读取。本脚本使用独立 client id，避免踢掉模组会话。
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
TOPIC=${MQTT_DOWN_TOPIC:-watch/ab5682c/down}
CID=${MQTT_PUB_CLIENT_ID:-worker-pub-seq-$$}
END=$(($(date +%s) + 60))
n=0
while [ "$(date +%s)" -lt "$END" ]; do
    n=$((n + 1))
    ms=$(date +%s%3N)
    mosquitto_pub -h "$MQTT_HOST" -p "$PORT" -u "$MQTT_USER" -P "$MQTT_PASSWD" \
        -i "$CID" -t "$TOPIC" -m "$n,$ms"
    sleep 0.1
done
echo "pub_seq sent=$n topic=$TOPIC client=$CID"
