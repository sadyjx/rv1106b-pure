#!/bin/sh
# 向 MQTT_DOWN_TOPIC 发固定长度 payload：前缀 seq,epoch_ms 后填充到 SIZE 字节。
# 用法: pub_down_size.sh SIZE INTERVAL_SEC DURATION_SEC
set -eu
SIZE=${1:?SIZE}
INTERVAL=${2:-0.1}
DUR=${3:-60}
ENV_FILE=${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}
set -a
# shellcheck disable=SC1090
. "$ENV_FILE"
set +a
PORT=${MQTT_PORT:-31193}
TOPIC=${MQTT_DOWN_TOPIC:?}
CID=${MQTT_PUB_CLIENT_ID:-worker-pub-down-$$}
END=$(($(date +%s) + DUR))
n=0
while [ "$(date +%s)" -lt "$END" ]; do
    n=$((n + 1))
    ms=$(date +%s%3N)
    payload=$(python3 -c "n=$n; ms=$ms; sz=int($SIZE); h='%d,%d'%(n,ms); print(h+'P'*(sz-len(h)))")
    mosquitto_pub -h "$MQTT_HOST" -p "$PORT" -u "$MQTT_USER" -P "$MQTT_PASSWD" \
        -i "$CID" -t "$TOPIC" -m "$payload"
    if awk "BEGIN{exit !($INTERVAL <= 0)}"; then
        sleep 0.001
    else
        sleep "$INTERVAL"
    fi
done
echo "pub_down_size sent=$n size=$SIZE interval=$INTERVAL dur=$DUR topic=$TOPIC"
