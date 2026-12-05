#!/usr/bin/env bash
# B) Five 60s mix rounds; RST+verify each; SPI errors logged before next RST.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-/home/yjx/rv1106b/artifacts/mqtt_timing/mqtt_mix_fill_5.log}"
SPI_DIR="${SPI_DIR:-/home/yjx/rv1106b/artifacts/mqtt_timing/spi_snapshots}"
ROUNDS="${1:-5}"
mkdir -p "$(dirname "$OUT")" "$SPI_DIR"
: >"$OUT"
export MQTT_ENV="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"

for r in $(seq 1 "$ROUNDS"); do
  echo "=== $(date -Is) mix round=$r/$ROUNDS ===" | tee -a "$OUT"
  COOLDOWN_SEC=30 bash "$ROOT/prep_phy_rst.sh" "$OUT" >/dev/null
  TS=$(date +%Y%m%d_%H%M%S)
  ROUND_LOG=$(mktemp)
  export AC658_MQTT_CLIENT_ID="mix-r${r}-$(date +%s)"
  if MQTT_ENV="$MQTT_ENV" bash "$ROOT/mqtt_updown_host.sh" 60 2>&1 | tee "$ROUND_LOG" | tee -a "$OUT"; then
    :
  fi
  if rg -q 'miso_magic|flush failed|spi retry limit' "$ROUND_LOG"; then
    SNAP="$SPI_DIR/mix_r${r}_${TS}.log"
    cp "$ROUND_LOG" "$SNAP"
    echo "SPI_SNAPSHOT saved=$SNAP at=$(date -Is)" | tee -a "$OUT"
  fi
  rm -f "$ROUND_LOG"
  sleep 30
done
echo "mix_fill_5 done -> $OUT"
