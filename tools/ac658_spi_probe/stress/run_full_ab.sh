#!/usr/bin/env bash
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
export MQTT_ENV="${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}"
ART="${ART:-/home/yjx/rv1106b/artifacts/mqtt_timing}"
export OUT="$ART/mqtt_down_fill_5x4.log"
export FILL_APPEND=1
bash "$ROOT/mqtt_down_fill_5x4.sh" 5 35
export OUT="$ART/mqtt_mix_fill_5.log"
: >"$OUT"
bash "$ROOT/mqtt_mix_fill_5.sh" 5
echo FULL_AB_DONE
