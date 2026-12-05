#!/bin/bash
set -euo pipefail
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
  local tag="$1"
  shift
  local log="$OUT/${tag}.log"
  local try=1
  while [ "$try" -le 2 ]; do
    echo "=== RUN $tag try=$try $(date '+%F %T') ===" | tee "$log"
    if $ADB shell "export TZ=Asia/Shanghai; $PROBE --mqtt-env /tmp/mqtt.env $BASE $*" >>"$log" 2>&1; then
      echo "=== OK $tag ===" | tee -a "$log"
      return 0
    fi
    echo "=== FAIL $tag try=$try ===" | tee -a "$log"
    [ "$try" -eq 1 ] && { echo gpio42_reset_retry | tee -a "$log"; gpio_reset; }
    try=$((try + 1))
  done
  return 1
}

recv_and_sha() {
  local tag="$1" files="$2" srcfile="$3"
  local sz msg_count recv="/tmp/recv_${tag}.bin"
  sz=$(wc -c <"$srcfile")
  msg_count=$((files * (sz + 3999) / 4000))
  MQTT_SUB_WAIT=900 MQTT_ENV="$ENV" bash "$STRESS/recv_img.sh" "$msg_count" "$recv" | tee "$OUT/${tag}_recv.txt"
  python3 -c "
import sys,hashlib
p=open(sys.argv[1],'rb').read()
src=open(sys.argv[2],'rb').read()
sz=len(src)
src_h=hashlib.sha256(src).hexdigest()
n=len(p)//sz
ok=(len(p)==sz*int(sys.argv[3])) and all(hashlib.sha256(p[i*sz:(i+1)*sz]).hexdigest()==src_h for i in range(n))
print('bytes',len(p),'parts',n,'match_src',ok,'src_sha256',src_h)
" "$recv" "$srcfile" "$files" | tee "$OUT/${tag}_sha_parts.txt"
}

run_chunk() {
  local tag="$1" file="$2" count="$3" piece="$4"
  MQTT_SUB_WAIT=900 MQTT_ENV="$ENV" bash "$STRESS/recv_img.sh" "$count" "/tmp/recv_${tag}.bin" &
  local rpid=$!
  sleep 2
  run_probe "$tag" --mqtt-run --pub-blk --down-blk --pub-file "/tmp/$(basename "$file")" --pub-count "$count" --pub-piece-ms "$piece"
  wait "$rpid" || true
  python3 "$STRESS/analyze_up.py" "$OUT/${tag}.log" | tee "$OUT/${tag}_analysis.txt"
  recv_and_sha "$tag" "$count" "$file"
}

# 修正：MQTT 每 4000B 一片是一条消息，拼回整文件再 SHA

run_down() {
  local tag="$1" size="$2" interval="$3"
  local log="$OUT/${tag}.log"
  local publog="$OUT/${tag}_pub.log"
  echo "=== DOWN $tag start $(date '+%F %T') ===" | tee "$log"
  $ADB shell "export TZ=Asia/Shanghai; $PROBE --mqtt-env /tmp/mqtt.env $BASE --mqtt-run --down-blk --run-for-sec 75" >>"$log" 2>&1 &
  local ppid=$!
  for _ in $(seq 1 90); do grep -q 'mqtt up' "$log" && break; sleep 1; done
  MQTT_ENV="$ENV" bash "$STRESS/pub_down_size.sh" "$size" "$interval" 60 >"$publog" 2>&1 &
  local pid=$!
  wait "$ppid" || true
  wait "$pid" || true
  echo "=== DOWN $tag end $(date '+%F %T') ===" | tee -a "$log"
  rg '^down_wall=|^[0-9]+,' "$log" >"$OUT/${tag}_stdout.txt" || true
  python3 "$STRESS/analyze_down.py" "$OUT/${tag}_stdout.txt" | tee "$OUT/${tag}_analysis.txt"
  sent=$(rg -o 'sent=[0-9]+' "$publog" | tail -1 | cut -d= -f2)
  echo "down_pub_sent=${sent:-?} payload_size=$size" | tee -a "$OUT/${tag}_analysis.txt"
}

$ADB push "$PROBE" /tmp/probe_mqtt_blk

if [ -f "$OUT/up_50k_p300x3.log" ] && rg -q 'pub ok bytes=51200' "$OUT/up_50k_p300x3.log"; then
  python3 "$STRESS/analyze_up.py" "$OUT/up_50k_p300x3.log" | tee "$OUT/up_50k_p300x3_analysis.txt"
else
  run_chunk up_50k_p300x3 /tmp/ac658_50k.bin 3 300
fi
if ! rg -q 'match_src True' "$OUT/up_50k_p300x3_sha_parts.txt" 2>/dev/null; then
  run_chunk up_50k_p300x3_sha /tmp/ac658_50k.bin 3 300
fi
run_chunk up_50k_p100x3 /tmp/ac658_50k.bin 3 100
run_chunk up_200k_p500x3 /tmp/ac658_200k.bin 3 500

run_down down_256_60s 256 0.1
run_down down_480_60s 480 0.1
run_down down_1k_60s 1024 0
run_down down_4k_60s 4096 0
if rg -q 'missing=[1-9]' "$OUT/down_4k_60s_analysis.txt" 2>/dev/null; then
  run_down down_4k_60s_slow 4096 0.05
fi

echo "RESUME_DONE $(date '+%F %T')" | tee "$OUT/RESUME_DONE.txt"
