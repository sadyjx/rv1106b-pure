#!/usr/bin/env bash
# PHY_RST + verify; retry up to 3× on SPI failure (log snapshot on fail).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
LOG="${1:-}"
SPI_DIR="${SPI_DIR:-/home/yjx/rv1106b/artifacts/mqtt_timing/spi_snapshots}"
mkdir -p "$SPI_DIR"
append() {
  if [[ -n "$LOG" ]]; then
    tee -a "$LOG"
  else
    cat
  fi
}
for try in 1 2 3; do
  bash "$ROOT/gpio658_reset.sh" 2>&1 | append
  VLOG=$(mktemp)
  if bash "$ROOT/verify_658_spi.sh" >"$VLOG" 2>&1; then
    cat "$VLOG" | append
    rm -f "$VLOG"
    sleep "${COOLDOWN_SEC:-30}"
    exit 0
  fi
  TS=$(date +%Y%m%d_%H%M%S)
  SNAP="$SPI_DIR/prep_fail_t${try}_${TS}.log"
  cp "$VLOG" "$SNAP"
  echo "prep_phy_rst: verify FAIL try=$try snapshot=$SNAP at=$(date -Is)" | append
  cat "$VLOG" | append
  rm -f "$VLOG"
  sleep 5
done
exit 1
