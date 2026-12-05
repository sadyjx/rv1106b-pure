# RV1106B 摄像头遮挡检测 · 手动测试手册

> 功能：CPU 检测镜头遮挡（默认 1 小时一次，疑似后按当前检测间隔复检确认）。
> MQTT 协议（明文 legacy，sign:"-1"）：
>   - `0x0229`(553) 启停/间隔控制  `{"enable":1开|2关, "interval_sec":N(可选)}`
>   - `0x0230`(560) 查询当前状态    `{}`
>   - `0x0710`(1808) 遮挡状态主动上报（设备→云端）
>
> 前提：设备可 adb；宿主机 node/mosquitto 可用；系统 mosquitto 监听 31193。

---

## 0. 环境准备

```bash
# ① 定义变量（按你设备 MAC 调整）
DEV=/hc/dev/8c:5c:53:18:3f:4d
PUB() { mosquitto_pub -h 127.0.0.1 -p 31193 -t "$DEV" -m "$1"; }

# ② 开一个终端收响应/上报（保持运行）
mosquitto_sub -h 127.0.0.1 -p 31193 -t '/hc/cl/#' -v

# ③ 把设备云端指向本机 broker 并重启 app
adb pull /userdata/config.json /tmp/cfg_backup.json
node -e 'const f=require("fs"),j=JSON.parse(f.readFileSync("/tmp/cfg_backup.json","utf8"));j.host="192.168.31.199";f.writeFileSync("/tmp/cfg_test.json",JSON.stringify(j))'
adb push /tmp/cfg_test.json /userdata/config.json
adb push /tmp/cfg_test.json /userdata/config.json.bak
adb shell "for p in \$(ps | grep rv1106b_rtsp | grep -v grep | awk '{print \$1}'); do kill \$p 2>/dev/null; done"
# （守护脚本会自动拉起新固件；等待 ~8s 后设备连上 broker）

# ④ 设备日志（遮挡检测都在这里打印）
#    另一终端持续观察:
adb shell "tail -f /userdata/log | grep --line-buffered Occlusion"
```

---

## 1. 查询当前状态（0x0230）

```bash
PUB "{\"head\":{\"from_topic\":\"/hc/cl/t\",\"method\":560,\"req_id\":\"t0230-01\",\"sign\":\"-1\",\"ts\":\"$(date +%s000)\",\"project_code\":\"\"},\"body\":{}}"
```

**期望响应**（`head.code=0`）：
```json
{"body":{"enable":1,"occluded":0,"reason":"normal","mean":140.1,"stddev":46.2,
  "laplacian_var":129.6,"entropy":7.38,"edge_ratio":0.044,
  "occluded_ratio":0.0,"diff_ratio":0.0,
  "last_check_ts":0,"interval_sec":3600}, "head":{"code":0,...}}
```
| 字段 | 含义 | 判读 |
|---|---|---|
| `enable` | 1 启用 / 2 禁用 | 1 为默认 |
| `occluded` | **0=无遮挡 / 1=有遮挡** | 你问的"当前有无遮挡"看这里 |
| `reason` | normal/too_dark/overexposed/flat/blurred/partial | 遮挡类型 |
| `occluded_ratio` | 离群块占比（0~1） | 局部遮挡时 >0，配合 `reason=partial` |
| `diff_ratio` | 参考帧差异块占比（0~1） | 辅助局部遮挡/场景变化 |
| `last_check_ts` | 最近检测墙钟时间 | **0 = 还没检测过**（首检在启用后 ~60s） |
| `interval_sec` | 检测间隔 | 默认 3600 |

> 反例：等 60s+ 后**再查一次**，`last_check_ts` 应变非 0、指标填充 → 说明检测已跑。

---

## 2. 快速看到检测效果（把间隔改小）

正常画面下每间隔输出一条 `normal`：

```bash
PUB "{\"head\":{\"from_topic\":\"/hc/cl/t\",\"method\":553,\"req_id\":\"t0229-01\",\"sign\":\"-1\",\"ts\":\"$(date +%s000)\",\"project_code\":\"\"},\"body\":{\"enable\":1,\"interval_sec\":15}}"
```

