#!/usr/bin/env bash
# A) Collect 5 valid mqtt_down_bench_summary per payload (64/256/1024/4096).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-/home/yjx/rv1106b/artifacts/mqtt_timing/mqtt_down_fill_5x4.log}"
# Override: OUT=/path/to.log bash mqtt_down_fill_5x4.sh
NEED="${1:-5}"
MAX_TRY="${2:-25}"
mkdir -p "$(dirname "$OUT")"
if [[ "${FILL_APPEND:-0}" != 1 ]]; then
  : >"$OUT"
fi
COOLDOWN_SEC=30
export MQTT_ENV="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"

run_bench() {
  local pl="$1" sec="$2" iv="$3" cnt="$4" attempt="$5" idx="$6"
  export AC658_MQTT_CLIENT_ID="pt-${pl}-r${idx}-a${attempt}-$(date +%s)"
  echo "=== $(date -Is) payload=$pl valid_idx=$idx attempt=$attempt client=$AC658_MQTT_CLIENT_ID ===" | tee -a "$OUT"
  if ! COOLDOWN_SEC=30 bash "$ROOT/prep_phy_rst.sh" "$OUT"; then
    echo "prep_phy_rst failed payload=$pl attempt=$attempt" | tee -a "$OUT"
    return 0
  fi
  MQTT_ENV="$MQTT_ENV" bash "$ROOT/mqtt_down_host.sh" "$pl" "$sec" "$iv" "$cnt" 2>&1 | tee -a "$OUT" || true
}

count_valid() {
  local pl="$1"
  rg "mqtt_down_bench_summary sec=.* payload=${pl} " "$OUT" 2>/dev/null | wc -l || true
}

PAYLOAD_MATRIX=(
  "64 12 50 280"
  "256 12 50 280"
  "1024 12 80 180"
  "4096 12 200 55"
)
for row in "${PAYLOAD_MATRIX[@]}"; do
  read -r pl sec iv cnt <<<"$row"
  [[ -z "$pl" ]] && continue
  if [[ "$(count_valid "$pl")" -ge "$NEED" ]]; then
    echo "skip payload=$pl already have $(count_valid "$pl")/$NEED valid" | tee -a "$OUT"
    continue
  fi
  idx=1
  attempt=0
  while [[ "$idx" -le "$NEED" ]] && [[ "$attempt" -lt "$MAX_TRY" ]]; do
    attempt=$((attempt + 1))
    before=$(count_valid "$pl")
    run_bench "$pl" "$sec" "$iv" "$cnt" "$attempt" "$idx"
    after=$(count_valid "$pl")
    if [[ "$after" -gt "$before" ]]; then
      idx=$((idx + 1))
    else
      echo "payload=$pl attempt=$attempt: no new valid summary (valid=$after)" | tee -a "$OUT"
    fi
  done
  if [[ "$idx" -le "$NEED" ]]; then
    echo "WARN payload=$pl only got $((idx - 1))/$NEED valid after $attempt attempts" | tee -a "$OUT"
  fi
done
echo "fill_5x4 done -> $OUT"
