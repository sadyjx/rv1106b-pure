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
PROBE_COMMIT=$(git -C "$REPO" rev-parse --short HEAD)
mkdir -p "$OUT"
echo "probe_commit=$PROBE_COMMIT" | tee "$OUT/meta.txt"

gpio_reset() {
  $ADB shell 'echo 42 > /sys/class/gpio/export 2>/dev/null; echo out > /sys/class/gpio/gpio42/direction; echo 0 > /sys/class/gpio/gpio42/value; usleep 12000; echo in > /sys/class/gpio/gpio42/direction' || true
  sleep 2
}

sync_time() {
  local wsec bsec
  wsec=$(date +%s)
  $ADB shell "date -s @$wsec" >/dev/null
  bsec=$($ADB shell 'date +%s' | tr -d '\r')
  {
    echo "worker_bj=$(date '+%F %T %z')"
    echo "board_utc=$($ADB shell 'date -u' | tr -d '\r')"
    echo "delta_sec=$((wsec - bsec))"
  } | tee "$OUT/time_sync.txt"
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
    echo "=== FAIL $tag try=$try gpio_retry=$([ "$try" -eq 1 ] && echo 1 || echo 0) ===" | tee -a "$log"
    [ "$try" -eq 1 ] && gpio_reset
    try=$((try + 1))
  done
  return 1
}

run_bench() {
  tag=$1
  sz=$2
  run_probe "$tag" --mqtt-run --pub-blk --bench-up-size "$sz" --bench-up-count 30
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
}

run_chunk() {
  tag=$1 file=$2 count=$3 piece=$4
  bash "$STRESS/recv_and_sha.sh" "$count" "$file" "${tag}_recv" "$OUT" &
  rpid=$!
  sleep 3
  run_probe "$tag" --mqtt-run --pub-blk --down-blk --pub-file "/tmp/$(basename "$file")" --pub-count "$count" --pub-piece-ms "$piece" --pub-interval-ms 2000
  wait "$rpid" || true
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
}

run_down() {
  tag=$1 size=$2 interval=$3
  log="$OUT/${tag}.log"
  publog="$OUT/${tag}_pub.log"
  echo "=== DOWN $tag start bj=$(date '+%F %T') ===" | tee "$log"
  $ADB shell "export TZ=Asia/Shanghai AC658_SPI_QUIET=1; $PROBE --mqtt-env /tmp/mqtt.env $BASE --mqtt-run --down-blk --run-for-sec 75" >>"$log" 2>&1 &
  ppid=$!
  for _ in $(seq 1 120); do grep -q 'mqtt up' "$log" && break; sleep 1; done
  MQTT_ENV="$ENV" bash "$STRESS/pub_down_size.sh" "$size" "$interval" 60 >"$publog" 2>&1 &
  pid=$!
  wait "$ppid" || true
  wait "$pid" || true
  echo "=== DOWN $tag end bj=$(date '+%F %T') ===" | tee -a "$log"
  rg '^down_wall=|^[0-9]+,' "$log" >"$OUT/${tag}_stdout.txt" || true
  python3 "$STRESS/analyze_down.py" "$OUT/${tag}_stdout.txt" | tee "$OUT/${tag}_analysis.txt"
  sent=$(rg -o 'sent=[0-9]+' "$publog" | tail -1 | cut -d= -f2)
  echo "down_pub_sent=${sent:-0} payload_size=$size" | tee -a "$OUT/${tag}_analysis.txt"
}

need_run() {
  tag=$1
  [ ! -f "$OUT/${tag}_analysis.txt" ] && return 0
  rg -q 'pubs=|count=' "$OUT/${tag}_analysis.txt" 2>/dev/null && return 1
  return 0
}

make -C "$REPO/tools/ac658_spi_probe" OUT="$PROBE" -j"$(nproc)"
$ADB push "$PROBE" /tmp/probe_mqtt_blk
$ADB push "$ENV" /tmp/mqtt.env
$ADB shell 'chmod 600 /tmp/mqtt.env; chmod 755 /tmp/probe_mqtt_blk'
dd if=/dev/urandom of=/tmp/ac658_50k.bin bs=1024 count=50 2>/dev/null
dd if=/dev/urandom of=/tmp/ac658_200k.bin bs=1024 count=200 2>/dev/null
sha256sum /tmp/ac658_50k.bin /tmp/ac658_200k.bin | tee "$OUT/uplink_sha_src.txt"
$ADB push /tmp/ac658_50k.bin /tmp/ac658_50k.bin
$ADB push /tmp/ac658_200k.bin /tmp/ac658_200k.bin

sync_time

for SZ in 1024 2048 4000; do
  t="up_whole_${SZ}x30"
  need_run "$t" && run_bench "$t" "$SZ" || echo "skip $t"
done

need_run up_50k_p300x3 && run_chunk up_50k_p300x3 /tmp/ac658_50k.bin 3 300 || echo skip up_50k_p300x3
need_run up_50k_p100x3 && run_chunk up_50k_p100x3 /tmp/ac658_50k.bin 3 100 || echo skip up_50k_p100x3
need_run up_200k_p500x3 && run_chunk up_200k_p500x3 /tmp/ac658_200k.bin 3 500 || echo skip up_200k_p500x3

for row in "down_256_60s 256 0.1" "down_480_60s 480 0.1" "down_1k_60s 1024 0" "down_4k_60s 4096 0"; do
  set -- $row
  need_run "$1" && run_down "$1" "$2" "$3" || echo "skip $1"
done
if [ -f "$OUT/down_4k_60s_analysis.txt" ] && rg -q 'missing=[1-9]' "$OUT/down_4k_60s_analysis.txt" 2>/dev/null; then
  need_run down_4k_60s_slow && run_down down_4k_60s_slow 4096 0.05
fi

python3 "$STRESS/summarize_matrix.py" "$OUT" | tee "$OUT/SUMMARY_CN.txt"
echo MATRIX_DONE bj=$(date '+%F %T') | tee "$OUT/MATRIX_DONE.txt"