**期望**：设备日志 `[Occlusion] set via mqtt: enable=1 interval=15s`，随后**每 15 秒一条**：
```
[Occlusion] normal (mean=140 std=46 lap=130 ent=7.36 edge=0.043 occ_ratio=0.0 occ_blocks=0 diff_ratio=0.0 changed=0 mean_med=140 std_med=46 edge_med=0.044)
```

---

## 3. 遮挡判定流程（需要能挡住镜头）

### 3a. 挡住镜头（手/布/纸全部盖住）
等下一个 15s 周期，日志出现：
```
[Occlusion] occlusion detected: too_dark (…)   ← 首次判定
[Occlusion] suspicious (too_dark), recheck in 15s   ← 进入复检，暂不上报
```
> 复检间隔跟随当前 `occlusion_interval_sec`；例如间隔设为 15s，则 15s 后复检确认。若需要更快/更慢，直接通过 0x0229 调整 `interval_sec` 即可。

### 3b. 复检仍遮挡（保持盖住）
```
[Occlusion] occluded confirmed: too_dark
[Occlusion] report occluded=1 reason=too_dark
```
同时订阅端收到 0x0710 上报：
```json
{"body":{"occluded":1,"reason":"too_dark","mean":3.2,"stddev":1.1,...},"head":{...}}
```

### 3c. 此刻查询状态 → `occluded=1`：
```bash
PUB "{\"head\":{\"from_topic\":\"/hc/cl/t\",\"method\":560,\"req_id\":\"t0230-02\",\"sign\":\"-1\",\"ts\":\"$(date +%s000)\",\"project_code\":\"\"},\"body\":{}}"
# 期望 body.occluded = 1
```

### 3d. 移开遮挡 → 下一个周期恢复正常并上报解除：
```
[Occlusion] normal (…)
[Occlusion] occlusion cleared
[Occlusion] report occluded=0 reason=normal
```
再查 0x0230 → `occluded=0`。

> 反例验证：**在复检前移开遮挡** → 只出现 suspicious，之后 `recheck normal, drop suspicious`，**不会**上报遮挡、`occluded` 保持 0 → 防误报逻辑 ✓。

### 3e. 局部遮挡（贴纸/竖条/物体挡住约 1/4 画面）
在正常画面上贴上约 **1/4 面积**的不透光/半透明贴纸、竖直条带或让物体局部挡住镜头，等待下一个检测周期。日志应出现：
```
[Occlusion] occlusion detected: partial (… occ_ratio=0.25 occ_blocks=12 diff_ratio=0.10 changed=12 …)  ← 首次疑似
[Occlusion] suspicious (partial), recheck in …
[Occlusion] occluded confirmed: partial       ← 保持局部遮挡到复检后
[Occlusion] report occluded=1 reason=partial
```
订阅端 0x0710 应包含：
```json
{"body":{"occluded":1,"reason":"partial","occluded_ratio":0.25,"diff_ratio":0.1,...},"head":{...}}
```
移开贴纸后下一个周期恢复正常：
```
[Occlusion] normal (…)
[Occlusion] occlusion cleared
[Occlusion] report occluded=0 reason=normal
```
> 若首检时参考帧尚未建立，可能先输出 normal 并建立参考帧，下一次周期再报 partial；这属于正常现象。

---

## 4. 启停控制（0x0229）

### 4a. 禁用
```bash
PUB "{\"head\":{\"from_topic\":\"/hc/cl/t\",\"method\":553,\"req_id\":\"t0229-off\",\"sign\":\"-1\",\"ts\":\"$(date +%s000)\",\"project_code\":\"\"},\"body\":{\"enable\":2}}"
```
**期望**：
- 响应 `code=0`；日志 `[Occlusion] disabled`
- 配置已持久化：`adb shell grep -o '"enable_occlusion":[0-9]*' /userdata/config.json` → `"enable_occlusion":2`
- 之后**不再出现**任何 `[Occlusion]` 检测行（观察 2 个周期）

### 4b. 查询确认禁用
0x0230 → `"enable":2`（`occluded/reason/指标` 保留禁用前最后一次值）

