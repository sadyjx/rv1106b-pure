#!/usr/bin/env bash
# Downlink ablation: A1/A2/B1/B2/C (default 300s each). Log -> artifacts/mqtt_timing/downlink_ablation.log
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing}"
LOG="$ART/downlink_ablation.log"
SEC="${ABLATION_SEC:-300}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
mkdir -p "$ART"
# shellcheck disable=SC1090
source "$ENV_FILE"

push_env() {
  local cid="$1"
  local tmp
  tmp=$(mktemp)
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
}

run_tag() {
  local tag="$1"
  shift
  echo "======== $(date -Is) BEGIN $tag ========" | tee -a "$LOG"
  COOLDOWN_SEC=30 bash "$ROOT/prep_phy_rst.sh" "$LOG" || {
    echo "prep failed $tag" | tee -a "$LOG"
    return 1
  }
  push_env "abl-${tag}-$(date +%s)"
  export PROBE ADB BASE ENV_FILE ROOT SEC
  "$@" 2>&1 | tee -a "$LOG" || true
  echo "======== $(date -Is) END $tag ========" | tee -a "$LOG"
  sleep 30
}

run_down_bench() {
  local tag="$1"
  local extra="$2"
  local pl="${3:-64}"
  local count=$((SEC * 1000 / 50 + 50))
  local log
  log=$(mktemp)
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-bench $SEC --mqtt-down-payload $pl --mqtt-cached-mode 0 $extra" >"$log" 2>&1 &
  local pid=$!
  for _ in $(seq 1 120); do
    rg -q 'mqtt_down_bench: ready' "$log" && break
    sleep 0.5
  done
  MQTT_ENV="$ENV_FILE" bash "$ROOT/mqtt_bench_pub.sh" "$pl" 50 "$count" &
  local pub=$!
  wait "$pid" || true
  wait "$pub" 2>/dev/null || true
  rg 'mqtt_down_bench_summary|bringup fail' "$log" || tail -20 "$log"
  rm -f "$log"
}

: >"$LOG"
echo "ablation SEC=$SEC log=$LOG" | tee -a "$LOG"

run_tag "A1_persistent_64" run_down_bench A1 ""

run_tag "A2_disc30_64" bash -c "
  $ADB shell \"export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-disc-cycle $SEC --mqtt-down-disc-segment 30 --mqtt-down-payload 64 --mqtt-cached-mode 0\" 2>&1 &
  pid=\$!
  count=\$((SEC * 1000 / 50 + 50))
  sleep 3
  MQTT_ENV='$ENV_FILE' bash '$ROOT/mqtt_bench_pub.sh' 64 50 \"\$count\" &
  pub=\$!
  wait \"\$pid\" || true
  wait \"\$pub\" 2>/dev/null || true
"

run_tag "B1_spi_pump" bash -c "
  $ADB shell \"export AC658_SPI_QUIET=1; $PROBE $BASE --spi-pump-bench $SEC\"
"

run_tag "B2_xfer256" run_down_bench B2 "--mqtt-down-xfer-only" 256

run_tag "B2_blk256_thr1" run_down_bench B2blk "--mqtt-down-force-blk --mqtt-down-dn-thr 1" 256

run_tag "C_up512" bash -c "
  $ADB shell \"export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-up-bench $SEC --mqtt-up-payload 512\"
"

echo "ABLATION_DONE" | tee -a "$LOG"
