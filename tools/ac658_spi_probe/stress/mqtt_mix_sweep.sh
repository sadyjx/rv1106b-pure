#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-/home/yjx/rv1106b/artifacts/mqtt_timing/mqtt_mix_sweep.log}"
ROUNDS="${1:-5}"
mkdir -p "$(dirname "$OUT")"
: >"$OUT"
bash "$ROOT/verify_658_spi.sh" | tee -a "$OUT" || { echo "mix aborted: SPI verify failed" | tee -a "$OUT"; exit 1; }
for r in $(seq 1 "$ROUNDS"); do
  echo "=== $(date -Is) mix round=$r/$ROUNDS ===" | tee -a "$OUT"
  MQTT_ENV="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}" \
    bash "$ROOT/mqtt_updown_host.sh" 60 2>&1 | tee -a "$OUT" || true
  sleep 10
done
echo "mix sweep done -> $OUT"
