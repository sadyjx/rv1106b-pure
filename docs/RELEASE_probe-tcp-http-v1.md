# Release `probe-tcp-http-v1`

**日期**：2026-10-12  
**探针 tag**：`probe-tcp-http-v1` → `feat/ac658-passthrough` @ **`65b9c7a`**（含 `b1661c2` 退出优化 + 构建修复）  
**658 固件 tag**：`fw-658-25cdd8fb-tcp-http-v1` → `feat/passthrough-v2` @ `25cdd8fb`（`fw=0x25CDD8FB`，`remain=0x444C`）

## 配套

| 组件 | 分支 / 提交 | 说明 |
|------|-------------|------|
| rv1106b 探针 | `feat/ac658-passthrough` | delay=0 + blk_pipe、pipe DropTx、`+++` 退出优化、MQTT/TCP 共存探针 |
| ac658 658 | `feat/passthrough-v2` `25cdd8fb` | FLUSH 会话；**未为本次 HTTP 改固件** |

## 关键实测（delay=0，`--wait-int`，`AC658_SPI_QUIET=1`）

| 项 | 数值 |
|----|------|
| BLK_UP 200×2044 | **≈67.5 KB/s**，200/200，`miso_magic=0` |
| 47 KB TCP HTTP 上行 | **≈801 ms**（SPI 有效 **≈58 KB/s**；含蜂窝/等待 **upload_only ≈19.3 KB/s**） |
| `+++` 退出 `exit_ms` | **≈805 ms**，`exit_ok=1` |
| HTTP | **200** + 业务 `code=0` |

## 产品默认（2026-10-19）

量产传图走 **模组 HTTP AT 分包**（`AT+MHTTPCONTENT`，每片 ≤4096，末片 `eof=0`）。传图过程中 AT 仍在命令态，可以收 MQTT URC。主机 **不在块间优先抽 MQTT**。

TCP 透传 POST（`--tcp-http-upload-img`）是可选独占提速：透传期间同一 UART 不能发 MQTT AT。

板上期望 658 固件 **`fw=0x33734759`**。文首 `fw=0x25CDD8FB` 与上面 47 KB 耗时是当时 TCP 透传记录，不是当前量产默认路径。

主程序 `enable_ac658=1` 时由 v2 会话独占 `/dev/spidev0.0`，探针不能同时打开。默认仍是 0。双发传图走上面的 HTTP AT 分包，不在块间抽 MQTT。

## 推荐命令

```bash
# 编译
make -C tools/ac658_spi_probe OUT=/tmp/probe_mqtt_blk

# 量产路径：HTTP AT 分包传图（URL 也可用环境变量 HTTP_POST_URL）
adb push /tmp/probe_mqtt_blk /tmp/probe_mqtt_blk
adb shell 'export AC658_SPI_QUIET=1; /tmp/probe_mqtt_blk -d /dev/spidev0.0 -s 100000 \
  --dma-hz 1000000 --wait-int --xfer-delay-ms 0 \
  --http-post "http://HOST/hc/file/hc/upload/inout" --http-upload-img /tmp/cap_50k.jpg'

# 可选：TCP 透传独占 POST（历史验收命令，不是量产默认）
adb shell 'export AC658_SPI_QUIET=1; /tmp/probe_mqtt_blk -d /dev/spidev0.0 -s 100000 \
  --dma-hz 1000000 --wait-int --xfer-delay-ms 0 --tcp-http-upload-img /tmp/cap_50k.jpg'

# BLK_UP 200 块
adb shell 'export AC658_SPI_QUIET=1; /tmp/probe_mqtt_blk -d /dev/spidev0.0 -s 100000 \
  --dma-hz 1000000 --wait-int --xfer-delay-ms 0 --blk-armgo --blk-up --len 2044 -n 200'
```

## 探针默认（TCP 退出，环境变量未设时）

| 变量 | 默认 |
|------|------|
| `TCP_EXIT_QUIET_MS` | 0 |
| `TCP_EXIT_POST_MS` | 100 |
| `TCP_EXIT_ACK_MS` | 480 |
| `TCP_EXIT_GUARD_MS` | 1000 |
| `TCP_EXIT_AT_MS` | 1500 |
| `--xfer-delay-ms` | 省略且 `--wait-int` 时 **0**（`XferPaceMs`） |

## 已知限制

1. **仅 TCP 透传**：期间不能发 MQTT AT（同一 UART 数据态）；需 `+++` 回命令态或独立通道。HTTP AT 分包传图不进透传，不受这条限制。  
2. **`+++` 前 1 s guard**（相对最后数据发送，手册 §3.19）；读 HTTP 响应后通常 `pre_guard=0`。  
3. **读响应时间波动大** → `pre_guard` / 总耗时随蜂窝变化。  
4. **`TCP_EXIT_ACK_MS` 不宜 < ~450 ms**，否则 `AT` 探活易失败。  
5. MQTT 凭据用设备侧 `mqtt.env`，仓库仅 `mqtt.env.example`（勿提交密钥）。

## 详细报告（工作区）

`artifacts/mqtt_timing/TCP_EXIT_FAST.md`、`TCP_EXIT_OPT.md`、`BLK_PACE_OPT.md`
