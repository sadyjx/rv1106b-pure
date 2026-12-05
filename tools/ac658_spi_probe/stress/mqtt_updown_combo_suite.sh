#!/usr/bin/env bash
# Simultaneous MQTT uplink (back-to-back) + downlink 256B @ ~7.8/s for 120s.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/updown_combo_$(date +%Y%m%d_%H%M%S)}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
SEC=120
DOWN_PL=256
DOWN_IV=80
mkdir -p "$ART"
LOG="$ART/suite.log"
exec > >(tee -a "$LOG") 2>&1

gate() {
  COOLDOWN_SEC=15 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local st
  st=$($ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 || true)
  echo "$st"
  echo "$st" | rg -q 'rx_cap=8192' || {
    echo "GATE fail: need rx_cap=8192"
    return 2
  }
  echo "$st" | rg -q 'fw=0x56FB2EC5' || {
    echo "GATE fail: need fw=0x56FB2EC5 (56fb2ec5-equivalent)"
    return 2
  }
}

watch_abort() {
  local plog="$1"
  while sleep 2; do
    if rg -q 'mqtt_updown_combo: up_fail|abort_reason=loss_gap|abort_reason=blk_dn_crc|blk_dn_crc=[1-9]' "$plog" 2>/dev/null; then
      echo "ABORT_WATCH: anomaly in probe log"
      return 1
    fi
    if ! kill -0 "$2" 2>/dev/null; then
      return 0
    fi
  done
}

one() {
  local tag="$1" up_pl="$2" extra="$3"
  local cnt rd plog
  cnt=$(python3 -c "print(max(1,int($SEC*1000/$DOWN_IV)))")
  rd="$ART/$tag"
  mkdir -p "$rd"
  echo "======== $(date -Is) $tag up=$up_pl down=$DOWN_PL sec=$SEC ========"
  COOLDOWN_SEC=25 bash "$ROOT/prep_phy_rst.sh" "$LOG" || return 1
  local tmp cid
  tmp=$(mktemp)
  cid="ud-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  plog="$rd/probe.log"
  export PUB_SEQ_LOG="$rd/pub_seq.log"
  $ADB shell "rm -f /tmp/host_raw.bin /tmp/host_seq.log; export AC658_SPI_QUIET=1 AC658_DOWN_RAW_LOG=/tmp/host_raw.bin AC658_DOWN_SEQ_LOG=/tmp/host_seq.log; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-updown-combo $SEC --mqtt-up-payload $up_pl --mqtt-down-payload $DOWN_PL --pub-piece-ms 1 $extra" >"$plog" 2>&1 &
  local pid=$!
  local watch_pid=""
  watch_abort "$plog" "$pid" &
  watch_pid=$!
  for _ in $(seq 1 120); do
    rg -q 'mqtt_updown_combo: ready' "$plog" && break
    sleep 0.5
  done
  if ! rg -q 'mqtt_updown_combo: ready' "$plog"; then
    echo "FAIL: probe not ready"
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    kill "$watch_pid" 2>/dev/null || true
    return 3
  fi
  MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$PUB_SEQ_LOG" bash "$ROOT/mqtt_bench_pub_log.sh" "$DOWN_PL" "$DOWN_IV" "$cnt" &
  local pub=$!
  wait "$pid" || true
  local prc=$?
  wait "$pub" 2>/dev/null || true
  kill "$watch_pid" 2>/dev/null || true
  wait "$watch_pid" 2>/dev/null || true
  $ADB pull /tmp/host_raw.bin "$rd/host_raw.bin" >/dev/null 2>&1 || true
  $ADB pull /tmp/host_seq.log "$rd/host_seq.log" >/dev/null 2>&1 || true
  python3 "$ROOT/analyze_down_loss.py" "$rd" | tee "$rd/analysis.txt"
  rg 'mqtt_updown_combo_summary' "$plog" || true
  unset PUB_SEQ_LOG
  if [[ $prc -ne 0 ]]; then
    echo "FAIL: probe exit $prc tag=$tag"
    return "$prc"
  fi
  if rg -q 'down_loss_gaps=[1-9]|delta_rx_drop=[1-9]|up_fail=[1-9]|blk_dn_crc=[1-9]' "$plog"; then
    echo "FAIL: summary anomaly tag=$tag"
    return 4
  fi
  return 0
}

echo "ART=$ART"
$ADB push "$PROBE" /tmp/probe_mqtt_blk >/dev/null
gate || exit 2
one combo_a 1024 "" || exit 10
one combo_b 2048 "--pub-blk" || exit 11
echo "UPDOWN_COMBO_DONE ART=$ART"
