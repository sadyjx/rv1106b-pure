#!/bin/bash
# ============================================================================
# 遮挡检测 · 一键测试脚本（读 msg_test/*.json 模板，自动注入 ts/req_id 并发布）
# ============================================================================
# 用法:
#   ./occ_test.sh connect              把设备云端指向本机 broker 并重启 app
#   ./occ_test.sh status               发 0x0230 查询 → 打印设备当前状态
#   ./occ_test.sh enable [interval]    发 0x0229 启用检测（可选改间隔，如 enable 15）
#   ./occ_test.sh disable              发 0x0229 禁用检测
#   ./occ_test.sh log                  跟踪设备遮挡检测日志
#   ./occ_test.sh restore              恢复设备原云端配置
#
# 环境变量: OCC_MAC(默认 8c:5c:53:18:3f:4d)  OCC_HOST(默认 127.0.0.1)  OCC_PORT(默认 31193)
#   OCC_DEV_HOST(设备要连的本机 IP，默认 192.168.31.199)
# ============================================================================
set -u
cd "$(dirname "$0")"

MAC=${OCC_MAC:-8c:5c:53:18:3f:4d}
HOST=${OCC_HOST:-127.0.0.1}
PORT=${OCC_PORT:-31193}
DEVHOST=${OCC_DEV_HOST:-192.168.31.199}
DEV=/hc/dev/$MAC

#! 读 json 模板并注入唯一 req_id / 当前 ts / 覆盖 enable·interval
inject() {  # $1=json文件  $2=req_id  $3=enable(可空)  $4=interval(可空)
  node -e '
    const f = require("fs");
    const j = JSON.parse(f.readFileSync(process.argv[1], "utf8"));
    j.head.req_id = process.argv[2] || ("occ-" + Date.now());
    j.head.ts = String(Date.now());
    j.head.from_topic = "/hc/cl/test";
    if (process.argv[3] !== "unset") j.body.enable = Number(process.argv[3]);
    if (process.argv[4] && Number(process.argv[4]) > 0) j.body.interval_sec = Number(process.argv[4]);
    console.log(JSON.stringify(j));
  ' "$1" "$2" "${3:-unset}" "${4:-}"
}

#! 发布并等待目标 req_id 的响应（3 次重试），打印响应的 body/head.code
pub_wait() {  # $1=payload  $2=req_id  $3=描述
  local resp
  for try in 1 2 3; do
    (timeout 6 mosquitto_sub -h "$HOST" -p "$PORT" -t '/hc/cl/#' -v > /tmp/occ_resp.txt 2>&1) &
    sleep 0.6
    mosquitto_pub -h "$HOST" -p "$PORT" -t "$DEV" -m "$1" 2>/dev/null
    sleep 4
    # 按 req_id 取最后一条匹配响应
    resp=$(grep -E '^/hc/' /tmp/occ_resp.txt 2>/dev/null |
           awk -v r="$2" 'index($0, "\"req_id\":\"" r "\"") {last=$0} END{print last}' |
           sed 's/^[^ ]* //')
    [ -n "$resp" ] && break
    echo "  (第 $try 次未收到响应，重试…)"
  done
  if [ -n "$resp" ]; then
    echo "$resp" | node -e '
      let d = ""; process.stdin.on("data", c => d += c).on("end", () => {
        try {
          const m = JSON.parse(d);
          console.log("响应 head.code =", m.head.code);
          console.log("响应 body      =", JSON.stringify(m.body, null, 2));
        } catch (e) { console.log("原始响应:", d.slice(0, 300)); }
      });
    '
  else
    echo "  ✗ 未收到响应（设备是否已 connect？先跑: ./occ_test.sh connect）"
  fi
}

case "${1:-}" in
  connect)
    echo "把设备云端指向 $DEVHOST 并重启…"
    adb shell "cat /userdata/config.json" > /tmp/occ_cfg_orig.json 2>/dev/null || exit 1
    node -e '
      const f = require("fs");
      const j = JSON.parse(f.readFileSync("/tmp/occ_cfg_orig.json", "utf8"));
      j.host = process.argv[1];
      f.writeFileSync("/tmp/occ_cfg_test.json", JSON.stringify(j));
    ' "$DEVHOST"
    adb push /tmp/occ_cfg_test.json /userdata/config.json >/dev/null
    adb push /tmp/occ_cfg_test.json /userdata/config.json.bak >/dev/null
    adb shell "for p in \$(ps | grep rv1106b_rtsp | grep -v grep | awk '{print \$1}'); do kill \$p 2>/dev/null; done"
    echo "已重启，等待设备连上 broker…"
    sleep 10
    ;;
  status)
    RID=occ-status-$(date +%s)
    echo "== 0x0230 查询当前遮挡状态 =="
    pub_wait "$(inject occlusion_status.json "$RID")" "$RID"
    ;;
  enable)
    IV=${2:-}
    RID=occ-enable-$(date +%s)
    echo "== 0x0229 启用检测 ${IV:+interval=${IV}s} =="
    pub_wait "$(inject occlusion_enable.json "$RID" 1 "$IV")" "$RID"
    ;;
  disable)
    RID=occ-disable-$(date +%s)
    echo "== 0x0229 禁用检测 =="
    pub_wait "$(inject occlusion_disable.json "$RID" 2)" "$RID"
    echo "  已持久化: $(adb shell "grep -o '\"enable_occlusion\":[0-9]*' /userdata/config.json" 2>/dev/null | tr -d '\r')"
    ;;
  log)
    adb shell "tail -f /userdata/log" 2>/dev/null | grep --line-buffered -E "Occlusion"
    ;;
  restore)
    if [ -f /tmp/occ_cfg_orig.json ]; then
      adb push /tmp/occ_cfg_orig.json /userdata/config.json >/dev/null
      adb push /tmp/occ_cfg_orig.json /userdata/config.json.bak >/dev/null
      adb shell "for p in \$(ps | grep rv1106b_rtsp | grep -v grep | awk '{print \$1}'); do kill \$p 2>/dev/null; done"
      echo "已恢复原云端配置并重启"
    else
      echo "未找到备份（先用 ./occ_test.sh connect）"
    fi
    ;;
  *)
    sed -n '2,18p' "$0" | grep '^#' | sed 's/^# *//'
    ;;
esac
