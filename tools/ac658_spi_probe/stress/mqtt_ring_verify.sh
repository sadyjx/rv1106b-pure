#!/usr/bin/env bash
# After new firmware: persistent downlink 64B/60s, then 256B and 1KB x3.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing}"
LOG="$ART/mqtt_ring_verify.log"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
mkdir -p "$ART"
# shellcheck disable=SC1090
source "$ENV_FILE"
: >"$LOG"

gate() {
  COOLDOWN_SEC=15 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local st
  st=$($ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 || true)
  echo "$st" | tee -a "$LOG"
  echo "$st" | rg -q 'rx_cap=8192' || {
    echo "RING_GATE fail: need rx_cap=8192" | tee -a "$LOG"
    return 2
  }
  echo "$st" | rg -q 'fw=0x56FB2EC5' || {
    echo "FW_GATE fail: need fw=0x56FB2EC5" | tee -a "$LOG"
    return 2
  }
}

one() {
  local pl="$1" sec="$2" iv="$3" cnt="$4" tag="$5"
  echo "======== $(date -Is) $tag payload=$pl ========" | tee -a "$LOG"
  COOLDOWN_SEC=30 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local tmp cid
  tmp=$(mktemp)
  cid="ring-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  local log
  log=$(mktemp)
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-bench $sec --mqtt-down-payload $pl --mqtt-cached-mode 0" >"$log" 2>&1 &
  local pid=$!
  for _ in $(seq 1 90); do
    rg -q 'mqtt_down_bench: ready' "$log" && break
    sleep 0.5
  done
  MQTT_ENV="$ENV_FILE" bash "$ROOT/mqtt_bench_pub.sh" "$pl" "$iv" "$cnt" &
  local pub=$!
  wait "$pid" || true
  wait "$pub" 2>/dev/null || true
  rg 'mqtt_down_bench_summary|bringup fail' "$log" | tee -a "$LOG" || tail -15 "$log" | tee -a "$LOG"
  rm -f "$log"
}

if ! gate; then
  echo "VERIFY_BLOCKED" | tee -a "$LOG"
  exit 2
fi
one 64 60 50 1300 a64
one 256 20 80 80 b256a
one 256 20 80 80 b256b
one 256 20 80 80 b256c
one 1024 20 200 40 c1ka
one 1024 20 200 40 c1kb
one 1024 20 200 40 c1kc
echo "RING_VERIFY_DONE" | tee -a "$LOG"
