#!/usr/bin/env bash
# 四条业务链路各自单独跑通（不 mix）；每条前轻量 prep_phy_rst。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../../.." && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/four_path_separate}"
ADB="${ADB:-adb -s 192.168.31.39:5555}"
PROBE_HOST="${PROBE_HOST:-/tmp/ac658_spi_probe_biz}"
PROBE_DEV="/tmp/ac658_spi_probe_biz"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
IMG_HOST="${IMG_HOST:-/home/yjx/rv1106b/artifacts/mqtt_timing/cap_50k.jpg}"
IMG_DEV="/tmp/cap_50k.jpg"
COOLDOWN_SEC="${COOLDOWN_SEC:-18}"
POST_PREP_SLEEP_SEC="${POST_PREP_SLEEP_SEC:-28}"

mkdir -p "$ART"
TS="$(date +%Y%m%d_%H%M%S)"
make -C "$REPO/tools/ac658_spi_probe" OUT="$PROBE_HOST" -j"$(nproc)" >/dev/null

BASE="-d /dev/spidev0.0 -s 460800 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
export ADB PROBE="$PROBE_DEV"

prep() {
  local tag="$1"
  local plog="$ART/prep_${tag}_${TS}.log"
  COOLDOWN_SEC="$COOLDOWN_SEC" bash "$ROOT/prep_phy_rst.sh" "$plog" >/dev/null
  sleep "$POST_PREP_SLEEP_SEC"
  $ADB shell 'killall ac658_spi_probe_biz 2>/dev/null; true'
  $ADB push "$PROBE_HOST" "$PROBE_DEV" >/dev/null
  $ADB push "$IMG_HOST" "$IMG_DEV" >/dev/null
  local tmp
  tmp=$(mktemp)
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=fp4-${tag}-$(date +%s)" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
}

run_path1() {
  local log="$ART/path1_mqtt_up_${TS}.log"
  prep "up"
  $ADB shell "export AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1; $PROBE_DEV $BASE \
    --mqtt-env /tmp/mqtt.env --mqtt-up-bench 25 --mqtt-up-payload 2048" >"$log" 2>&1 || true
  printf '%s\n' "$log"
}

run_path2() {
  local log="$ART/path2_mqtt_down_${TS}.log"
  local publog="$ART/path2_pub_${TS}.log"
  prep "dn"
  rm -f "$publog"
  $ADB shell "export AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1 AC658_MQTTREAD_DRAIN_MS=45000; $PROBE_DEV $BASE \
    --mqtt-env /tmp/mqtt.env --mqtt-down-bench 50 --mqtt-down-payload 512" >"$log" 2>&1 &
  local pid=$!
  local started="$ART/.dn_pub_started_${TS}"
  rm -f "$started"
  while kill -0 "$pid" 2>/dev/null; do
    if [[ -f "$started" ]]; then
      sleep 1
      continue
    fi
    if rg -q 'mqtt_down_bench: ready' "$log" 2>/dev/null; then
      touch "$started"
      MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$publog" \
        bash "$ROOT/mqtt_bench_pub_log.sh" 512 100 40 &
    fi
    sleep 0.3
  done
  wait "$pid" || true
  pkill -f "mqtt_bench_pub_log.sh 512 100 40" 2>/dev/null || true
  printf '%s\n' "$log"
}

run_path3() {
  local log="$ART/path3_http_up_${TS}.log"
  prep "http"
  $ADB shell "export AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1 TCP_HTTP_READ_CAP_MS=120000; $PROBE_DEV $BASE \
    --tcp-http-upload-img $IMG_DEV" >"$log" 2>&1 || true
  printf '%s\n' "$log"
}

run_path4() {
  local log="$ART/path4_http_get_${TS}.log"
  prep "get"
  # GET 独占透传：不进 MIPRD 缓存，退出 +++ 后再测 MQTT。
  local GET_ENV="AC658_SPI_QUIET=1 TCP_HTTP_GET_OFFSET_RESYNC=0"
  GET_ENV="$GET_ENV TCP_HTTP_GET_MAX_BYTES=65536"
  GET_ENV="$GET_ENV TCP_HTTP_GET_EXPECT_MD5=fcd6bcb56c1689fcef28b57c22475bad"
  GET_ENV="$GET_ENV HTTP_GET_URL=http://139.196.196.93/hc/file/65743910-c83a-11f1-b904-cdb4f4c0f9b9.bin"
  $ADB shell "export $GET_ENV; $PROBE_DEV $BASE --tcp-http-get" >"$log" 2>&1 || true
  printf '%s\n' "$log"
}

echo "=== path1 mqtt up ==="
L1=$(run_path1)
echo "=== path2 mqtt down ==="
L2=$(run_path2)
echo "=== path3 http upload ==="
L3=$(run_path3)
echo "=== path4 http get ==="
L4=$(run_path4)

SUM="$ART/summary_${TS}.txt"
{
  echo "ts=$TS branch=$(git -C "$REPO" rev-parse --abbrev-ref HEAD) commit=$(git -C "$REPO" log -1 --oneline)"
  echo "logs: $L1 $L2 $L3 $L4"
  echo "--- path1 ---"
  rg -n 'mqtt_up_bench:|PUBLISH|publish|>|result missing|blk-up|dma armed|up_fail|up_ok' "$L1" | tail -40 || true
  echo "--- path2 ---"
  rg -n 'mqtt_down_bench_summary|mqtt_down_bench: ready|loss_gap|rx=' "$L2" | tail -15 || true
  echo "--- path3 ---"
  rg -n 'tcp_http_timing|http_status|biz_ok|blk_drain|result missing|abort' "$L3" | tail -20 || true
  echo "--- path4 ---"
  rg -n 'tcp_http_get|http_status|md5|ok=|fail|align' "$L4" | tail -20 || true
} | tee "$SUM"

echo "summary=$SUM"
