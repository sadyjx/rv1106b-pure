#!/usr/bin/env bash
# Overnight Combo A (1KB up + 256B down) + scheduled MQTT+TCP stress until Beijing end time.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing/overnight_20261013}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
ADB="${ADB:-adb}"
ENV_FILE="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
IMG_HOST="${IMG_HOST:-/home/yjx/rv1106b/artifacts/mqtt_timing/cap_50k.jpg}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
WIN_SEC="${WIN_SEC:-2700}"
DOWN_PL=256
DOWN_IV=80
UP_PL=1024
END_BJ="${END_BJ:-2026-10-14 07:50:00}"
TCP_MID_BJ="${TCP_MID_BJ:-2026-10-14 02:30:00}"
TCP_END_BJ="${TCP_END_BJ:-2026-10-14 07:15:00}"
STATUS_MD="$ART/STATUS.md"
RUN_LOG="$ART/overnight.log"
COUNTERS="$ART/counters.env"

mkdir -p "$ART"
exec > >(tee -a "$RUN_LOG") 2>&1

end_epoch() { TZ=Asia/Shanghai date -d "$END_BJ" +%s; }
now_epoch() { date +%s; }
now_bj() { TZ=Asia/Shanghai date '+%Y-%m-%d %H:%M:%S'; }

init_counters() {
  if [[ -f "$COUNTERS" ]]; then
    # shellcheck disable=SC1090
    source "$COUNTERS"
    return
  fi
  WINDOWS_OK=0
  WINDOWS_FAIL=0
  TCP_OK=0
  TCP_FAIL=0
  RECOVERIES=0
  SUM_LOSS_GAPS=0
  SUM_RX_DROP=0
  SUM_BLK_DN_CRC=0
  SUM_RETRIES=0
  SUM_CME=0
  SUM_UP_OK=0
  SUM_DOWN_RX=0
  INCIDENTS=""
  save_counters
}

save_counters() {
  cat >"$COUNTERS" <<EOF
WINDOWS_OK=$WINDOWS_OK
WINDOWS_FAIL=$WINDOWS_FAIL
TCP_OK=$TCP_OK
TCP_FAIL=$TCP_FAIL
RECOVERIES=$RECOVERIES
SUM_LOSS_GAPS=$SUM_LOSS_GAPS
SUM_RX_DROP=$SUM_RX_DROP
SUM_BLK_DN_CRC=$SUM_BLK_DN_CRC
SUM_RETRIES=$SUM_RETRIES
SUM_CME=$SUM_CME
SUM_UP_OK=$SUM_UP_OK
SUM_DOWN_RX=$SUM_DOWN_RX
INCIDENTS='$INCIDENTS'
EOF
}

write_status() {
  local note="${1:-}"
  {
    echo "# Overnight MQTT Combo A — live status"
    echo ""
    echo "- Updated (Beijing): $(now_bj)"
    echo "- End target: $END_BJ"
    echo "- Probe: \`$PROBE\` fw gate \`0x56FB2EC5\`"
    echo "- Window: ${WIN_SEC}s (~$((WIN_SEC / 60)) min), up=${UP_PL}B down=${DOWN_PL}B"
    echo ""
    echo "## Cumulative"
    echo "| metric | value |"
    echo "|--------|-------|"
    echo "| windows ok / fail | $WINDOWS_OK / $WINDOWS_FAIL |"
    echo "| tcp cycles ok / fail | $TCP_OK / $TCP_FAIL |"
    echo "| recoveries | $RECOVERIES |"
    echo "| sum down_rx | $SUM_DOWN_RX |"
    echo "| sum up_ok | $SUM_UP_OK |"
    echo "| sum loss_gaps | $SUM_LOSS_GAPS |"
    echo "| sum delta_rx_drop | $SUM_RX_DROP |"
    echo "| sum blk_dn_crc | $SUM_BLK_DN_CRC |"
    echo "| sum retries | $SUM_RETRIES |"
    echo "| sum CME lines | $SUM_CME |"
    echo ""
    if [[ -n "$INCIDENTS" ]]; then
      echo "## Incidents"
      echo "$INCIDENTS"
      echo ""
    fi
    if [[ -n "$note" ]]; then
      echo "## Last note"
      echo "$note"
      echo ""
    fi
  } >"$STATUS_MD"
}

push_probe() {
  $ADB push "$PROBE" /tmp/probe_mqtt_blk >/dev/null || return 1
  $ADB shell "chmod +x /tmp/probe_mqtt_blk" >/dev/null 2>&1 || true
}

v2_snapshot() {
  local tag="$1"
  local out="$ART/snap_${tag}_$(date +%H%M%S).txt"
  $ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 | tee "$out"
  local line
  line=$(rg -o 'fw=0x[0-9A-Fa-f]+|rx_drop=[0-9]+|peak.*|rx_cap=[0-9]+' "$out" | tr '\n' ' ' || true)
  echo "SNAP $tag $(now_bj) $line"
}

