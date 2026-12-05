#!/usr/bin/env bash
# 单次 PHY_RST + 一轮 mqtt-http-mix（MQTT 上/下 + HTTP 传图）+ 独立进程 cache GET（同一次复位窗口，不再 prep）。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../../.." && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/mix_four_path}"
ADB="${ADB:-adb -s 192.168.31.39:5555}"
PROBE="${PROBE:-/tmp/ac658_spi_probe_biz}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
IMG_HOST="${IMG_HOST:-/home/yjx/rv1106b/artifacts/mqtt_timing/cap_50k.jpg}"
IMG_DEV="/tmp/cap_50k.jpg"
SEC="${SEC:-120}"
HTTP_IV="${HTTP_IV:-50}"
COOLDOWN_SEC="${COOLDOWN_SEC:-25}"
POST_PREP_SLEEP_SEC="${POST_PREP_SLEEP_SEC:-45}"
# 1=mix 内联 GET（默认 0，走独立 probe --tcp-http-get）
INLINE_GET="${AC658_MIX_HTTP_GET_INLINE:-0}"

mkdir -p "$ART"
TS="$(date +%Y%m%d_%H%M%S)"
MIX_LOG="$ART/mix_${TS}.log"
GET_LOG="$ART/get_${TS}.log"
PAUSE="$ART/pub.pause"
PUB_SEQ_LOG="$ART/pub_seq_${TS}.log"

make -C "$REPO/tools/ac658_spi_probe" OUT="$PROBE" -j"$(nproc)" >/dev/null

COOLDOWN_SEC="$COOLDOWN_SEC" bash "$ROOT/prep_phy_rst.sh" "$ART/prep_${TS}.log"
echo "post_prep_sleep_sec=$POST_PREP_SLEEP_SEC"
sleep "$POST_PREP_SLEEP_SEC"
$ADB shell 'killall ac658_spi_probe_biz 2>/dev/null; true'

$ADB push "$PROBE" /tmp/ac658_spi_probe_biz >/dev/null
$ADB push "$IMG_HOST" "$IMG_DEV" >/dev/null
tmp=$(mktemp)
grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
echo "MQTT_CLIENT_ID=mix4-$(date +%s)" >>"$tmp"
$ADB push "$tmp" /tmp/mqtt.env >/dev/null
rm -f "$tmp"

BASE="-d /dev/spidev0.0 -s 460800 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
MIX_ENV="AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1 AC658_MQTTREAD_DRAIN_MS=45000 TCP_HTTP_READ_CAP_MS=120000"
MIX_ENV="$MIX_ENV AC658_MIX_HTTP_GET=1 AC658_MIX_WARMUP_MS=6000 TCP_HTTP_GET_OFFSET_RESYNC=0"
if [[ "$INLINE_GET" == "1" ]]; then
  MIX_ENV="$MIX_ENV TCP_HTTP_GET_CACHE=1 TCP_HTTP_GET_MAX_BYTES=65536"
  MIX_ENV="$MIX_ENV TCP_HTTP_GET_EXPECT_MD5=fcd6bcb56c1689fcef28b57c22475bad"
  MIX_ENV="$MIX_ENV HTTP_GET_URL=http://139.196.196.93/http_get_15m.bin"
else
  MIX_ENV="$MIX_ENV AC658_MIX_HTTP_GET_DEFER=1"
fi

cnt=$(python3 -c "print(max(1,int($SEC*1000/80)))")
rm -f "$PAUSE" "$MIX_LOG" "$GET_LOG"
: >"$PUB_SEQ_LOG"

$ADB shell "export $MIX_ENV; /tmp/ac658_spi_probe_biz $BASE --mqtt-env /tmp/mqtt.env \
  --mqtt-up-payload 2048 --mqtt-down-payload 512 --tcp-http-upload-img $IMG_DEV \
  --mqtt-http-mix-sec $SEC --mqtt-http-mix-interval $HTTP_IV" >"$MIX_LOG" 2>&1 &
mix_pid=$!

PUB_STARTED="$ART/pub_started_${TS}"
tail -n0 -F "$MIX_LOG" | while IFS= read -r line; do
  case "$line" in
    *"mqtt_http_mix: ready"*)
      if [[ ! -f "$PUB_STARTED" ]]; then
        touch "$PUB_STARTED"
        MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$PUB_SEQ_LOG" PUB_PAUSE_FILE="$PAUSE" \
          bash "$ROOT/mqtt_bench_pub_log.sh" 512 80 "$cnt" &
      fi
      ;;
    *"mqtt_tcp_stress: TCP_WINDOW_BEGIN"*) touch "$PAUSE" ;;
    *"mqtt_tcp_stress: TCP_WINDOW_END"*) rm -f "$PAUSE" ;;
  esac
done &
tail_pid=$!

wait "$mix_pid" || true
mix_rc=$?
pkill -f "mqtt_bench_pub_log.sh 512 80 $cnt" 2>/dev/null || true
kill "$tail_pid" 2>/dev/null || true

echo "=== mix log tail ==="
rg 'mqtt_http_mix_summary|http_ok |http_fail|http_get_|biz_ok|tcp_http_timing|up_fail|abort_reason|miso_magic' "$MIX_LOG" | tail -20 || true

get_rc=0
if [[ "$INLINE_GET" != "1" ]]; then
  if [[ "$mix_rc" -ne 0 ]] || ! rg -q 'mqtt_http_mix_summary' "$MIX_LOG"; then
    echo "mix failed rc=$mix_rc; skip deferred GET"
    exit "${mix_rc:-3}"
  fi
  if ! rg -q 'http_ok=[1-9]' "$MIX_LOG" || ! rg -q 'up_ok=[1-9]' "$MIX_LOG"; then
    echo "mix summary missing http_ok/up_ok; skip deferred GET"
    exit 3
  fi
  sleep "${AC658_MIX_POST_GET_SLEEP_SEC:-8}"
  GET_ENV="AC658_SPI_QUIET=1 TCP_HTTP_GET_CACHE=1 TCP_HTTP_GET_OFFSET_RESYNC=0"
  GET_ENV="$GET_ENV TCP_HTTP_GET_MAX_BYTES=65536"
  GET_ENV="$GET_ENV TCP_HTTP_GET_EXPECT_MD5=fcd6bcb56c1689fcef28b57c22475bad"
  GET_ENV="$GET_ENV HTTP_GET_URL=http://139.196.196.93/http_get_15m.bin"
  $ADB shell "export $GET_ENV; /tmp/ac658_spi_probe_biz $BASE --tcp-http-get" >"$GET_LOG" 2>&1 || get_rc=$?
  echo "=== get log tail ==="
  rg 'tcp_http_get_cache_timing|http_status|md5=|ok=|fail|align abort' "$GET_LOG" | tail -15 || true
fi

if [[ "$INLINE_GET" == "1" ]]; then
  exit "$mix_rc"
fi
if [[ "$get_rc" -ne 0 ]]; then
  exit "$get_rc"
fi
if ! rg -q 'tcp_http_get_cache_timing.*ok=1' "$GET_LOG"; then
  echo "GET missing ok=1 in timing line"
  exit 3
fi
exit 0
