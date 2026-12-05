#!/usr/bin/env bash
# A) Down bench matrix: 64/256/1024/4096 × N rounds each.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-/home/yjx/rv1106b/artifacts/mqtt_timing/mqtt_down_sweep.log}"
ROUNDS="${1:-5}"
mkdir -p "$(dirname "$OUT")"
: >"$OUT"
bash "$ROOT/verify_658_spi.sh" | tee -a "$OUT" || { echo "sweep aborted: SPI verify failed" | tee -a "$OUT"; exit 1; }
run_one() {
  local pl="$1" sec="$2" iv="$3" cnt="$4" round="$5"
  bash "$ROOT/gpio658_reset.sh" 2>&1 | rg 'PHY_RST|readback|flush failed|miso_magic' | tee -a "$OUT" || true
  sleep 2
  echo "=== $(date -Is) payload=$pl round=$round/$ROUNDS sec=$sec iv=$iv cnt=$cnt ===" | tee -a "$OUT"
  MQTT_ENV="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}" \
    bash "$ROOT/mqtt_down_host.sh" "$pl" "$sec" "$iv" "$cnt" 2>&1 | tee -a "$OUT" || true
  sleep 15
}
for r in $(seq 1 "$ROUNDS"); do
  run_one 64 12 50 280 "$r"
  run_one 256 12 50 280 "$r"
  run_one 1024 12 80 180 "$r"
  run_one 4096 12 200 55 "$r"
done
echo "sweep done -> $OUT"
