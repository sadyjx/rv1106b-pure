#!/bin/bash
set -eu
export PATH=/usr/bin:/bin
export TZ=Asia/Shanghai
ADB="adb -s 192.168.31.39:5555"
REPO=/home/yjx/rv1106b/rv1106b
ENV=/home/yjx/rv1106b/.secrets/mqtt.env
PROBE=/tmp/probe_mqtt_blk
STRESS=$REPO/tools/ac658_spi_probe/stress
OUT=/tmp/ac658_matrix_logs
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 1"
mkdir -p "$OUT"

gpio_reset() {
  $ADB shell 'echo 42 > /sys/class/gpio/export 2>/dev/null; echo out > /sys/class/gpio/gpio42/direction; echo 0 > /sys/class/gpio/gpio42/value; usleep 12000; echo in > /sys/class/gpio/gpio42/direction' || true
  sleep 2
}

run_probe() {
  tag=$1
  shift
  log="$OUT/${tag}.log"
  try=1
  while [ "$try" -le 2 ]; do
    echo "=== RUN $tag try=$try $(date '+%F %T') ===" | tee "$log"
    if $ADB shell "export TZ=Asia/Shanghai; $PROBE --mqtt-env /tmp/mqtt.env $BASE $*" >>"$log" 2>&1; then
      echo "=== OK $tag ===" | tee -a "$log"
      return 0
    fi
    echo "=== FAIL $tag try=$try ===" | tee -a "$log"
    [ "$try" -eq 1 ] && gpio_reset
    try=$((try + 1))
  done
  return 1
}

run_chunk() {
  tag=$1 file=$2 count=$3 piece=$4
  bash "$STRESS/recv_and_sha.sh" "$count" "$file" "${tag}_recv" "$OUT" &
  rpid=$!
  sleep 2
  run_probe "$tag" --mqtt-run --pub-blk --down-blk --pub-file "/tmp/$(basename "$file")" --pub-count "$count" --pub-piece-ms "$piece"
  wait "$rpid" || true
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
}

run_down() {
  tag=$1 size=$2 interval=$3
  log="$OUT/${tag}.log"
  publog="$OUT/${tag}_pub.log"
  echo "=== DOWN $tag start $(date '+%F %T') ===" | tee "$log"
  $ADB shell "export TZ=Asia/Shanghai; $PROBE --mqtt-env /tmp/mqtt.env $BASE --mqtt-run --down-blk --run-for-sec 75" >>"$log" 2>&1 &
  ppid=$!
  for _ in $(seq 1 90); do grep -q 'mqtt up' "$log" && break; sleep 1; done
  MQTT_ENV="$ENV" bash "$STRESS/pub_down_size.sh" "$size" "$interval" 60 >"$publog" 2>&1 &
  pid=$!
  wait "$ppid" || true
  wait "$pid" || true
  echo "=== DOWN $tag end $(date '+%F %T') ===" | tee -a "$log"
  rg '^down_wall=|^[0-9]+,' "$log" >"$OUT/${tag}_stdout.txt" || true
  python3 "$STRESS/analyze_down.py" "$OUT/${tag}_stdout.txt" | tee "$OUT/${tag}_analysis.txt"
  sent=$(rg -o 'sent=[0-9]+' "$publog" | tail -1 | cut -d= -f2)
  echo "down_pub_sent=${sent:-?} payload_size=$size Bps_approx=$(python3 -c "print(int(${sent:-0})*int($size)//60)")" | tee -a "$OUT/${tag}_analysis.txt"
}

$ADB push "$PROBE" /tmp/probe_mqtt_blk

run_chunk up_50k_p300x3_sha2 /tmp/ac658_50k.bin 3 300
run_chunk up_50k_p100x3 /tmp/ac658_50k.bin 3 100
run_chunk up_200k_p500x3 /tmp/ac658_200k.bin 3 500

run_down down_256_60s 256 0.1
run_down down_480_60s 480 0.1
run_down down_1k_60s 1024 0
run_down down_4k_60s 4096 0
if rg -q 'missing=[1-9]' "$OUT/down_4k_60s_analysis.txt" 2>/dev/null; then
  run_down down_4k_60s_slow 4096 0.05
fi

echo FINISH_MATRIX_DONE $(date '+%F %T') | tee "$OUT/FINISH_DONE.txt"