gate_fw() {
  local st
  st=$($ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 || true)
  echo "$st" | rg -q 'fw=0x56FB2EC5' || return 2
  echo "$st" | rg -q 'rx_cap=8192' || return 2
  return 0
}

recovery_mqtt() {
  echo "RECOVERY $(now_bj): re-push probe + prep_phy_rst + gate"
  push_probe || return 1
  COOLDOWN_SEC=20 bash "$ROOT/prep_phy_rst.sh" "$RUN_LOG" || return 1
  RECOVERIES=$((RECOVERIES + 1))
  save_counters
  gate_fw || return 2
  return 0
}

watch_hard_fail() {
  local plog="$1" pid="$2"
  local cme=0
  while sleep 3; do
    if ! kill -0 "$pid" 2>/dev/null; then
      return 0
    fi
    if rg -q 'mqtt_updown_combo: up_fail|abort_reason=loss_gap|abort_reason=blk_dn_crc|abort_reason=up_fail' "$plog" 2>/dev/null; then
      echo "HARD_FAIL: combo abort in log"
      kill "$pid" 2>/dev/null || true
      return 1
    fi
    cme=$(rg -c 'CME ERROR' "$plog" 2>/dev/null || echo 0)
    if [[ "$cme" -ge 5 ]]; then
      echo "HARD_FAIL: CME storm count=$cme"
      kill "$pid" 2>/dev/null || true
      return 1
    fi
    if rg -q 'blk_dn_crc=[1-9]' "$plog" 2>/dev/null; then
      echo "HARD_FAIL: blk_dn_crc"
      kill "$pid" 2>/dev/null || true
      return 1
    fi
  done
}

accumulate_combo_log() {
  local plog="$1"
  local sum_line
  sum_line=$(rg 'mqtt_updown_combo_summary' "$plog" | tail -1 || true)
  [[ -z "$sum_line" ]] && return 1
  local drx dlg drop blk ret upok
  drx=$(echo "$sum_line" | rg -o 'down_rx=[0-9]+' | tail -1 | cut -d= -f2)
  dlg=$(echo "$sum_line" | rg -o 'down_loss_gaps=[0-9]+' | tail -1 | cut -d= -f2)
  drop=$(echo "$sum_line" | rg -o 'delta_rx_drop=-?[0-9]+' | tail -1 | cut -d= -f2)
  blk=$(echo "$sum_line" | rg -o 'blk_dn_crc=[0-9]+' | tail -1 | cut -d= -f2)
  ret=$(echo "$sum_line" | rg -o 'retries=[0-9]+' | tail -1 | cut -d= -f2)
  upok=$(echo "$sum_line" | rg -o 'up_ok=[0-9]+' | tail -1 | cut -d= -f2)
  SUM_DOWN_RX=$((SUM_DOWN_RX + ${drx:-0}))
  SUM_LOSS_GAPS=$((SUM_LOSS_GAPS + ${dlg:-0}))
  SUM_RX_DROP=$((SUM_RX_DROP + ${drop:-0}))
  SUM_BLK_DN_CRC=$((SUM_BLK_DN_CRC + ${blk:-0}))
  SUM_RETRIES=$((SUM_RETRIES + ${ret:-0}))
  SUM_UP_OK=$((SUM_UP_OK + ${upok:-0}))
  SUM_CME=$((SUM_CME + $(rg -c 'CME ERROR' "$plog" 2>/dev/null || echo 0)))
  save_counters
  echo "$sum_line"
}

