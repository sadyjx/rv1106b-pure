#!/bin/bash
set -eu
export PATH=/usr/bin:/bin TZ=Asia/Shanghai
PROBE=/tmp/probe_mqtt_blk
ENV=/home/yjx/rv1106b/.secrets/mqtt.env
STRESS=$(dirname "$0")
OUT=/tmp/ac658_matrix_logs
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 1"
mkdir -p "$OUT"
run_down() {
  tag=$1 size=$2 interval=$3
  log="$OUT/${tag}.log"
  publog="$OUT/${tag}_pub.log"
  echo "DOWN $tag start $(date '+%F %T')" | tee "$log"
  adb shell "export TZ=Asia/Shanghai AC658_SPI_QUIET=1; $PROBE --mqtt-env /tmp/mqtt.env $BASE --mqtt-run --down-blk --run-for-sec 45" >>"$log" 2>&1 &
  ppid=$!
  for _ in $(seq 1 45); do grep -q 'mqtt up' "$log" && break; sleep 1; done
  MQTT_ENV="$ENV" bash "$STRESS/pub_down_size.sh" "$size" "$interval" 30 >"$publog" 2>&1 &
  wait $ppid || true
  wait $! || true
  rg '^down_wall=|^[0-9]+,' "$log" >"$OUT/${tag}_stdout.txt" || true
  python3 "$STRESS/analyze_down.py" "$OUT/${tag}_stdout.txt" | tee "$OUT/${tag}_analysis.txt"
  sent=$(rg -o 'sent=[0-9]+' "$publog" | tail -1 | cut -d= -f2)
  echo "down_pub_sent=${sent:-0} payload_size=$size" | tee -a "$OUT/${tag}_analysis.txt"
}
run_down down_256_30s 256 0.1
run_down down_480_30s 480 0.1
run_down down_1k_30s 1024 0
run_down down_4k_30s 4096 0
echo DOWNS_DONE
