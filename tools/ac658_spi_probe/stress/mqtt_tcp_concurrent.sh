#!/usr/bin/env bash
# MQTT 常连 + 256B 下行 ~7.8/s + 透传 HTTP ~47KB，传图后再 1KB 上行/下行。
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/mqtt_tcp_stress_$(date +%Y%m%d_%H%M%S)}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
IMG_HOST="${IMG_HOST:-/home/yjx/rv1106b/artifacts/mqtt_timing/cap_50k.jpg}"
IMG_DEV="/tmp/cap_50k.jpg"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
PRE_SEC="${PRE_SEC:-12}"
POST_SEC="${POST_SEC:-45}"
DOWN_PL=256
DOWN_IV=80
CACHED="${CACHED:-1}"
mkdir -p "$ART"
LOG="$ART/suite.log"
exec > >(tee -a "$LOG") 2>&1

gate() {
  COOLDOWN_SEC=15 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local st
  st=$($ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 || true)
  echo "$st"
  echo "$st" | rg -q 'rx_cap=8192' || { echo "GATE fail: rx_cap"; return 2; }
  echo "$st" | rg -q 'fw=0x56FB2EC5' || { echo "GATE fail: fw"; return 2; }
}

run_one() {
  local tag="$1" extra="${2-}"
  local rd plog cnt
  rd="$ART/$tag"
  mkdir -p "$rd"
  cnt=$(python3 -c "print(max(1,int(($PRE_SEC+$POST_SEC+25)*1000/$DOWN_IV)))")
  echo "======== $(date -Is) $tag cached=$CACHED pre=$PRE_SEC post=$POST_SEC ========"
  COOLDOWN_SEC=25 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local tmp cid
  tmp=$(mktemp)
  cid="mtcp-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  $ADB push "$IMG_HOST" "$IMG_DEV" >/dev/null
  plog="$rd/probe.log"
  export PUB_SEQ_LOG="$rd/pub_seq.log"
  local pause="$rd/tcp_pause"
  rm -f "$pause"
  PUB_PAUSE_FILE="$pause" MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$PUB_SEQ_LOG" bash "$ROOT/mqtt_bench_pub_log.sh" "$DOWN_PL" "$DOWN_IV" "$cnt" &
  local pub=$!
  sleep 0.4
  local prc=0
  $ADB shell "rm -f /tmp/host_raw.bin /tmp/host_seq.log; export AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1 AC658_DOWN_RAW_LOG=/tmp/host_raw.bin AC658_DOWN_SEQ_LOG=/tmp/host_seq.log; $PROBE $BASE --mqtt-env /tmp/mqtt.env --tcp-http-upload-img $IMG_DEV --mqtt-tcp-stress $POST_SEC --mqtt-tcp-stress-pre $PRE_SEC --mqtt-down-payload $DOWN_PL --mqtt-up-payload 1024 --mqtt-cached-mode $CACHED $extra" 2>&1 | tee "$plog" | while IFS= read -r line; do
    if [[ "$line" == *TCP_WINDOW_BEGIN* ]]; then
      touch "$pause"
    elif [[ "$line" == *TCP_WINDOW_END* ]]; then
      rm -f "$pause"
    fi
  done
  prc=${PIPESTATUS[0]}
  rm -f "$pause"
  wait "$pub" 2>/dev/null || true
  $ADB pull /tmp/host_raw.bin "$rd/host_raw.bin" >/dev/null 2>&1 || true
  $ADB pull /tmp/host_seq.log "$rd/host_seq.log" >/dev/null 2>&1 || true
  python3 "$ROOT/analyze_down_loss.py" "$rd" | tee "$rd/analysis.txt" || true
  rg 'mqtt_tcp_stress_summary|tcp_http_timing|mqtt_tcp_stress: abort|up_fail|loss_gap|CME ERROR' "$plog" || true
  unset PUB_SEQ_LOG
  if [[ $prc -ne 0 ]]; then
    echo "FAIL probe rc=$prc tag=$tag"
    return "$prc"
  fi
  if rg -q 'abort before tcp|abort_reason=(loss_gap|up_fail|blk_dn_crc)|post_loss_gaps=[1-9]|pre_loss_gaps=[1-9]|pre_pps=0\\.00|tcp_code=[^0]|tcp_http_exit_code=[^0]|urc_in_stream=[1-9]|fail urc_in_stream|fail read_ms' "$plog" 2>/dev/null; then
    echo "FAIL summary anomaly tag=$tag"
    return 4
  fi
  return 0
}

run_tcp_solo() {
  local rd="$ART/tcp_solo"
  mkdir -p "$rd"
  echo "======== $(date -Is) tcp_solo ========"
  COOLDOWN_SEC=15 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  $ADB push "$IMG_HOST" "$IMG_DEV" >/dev/null
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --tcp-http-upload-img $IMG_DEV" >"$rd/probe.log" 2>&1
  local prc=$?
  rg 'tcp_http_timing' "$rd/probe.log" || true
  return $prc
}

run_coexist() {
  local rd="$ART/coexist"
  mkdir -p "$rd"
  echo "======== $(date -Is) mqtt_tcp_coexist ========"
  COOLDOWN_SEC=15 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  $ADB push "$ENV_FILE" /tmp/mqtt.env >/dev/null
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-tcp-coexist" >"$rd/probe.log" 2>&1
  rg 'coexist:|exit_ok=' "$rd/probe.log" || true
}

echo "ART=$ART"
$ADB push "$PROBE" /tmp/probe_mqtt_blk >/dev/null
gate || exit 2
run_tcp_solo || exit 10
run_coexist || exit 11
run_one stress_down_tcp_up || exit 12
echo "MQTT_TCP_STRESS_DONE ART=$ART"
