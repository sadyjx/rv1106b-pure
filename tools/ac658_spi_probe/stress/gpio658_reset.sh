#!/usr/bin/env bash
# PHY_RST: IOMUX B2→GPIO + GPIO42 low ~10ms (via probe --reset-658).
set -euo pipefail
ADB="${ADB:-adb}"
PROBE="${PROBE:-/tmp/probe_mqtt_blk}"
BASE="-d /dev/spidev0.0 -s 100000 --dma-hz 1000000 --wait-int --xfer-delay-ms 0"
$ADB shell "export TZ=Asia/Shanghai AC658_SPI_QUIET=1; $PROBE $BASE --reset-658"