run_combo_window() {
  local n="$1"
  local tag="w$(printf '%03d' "$n")"
  local rd="$ART/$tag"
  mkdir -p "$rd"
  local cnt plog
  cnt=$(python3 -c "print(max(1,int($WIN_SEC*1000/$DOWN_IV)))")
  plog="$rd/probe.log"
  echo "======== WINDOW $tag $(now_bj) sec=$WIN_SEC ========"
  push_probe || { echo "FAIL push probe"; return 5; }
  local tmp cid
  tmp=$(mktemp)
  cid="ov-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  export PUB_SEQ_LOG="$rd/pub_seq.log"
  $ADB shell "rm -f /tmp/host_raw.bin /tmp/host_seq.log; export AC658_SPI_QUIET=1 AC658_DOWN_RAW_LOG=/tmp/host_raw.bin AC658_DOWN_SEQ_LOG=/tmp/host_seq.log; $PROBE $BASE --mqtt-env /tmp/mqtt.env --mqtt-updown-combo $WIN_SEC --mqtt-up-payload $UP_PL --mqtt-down-payload $DOWN_PL --pub-piece-ms 1" >"$plog" 2>&1 &
  local pid=$!
  watch_hard_fail "$plog" "$pid" &
  local wid=$!
  for _ in $(seq 1 60); do
    rg -q 'mqtt_updown_combo: ready' "$plog" && break
    sleep 0.5
  done
  if ! rg -q 'mqtt_updown_combo: ready' "$plog"; then
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    kill "$wid" 2>/dev/null || true
    echo "FAIL not ready tag=$tag"
    rg 'not found|error|fail' "$plog" | tail -5 || true
    return 3
  fi
  MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$PUB_SEQ_LOG" bash "$ROOT/mqtt_bench_pub_log.sh" "$DOWN_PL" "$DOWN_IV" "$cnt" &
  local pub=$!
  wait "$pid" || true
  local prc=$?
  wait "$pub" 2>/dev/null || true
  kill "$wid" 2>/dev/null || true
  wait "$wid" 2>/dev/null || true
  $ADB pull /tmp/host_raw.bin "$rd/host_raw.bin" >/dev/null 2>&1 || true
  $ADB pull /tmp/host_seq.log "$rd/host_seq.log" >/dev/null 2>&1 || true
  python3 "$ROOT/analyze_down_loss.py" "$rd" >>"$rd/analysis.txt" 2>&1 || true
  unset PUB_SEQ_LOG
  local ok=1
  if [[ $prc -ne 0 ]]; then ok=0; fi
  if rg -q 'down_loss_gaps=[1-9]|up_fail=[1-9]|blk_dn_crc=[1-9]|abort=1' "$plog" 2>/dev/null; then ok=0; fi
  if [[ $ok -eq 1 ]]; then
    WINDOWS_OK=$((WINDOWS_OK + 1))
    accumulate_combo_log "$plog" | tee "$rd/summary.txt"
  else
    WINDOWS_FAIL=$((WINDOWS_FAIL + 1))
    local inc="[$tag $(now_bj)] fail prc=$prc; see $plog"
    INCIDENTS="${INCIDENTS}${inc}"$'\n'
    rg 'mqtt_updown_combo_summary|up_fail|CME ERROR|abort' "$plog" | tail -20 | tee "$rd/incident_tail.txt" || true
    accumulate_combo_log "$plog" || true
    recovery_mqtt || true
  fi
  save_counters
  v2_snapshot "$tag" | tee -a "$ART/snapshots.log"
  write_status "window $tag ok=$ok prc=$prc"
  return $([[ $ok -eq 1 ]] && echo 0 || echo 4)
}

run_tcp_cycle() {
  local tag="$1"
  local rd="$ART/tcp_${tag}"
  mkdir -p "$rd"
  local PRE_SEC=12 POST_SEC=45 cnt plog pause
  cnt=$(python3 -c "print(max(1,int(($PRE_SEC+$POST_SEC+25)*1000/$DOWN_IV)))")
  plog="$rd/probe.log"
  pause="$rd/tcp_pause"
  rm -f "$pause"
  echo "======== TCP_CYCLE $tag $(now_bj) ========"
  push_probe || { echo "FAIL push probe tcp"; return 5; }
  COOLDOWN_SEC=20 bash "$ROOT/prep_phy_rst.sh" "$RUN_LOG" || true
  local tmp cid
  tmp=$(mktemp)
  cid="ov-tcp-${tag}-$(date +%s)"
  grep -v '^MQTT_CLIENT_ID=' "$ENV_FILE" >"$tmp" || true
  echo "MQTT_CLIENT_ID=$cid" >>"$tmp"
  $ADB push "$tmp" /tmp/mqtt.env >/dev/null
  rm -f "$tmp"
  $ADB push "$IMG_HOST" /tmp/cap_50k.jpg >/dev/null
  PUB_PAUSE_FILE="$pause" MQTT_ENV="$ENV_FILE" PUB_SEQ_LOG="$rd/pub_seq.log" bash "$ROOT/mqtt_bench_pub_log.sh" "$DOWN_PL" "$DOWN_IV" "$cnt" &
  local pub=$!
  sleep 0.4
  local prc=0
  $ADB shell "export AC658_SPI_QUIET=1 AC658_TCP_STRICT_URC=1; $PROBE $BASE --mqtt-env /tmp/mqtt.env --tcp-http-upload-img /tmp/cap_50k.jpg --mqtt-tcp-stress $POST_SEC --mqtt-tcp-stress-pre $PRE_SEC --mqtt-down-payload $DOWN_PL --mqtt-up-payload 1024 --mqtt-cached-mode 1" 2>&1 | tee "$plog" | while IFS= read -r line; do
    [[ "$line" == *TCP_WINDOW_BEGIN* ]] && touch "$pause"
    [[ "$line" == *TCP_WINDOW_END* ]] && rm -f "$pause"
  done
  prc=${PIPESTATUS[0]}
  rm -f "$pause"
  wait "$pub" 2>/dev/null || true
  rg 'mqtt_tcp_stress_summary|tcp_http_timing|CME ERROR|fail urc' "$plog" | tee "$rd/summary.txt"
  SUM_CME=$((SUM_CME + $(rg -c 'CME ERROR' "$plog" 2>/dev/null || echo 0)))
  local ok=1
  [[ $prc -ne 0 ]] && ok=0
  if ! rg -q 'mqtt_tcp_stress_summary|tcp_http_timing' "$plog" 2>/dev/null; then ok=0; fi
  if rg -q 'abort before tcp|up_fail|urc_in_stream=[1-9]|fail urc|tcp_http_exit_code=[^0]|not found' "$plog" 2>/dev/null; then ok=0; fi
  if [[ $ok -eq 1 ]]; then TCP_OK=$((TCP_OK + 1)); else
    TCP_FAIL=$((TCP_FAIL + 1))
    INCIDENTS="${INCIDENTS}[tcp_${tag} $(now_bj)] fail prc=$prc"$'\n'
    recovery_mqtt || true
  fi
  save_counters
  v2_snapshot "tcp_${tag}" | tee -a "$ART/snapshots.log"
  write_status "tcp $tag ok=$ok"
}

