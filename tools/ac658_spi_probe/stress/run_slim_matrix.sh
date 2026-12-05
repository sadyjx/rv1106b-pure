#!/bin/bash
set -eu
export PATH=/usr/bin:/bin
export TZ=Asia/Shanghai
ADB=adb
REPO=/home/yjx/rv1106b/rv1106b
ENV=/home/yjx/rv1106b/.secrets/mqtt.env
PROBE=/tmp/probe_mqtt_blk
STRESS=$REPO/tools/ac658_spi_probe/stress
OUT=/tmp/ac658_matrix_logs
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 1"
mkdir -p "$OUT"
PROBE_COMMIT=$(git -C "$REPO" rev-parse --short HEAD)
echo "probe_commit=$PROBE_COMMIT slim=1" | tee "$OUT/meta_slim.txt"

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
    echo "=== RUN $tag try=$try bj=$(date '+%F %T') ===" | tee "$log"
    if $ADB shell "export TZ=Asia/Shanghai AC658_SPI_QUIET=1; $PROBE --mqtt-env /tmp/mqtt.env $BASE $*" >>"$log" 2>&1; then
      echo "=== OK $tag ===" | tee -a "$log"
      return 0
    fi
    [ "$try" -eq 1 ] && gpio_reset
    try=$((try + 1))
  done
  return 1
}

run_bench() {
  tag=$1
  sz=$2
  n=$3
  run_probe "$tag" --mqtt-run --pub-blk --bench-up-size "$sz" --bench-up-count "$n"
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
}

run_chunk() {
  tag=$1 file=$2 piece=$3
  bash "$STRESS/recv_and_sha.sh" 1 "$file" "${tag}" "$OUT" &
  rpid=$!
  sleep 2
  run_probe "$tag" --mqtt-run --pub-blk --down-blk --pub-file "/tmp/$(basename "$file")" --pub-count 1 --pub-piece-ms "$piece" --pub-interval-ms 2000
  wait "$rpid" || true
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
}

run_down() {
  tag=$1 size=$2 interval=$3
  dur=30
  log="$OUT/${tag}.log"
  publog="$OUT/${tag}_pub.log"
  echo "=== DOWN $tag start bj=$(date '+%F %T') ===" | tee "$log"
  $ADB shell "export TZ=Asia/Shanghai AC658_SPI_QUIET=1; $PROBE --mqtt-env /tmp/mqtt.env $BASE --mqtt-run --down-blk --run-for-sec 45" >>"$log" 2>&1 &
  ppid=$!
  for _ in $(seq 1 60); do grep -q 'mqtt up' "$log" && break; sleep 1; done
  MQTT_ENV="$ENV" bash "$STRESS/pub_down_size.sh" "$size" "$interval" "$dur" >"$publog" 2>&1 &
  pid=$!
  wait "$ppid" || true
  wait "$pid" || true
  echo "=== DOWN $tag end bj=$(date '+%F %T') ===" | tee -a "$log"
  rg '^down_wall=|^[0-9]+,' "$log" >"$OUT/${tag}_stdout.txt" || true
  python3 "$STRESS/analyze_down.py" "$OUT/${tag}_stdout.txt" | tee "$OUT/${tag}_analysis.txt"
  sent=$(rg -o 'sent=[0-9]+' "$publog" | tail -1 | cut -d= -f2)
  echo "down_pub_sent=${sent:-0} payload_size=$size dur=${dur}" | tee -a "$OUT/${tag}_analysis.txt"
}

wsec=$(date +%s)
$ADB shell "date -s @$wsec" >/dev/null || true

make -C "$REPO/tools/ac658_spi_probe" OUT="$PROBE" -j"$(nproc)"
$ADB push "$PROBE" /tmp/probe_mqtt_blk
$ADB push "$ENV" /tmp/mqtt.env
$ADB shell 'chmod 600 /tmp/mqtt.env; chmod 755 /tmp/probe_mqtt_blk'
test -f /tmp/ac658_50k.bin || dd if=/dev/urandom of=/tmp/ac658_50k.bin bs=1024 count=50 2>/dev/null
test -f /tmp/ac658_200k.bin || dd if=/dev/urandom of=/tmp/ac658_200k.bin bs=1024 count=200 2>/dev/null
$ADB push /tmp/ac658_50k.bin /tmp/ac658_50k.bin
$ADB push /tmp/ac658_200k.bin /tmp/ac658_200k.bin

run_bench up_whole_4000x5 4000 5
run_chunk up_50k_p300x1 /tmp/ac658_50k.bin 300
run_chunk up_200k_p500x1 /tmp/ac658_200k.bin 500
run_down down_256_30s 256 0.1
run_down down_480_30s 480 0.1
run_down down_1k_30s 1024 0
run_down down_4k_30s 4096 0

echo SLIM_DONE bj=$(date '+%F %T') | tee "$OUT/SLIM_DONE.txt"