### 4c. 重新启用（可同时改间隔）
```bash
PUB "{\"head\":{\"from_topic\":\"/hc/cl/t\",\"method\":553,\"req_id\":\"t0229-on\",\"sign\":\"-1\",\"ts\":\"$(date +%s000)\",\"project_code\":\"\"},\"body\":{\"enable\":1,\"interval_sec\":15}}"
```
**期望**：日志 `enabled` + `check interval = 15s`；**15 秒内**恢复检测（若间隔未恢复检测，说明旧固件有排程 bug，需更新到修复版）。

### 4d. 重启持久化验证
```bash
adb shell "for p in \$(ps | grep rv1106b_rtsp | grep -v grep | awk '{print \$1}'); do kill \$p 2>/dev/null; done"
```
重启后 0x0230 → `enable` 保持之前设置的值（2 或 1）。间隔 `interval_sec` 是运行参数，重启回默认 3600（如需每小时一测再发一次 0229 设置即可）。

---

## 5. 反例/边界

| 用例 | 操作 | 期望 |
|---|---|---|
| body 缺 `enable` 字段 | `body:{}` 发 0229 | 结构 `WITH_DEFAULT` → enable 默认 **1**（会意外启用！务必带 enable 字段） |
| `enable:3`（非法值） | 发 0229 | 按"非 1=关"处理，但会持久化 `enable_occlusion:3`——**只传 1/2** |
| 非法 JSON | 发损坏 body | 设备只记日志，无响应（legacy 路径） |
| `interval_sec:0` | 发 0229 | 不改间隔（interval_sec>0 才生效） |
| 设备重启后立即查 | 0230 | `last_check_ts=0`（首检未跑）；约 60s 后非 0 |

---

## 6. 收尾恢复

```bash
adb push /tmp/cfg_backup.json /userdata/config.json
adb push /tmp/cfg_backup.json /userdata/config.json.bak
adb shell "for p in \$(ps | grep rv1106b_rtsp | grep -v grep | awk '{print \$1}'); do kill \$p 2>/dev/null; done"
```

---

## 判定阈值速查（project/src/occlusion.hpp Thresholds）

| 阈值 | 默认 | 判定 |
|---|---|---|
| `dark_mean` < 25 且 std < 15 | too_dark | 被盖住/全黑 |
| `bright_mean` > 230 且 std < 15 | overexposed | 强光直射 |
| std < 10 或 熵 < 2.0 或 边缘 < 0.4% | flat | 纯色/贴布 |
| `blur_lap_var` < 200 | blurred | 模糊/涂抹/失焦 |
| `block_mean_diff` > 40 | 离群条件 | 块均值相对块中位数偏离大 → 异色 |
| `block_std_ratio` < 0.30 | 离群条件 | 块内纹理相对块中位数低 → 平坦 |
| `block_edge_ratio` < 0.30 | 离群条件 | 块内边缘相对块中位数低 → 平坦 |
| `partial_ratio_min` ≥ 0.15 | partial | 有参考帧变化佐证时，约 7/48 块“新离群块”触发局部遮挡 |
| `static_partial_ratio_min` ≥ 0.25 | partial | 无参考帧变化佐证时，约 12/48 块离群才触发，防固有暗区误判 |
| `ref_diff_mean` > 50 | 参考帧差分 | 单块平均绝对差超过该值计为差异块 |
| `ref_diff_ratio_min` ≥ 0.35 | 参考帧差分 | 约 17/48 块差异判疑似局部遮挡 |
| `ref_update_alpha` 0.15 | 参考帧更新 | normal 时按 15% 融合当前帧 |

### 调参步骤

1. 正常场景连跑几个周期，记录日志中的 `mean_med/std_med/edge_med/occ_ratio/diff_ratio` 作为基线。
2. 若正常场景出现 `occ_ratio` 偏高，可增大 `block_mean_diff`、降低 `block_std_ratio/block_edge_ratio`，或增大 `partial_ratio_min`。
3. 若局部遮挡漏报，适当调低 `block_mean_diff`、`partial_ratio_min`、`ref_diff_mean`、`ref_diff_ratio_min`。
4. 若灯光/昼夜切换被误判为 partial，观察日志 `diff_ratio/changed`；仍误报可增大 `ref_diff_mean`、`ref_diff_ratio_min`，或调高 `ref_update_alpha` 让参考帧更快跟随。
5. 调整集中在 `Thresholds` 结构，重编部署后按上述流程复测。

实际场景先看几天 `[Occlusion] normal` 的指标基线再微调。
