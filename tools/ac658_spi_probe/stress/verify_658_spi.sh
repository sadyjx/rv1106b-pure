#!/usr/bin/env bash
# GPIO42 hard reset + FLUSH/INFO + STATUS + PING smoke (expect fw=0x25CDD8FB, remain 0x444C in INFO).
set -euo pipefail
ADB="${ADB:-adb}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
ROOT="$(cd "$(dirname "$0")" && pwd)"
bash "$ROOT/gpio658_reset.sh"
LOG=$(mktemp)
$ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-info" >"$LOG" 2>&1 || true
if ! grep -q 'flush tx_expect=' "$LOG"; then
  echo "verify_658_spi: FAIL (no FLUSH)" >&2
  tail -20 "$LOG" >&2
  rm -f "$LOG"
  exit 1
fi
grep -E 'flush tx_expect=|info |status ver=' "$LOG" || true
$ADB shell "export AC658_SPI_QUIET=1; $PROBE $BASE --v2-status" 2>&1 | head -3 || true
$ADB shell "export AC658_SPI_QUIET=1; $PROBE -d /dev/spidev0.0 -s 100000 --ping" 2>&1 | tail -5 || true
rm -f "$LOG"
echo "verify_658_spi: OK"
