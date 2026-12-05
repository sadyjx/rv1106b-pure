#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
IMG="${IMG:-/tmp/cap_50k.jpg}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
LOGDIR="${ROOT}/../artifacts/mqtt_timing"
mkdir -p "$LOGDIR"
LOG="$LOGDIR/downlink_mix_run.log"
: >"$LOG"

run_lat() {
  local v="$1" n="$2"
  echo "==== latency $v x$n ====" | tee -a "$LOG"
  for i in $(seq 1 "$n"); do
    $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --tcp-http-latency $v --tcp-http-upload-img $IMG" 2>&1 | tee -a "$LOG" | rg 'tcp_http_latency|rx_timing'
  done
}

run_down() {
  local sz="$1" sec="$2" cached="$3" tag="$4"
  echo "==== down sz=$sz cached=$cached ====" | tee -a "$LOG"
  MQTT_ENV="$ENV_FILE" bash "$(dirname "$0")/mqtt_bench_pub.sh" "$sz" 100 "$((sec*10))" &
  PID=$!
  sleep 0.5
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-down-bench $sec --mqtt-down-payload $sz --mqtt-cached-mode $cached" 2>&1 | tee -a "$LOG" | rg 'mqtt_down_bench_summary|fail'
  wait "$PID" || true
}

run_mix() {
  local cached="$1" n="$2"
  echo "==== mix cached=$cached x$n ====" | tee -a "$LOG"
  $ADB push "$ENV_FILE" /tmp/mqtt.env >/dev/null
  for i in $(seq 1 "$n"); do
    MQTT_ENV="$ENV_FILE" bash "$(dirname "$0")/mqtt_bench_pub.sh" 64 100 35 &
    PID=$!
    sleep 0.3
    $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-tcp-mix-img $IMG --mqtt-cached-mode $cached" 2>&1 | tee -a "$LOG" | rg 'mqtt_tcp_mix_summary|tcp_http_timing|rx_timing|exit_ok'
    wait "$PID" || true
    sleep 2
  done
}

$ADB push "$PROBE" /tmp/probe_mqtt_blk >/dev/null
run_lat head 5
run_lat get 5
run_lat post1k 5
run_lat post16k 5
run_lat upload 5
run_down 64 15 0 small_urc
run_down 1024 15 0 kb1_urc
run_down 4096 15 0 kb4_urc
run_mix 0 5
run_mix 1 5