main() {
  init_counters
  echo "OVERNIGHT_START $(now_bj) ART=$ART END=$END_BJ WIN_SEC=$WIN_SEC"
  write_status "starting"
  if ! strings "$PROBE" 2>/dev/null | rg -q 'mqtt_tcp_stress'; then
    echo "WARN: probe may be old; expected b720d12 build"
  fi
  push_probe || { write_status "push probe failed"; exit 2; }
  gate_fw || recovery_mqtt || { write_status "gate failed"; exit 2; }
  v2_snapshot "start" | tee -a "$ART/snapshots.log"

  local end mid tcp_end n=0
  end=$(end_epoch)
  mid=$(TZ=Asia/Shanghai date -d "$TCP_MID_BJ" +%s)
  tcp_end=$(TZ=Asia/Shanghai date -d "$TCP_END_BJ" +%s)
  local did_mid=0 did_tcp_end=0
  local start_ts
  start_ts=$(now_epoch)

  while [[ $(now_epoch) -lt $end ]]; do
    n=$((n + 1))
    local now
    now=$(now_epoch)
    if [[ $did_mid -eq 0 && $now -ge $mid ]]; then
      run_tcp_cycle "midnight" || true
      did_mid=1
    fi
    if [[ $(now_epoch) -ge $end ]]; then break; fi
    # leave ~25 min for final tcp + cooldown before 07:50
    if [[ $did_tcp_end -eq 0 && $(now_epoch) -ge $tcp_end ]]; then
      run_tcp_cycle "prenew" || true
      did_tcp_end=1
      if [[ $(now_epoch) -ge $end ]]; then break; fi
    fi
    local remain=$((end - $(now_epoch)))
    if [[ $remain -lt $((WIN_SEC + 600)) && $did_tcp_end -eq 1 ]]; then
      echo "SKIP window: only ${remain}s left after final tcp"
      break
    fi
    run_combo_window "$n"
    local rc=$?
    if [[ $rc -eq 3 || $rc -eq 5 ]]; then
      echo "STOP: window not ready rc=$rc (no empty-window burst)"
      write_status "stopped not-ready rc=$rc"
      break
    fi
    sleep 12
  done

  if [[ $did_mid -eq 0 ]]; then run_tcp_cycle "midnight_late" || true; fi
  if [[ $did_tcp_end -eq 0 ]]; then run_tcp_cycle "final" || true; fi

  local hours
  hours=$(python3 -c "print(round(($(now_epoch)-$start_ts)/3600.0,2))")
  {
    echo ""
    echo "## FINAL $(now_bj)"
    echo "- elapsed_hours: $hours"
    echo "- windows ok/fail: $WINDOWS_OK / $WINDOWS_FAIL"
    echo "- tcp ok/fail: $TCP_OK / $TCP_FAIL"
    echo "- recoveries: $RECOVERIES"
    echo "- sum up_ok / down_rx: $SUM_UP_OK / $SUM_DOWN_RX"
    echo "- sum loss_gaps / delta_rx_drop / blk_dn_crc / retries / CME: $SUM_LOSS_GAPS / $SUM_RX_DROP / $SUM_BLK_DN_CRC / $SUM_RETRIES / $SUM_CME"
  } >>"$STATUS_MD"
  echo "OVERNIGHT_DONE $(now_bj)"
}

main "$@"
