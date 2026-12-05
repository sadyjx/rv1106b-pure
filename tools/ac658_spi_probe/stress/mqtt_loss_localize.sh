#!/usr/bin/env bash
# Downlink loss localization: pub seq log + host raw pull + host parsed seq + STATUS deltas.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/loss_loc_$(date +%Y%m%d_%H%M%S)}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
mkdir -p "$ART"
LOG="$ART/suite.log"
exec > >(tee -a "$LOG") 2>&1

one() {
  local tag="$1" pl="$2" sec="$3" iv="$4"
  local cnt
  cnt=$(python3 -c "print(max(1,int($sec*1000/$iv)))")
  local rd="$ART/$tag"
  mkdir -p "$rd"
  echo "======== $(date -Is) $tag payload=$pl sec=$sec iv=$iv cnt=$cnt ========"
  COOLDOWN_SEC=25 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local tmp cid
  tmp=$(mktemp)
  cid="loss-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  local plog="$rd/probe.log"
  export PUB_SEQ_LOG="$rd/pub_seq.log"
  $ADB shell "rm -f /tmp/host_raw.bin /tmp/host_seq.log; export AC658_SPI_QUIET=1 AC658_DOWN_RAW_LOG=/tmp/host_raw.bin AC658_DOWN_SEQ_LOG=/tmp/host_seq.log; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-bench $sec --mqtt-down-payload $pl --mqtt-cached-mode 0" >"$plog" 2>&1 &
  local pid=$!
  for _ in $(seq 1 120); do
    rg -q 'mqtt_down_bench: ready' "$plog" && break
    sleep 0.5
  done
  MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$PUB_SEQ_LOG" bash "$ROOT/mqtt_bench_pub_log.sh" "$pl" "$iv" "$cnt" &
  local pub=$!
  wait "$pid" || true
  wait "$pub" 2>/dev/null || true
  $ADB pull /tmp/host_raw.bin "$rd/host_raw.bin" >/dev/null 2>&1 || true
  $ADB pull /tmp/host_seq.log "$rd/host_seq.log" >/dev/null 2>&1 || true
  python3 "$ROOT/analyze_down_loss.py" "$rd" | tee "$rd/analysis.txt"
  unset PUB_SEQ_LOG
}

echo "ART=$ART"
one a64 64 60 50
one b256a 256 120 80
one b256b 256 120 80
one b256c 256 120 80
one c1ka 1024 120 200
one c1kb 1024 120 200
echo "LOSS_LOC_DONE ART=$ART"
