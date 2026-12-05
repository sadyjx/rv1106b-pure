# HexProto 协议文档

## 0. 通信角色与通道

| 通道 | 角色 | 说明 |
|---|---|---|
| TCP | 设备做 **Server**，端口 **6789**，最多 1 个连接 | Client 连接后发起问询/控制 |
| UART (`/dev/ttyS0`) | 设备做 **从机**，波特率 9600 | 由主机发起问询/控制 |
| RS485 (`/dev/ttyS1`) | 设备做 **从机**，波特率 9600 | 由主机发起问询/控制，仅上行（不回传下行透传） |
| MQTT | 设备做 **Client**，端口 1883 | 订阅 `SUB_TOPIC=/hc/dev/{mac}`（下行），发布到 `PUB_TOPIC=/hc/cl/{project_code}`（上行，云通道 `PUB_TOPIC_CLOUD`；另有手机通道 `PUB_TOPIC_MOBILE=/hc/mo/{project_code}`，设备主流程使用云通道） |

### 通道间转发规则

- **上行**（hex 侧发 `Type=0x03` 透传帧）：UART / RS485 / TCP 任一通道收到透传帧，均原样经 MQTT 以 method `0x0701` 上行上报。
- **下行**（MQTT 收到 method `0x0700`）：把 `body.msg` 封装为 `Type=0x03` 透传帧，**同时发往 TCP 与 UART**（RS485 不转发）。
- 查询/命令（`0x01`/`0x02`）只在**收到帧的原通道**应答，不跨通道转发。

### 心跳

协议层**无自动心跳**。心跳为应用层命令 `0x02 heart_beat`（见 2.3），由主机定期发送，设备收到即原样应答；TCP 连接本身无超时断开逻辑，断开由客户端决定。

---

## 1. 帧格式

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 2 | HEAD | 固定 `AA 55` |
| 2 | 1 | ID | Box ID (0x00~0xFF)，须与设备 box_id 一致，否则丢弃 |
| 3 | 1 | Len | 整帧总长度（含 HEAD + CheckSum） |
| 4 | 1 | Type | 帧类型 |
| 5 | N | Data | 载荷 |
| 5+N | 1 | CheckSum | 从 HEAD 到 Data 末尾的累加和（`uint8_t` 溢出取低 8 位） |

`Len = 6 + Data长度`，**最小值为 6**（`AA 55 ID 06 TYPE CS`，无 Data，例如命令异常时返回的空应答帧）。

### Type 定义

| 值 | 名称 | 方向 |
|---|---|---|
| `0x01` | Query | 上位机 → 设备 |
| `0x81` | Query Response | 设备 → 上位机 |
| `0x02` | Command | 上位机 → 设备 |
| `0x82` | Command Response | 设备 → 上位机 |
| `0x03` | Transparent | 双向（透传） |
| `0x83` | Transparent Response | 协议保留，当前实现**不回透传应答帧**（见第 4 节） |
| `0x81` | Active Report | 设备主动上报（Type 值与 Query Response 相同） |

### 粘包 / 分包

接收端按 `Len` 字段切帧：不足一帧时缓存等待（200ms 无数据则清空缓存重新同步）；校验和不匹配时丢弃 HEAD 头 2 字节重新搜索 `AA 55` 同步。

---

## 2. 命令列表 (Type=0x02)

> 命令应答 `Type=0x82`，Data 原样回显；若命令参数非法（如 `set_wifi_config` 空 SSID、`set_in_out` 数据不足）返回**空 Data 帧**（`AA 55 ID 06 82 CS`）。

### 2.1 identify (0x00)

LED 闪烁 3 次（300ms 亮 / 300ms 灭）。

**发送**: `AA 55 {ID} 07 02 00 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 02 00 08` |
| `HEAD=aa55 ID=00 LEN=7 TYPE=CMD DATA=00 CS=08` |

**应答**: 原样返回 Data。

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 82 00 88` |
| `HEAD=aa55 ID=00 LEN=7 TYPE=CMD_RESP DATA=00 CS=88` |

---

### 2.2 reset_cnt (0x01)

清零进出人数计数器。

**发送**: `AA 55 {ID} 07 02 01 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 02 01 09` |

**应答**: `AA 55 {ID} 07 82 01 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 82 01 89` |

---

### 2.3 heart_beat (0x02)

心跳，主机定期发送，设备原样应答。

**发送**: `AA 55 {ID} 07 02 02 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 02 02 0a` |

**应答**: `AA 55 {ID} 07 82 02 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 82 02 8a` |

---

### 2.4 set_in_eg_out (0x03)

设置人数上限模式。

**发送**: `AA 55 {ID} 08 02 03 {ENABLE} {CS}`

| 字段 | 说明 |
|---|---|
| ENABLE | `01` = 开启上限模式（out ≤ in），其他 = 关闭（out 无上限） |

| 示例 (ID=0x00, 开启) |
|---|
| `aa 55 00 08 02 03 01 0d` |

**应答**: 原样返回 Data。

---

### 2.5 set_in_out (0x04)

直接设置进出人数。

**发送**: `AA 55 {ID} 0B 02 04 {IN_H} {IN_L} {OUT_H} {OUT_L} {CS}`

| 字段 | 说明 |
|---|---|
| IN_H / IN_L | in_count，大端 uint16 |
| OUT_H / OUT_L | out_count，大端 uint16 |

| 示例 (ID=0x00, in=10 out=5) |
|---|
| `aa 55 00 0b 02 04 00 0a 00 05 1f` |

**应答**: 原样返回 Data。

---

### 2.6 led_ctrl (0x05)

指示灯功能开关。

**发送**: `AA 55 {ID} 08 02 05 {VAL} {CS}`

| VAL | 说明 |
|---|---|
| `01` | 开启指示灯功能 |
| `02` | 关闭指示灯功能 |

| 示例 (ID=0x00, 开启) |
|---|
| `aa 55 00 08 02 05 01 0f` |

| 示例 (ID=0x00, 关闭) |
|---|
| `aa 55 00 08 02 05 02 10` |

**应答**: 原样返回 Data。

---

### 2.7 wifi_switch (0x06)

WiFi 模式切换。

**发送**: `AA 55 {ID} 08 02 06 {MODE} {CS}`

| MODE | 说明 |
|---|---|
| `00` | STA 模式 |
| 非 0 | AP 模式 |

| 示例 (ID=0x00, 切到 STA) |
|---|
| `aa 55 00 08 02 06 00 0f` |

**应答**: 原样返回 Data。

---

### 2.8 set_wifi_config (0x07)

设置 WiFi 凭据并连接 STA。

**发送**: `AA 55 {ID} {LEN} 02 07 {SSID_LEN} {SSID} {PASS} {CS}`

| 字段 | 说明 |
|---|---|
| SSID_LEN | 1 字节，SSID 长度 |
| SSID | SSID 字节串 |
| PASS | 密码字节串（紧接 SSID 之后） |

| 示例 (ID=0x00, ssid="test"(4), pass="1234") |
|---|
| `aa 55 00 10 02 07 04 74 65 73 74 31 32 33 34 a6` |

**应答**:
- 成功：原样返回 Data（`aa 55 00 10 82 07 04 74 65 73 74 31 32 33 34 26`）
- SSID 为空：返回空 Data 帧 `aa 55 00 06 82 87`（校验：AA+55+00+06+82 = 391 = 0x187 → 0x87）

---

### 2.9 set_box_id (0x08)

修改 Box ID（即时生效，无需重启）。

**发送**: `AA 55 {ID} 08 02 08 {NEW_ID} {CS}`

| 示例 (ID=0x00, 改为 111=0x6F) |
|---|
| `aa 55 00 08 02 08 6f 80` |

**应答**: 原样返回 Data。新 ID 立即生效，后续必须用新 ID 发包。

---

### 2.10 set_camera_scan (0x09)

摄像头扫描开关。

**发送**: `AA 55 {ID} 08 02 09 {VAL} {CS}`

| VAL | 说明 |
|---|---|
| `01` | 开启摄像头扫描 |
| `02` | 关闭摄像头扫描 |

| 示例 (ID=0x00, 开启) |
|---|
| `aa 55 00 08 02 09 01 13` |

**应答**: 原样返回 Data。

---

## 3. 查询列表 (Type=0x01)

> 应答 `Type=0x81`。**未定义/未知的查询类型**回退返回主动上报数据（24 字节，见第 5 节）。

### 3.1 get_watchdog_enable (0x00)

查询离线自动重启使能状态。

**发送**: `AA 55 {ID} 07 01 00 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 01 00 07` |

**应答** (Type=0x81):

| Data | 说明 |
|---|---|
| `01` | 使能 |
| `00` | 失能 |

| 示例 (ID=0x00, 使能) |
|---|
| `aa 55 00 07 81 01 88` |

| 示例 (ID=0x00, 失能) |
|---|
| `aa 55 00 07 81 00 87` |

---

### 3.2 get_cpu_temp (0x01)

查询 CPU 温度。

**发送**: `AA 55 {ID} 07 01 01 {CS}`

| 示例 (ID=0x00) |
|---|
| `aa 55 00 07 01 01 08` |

**应答** (Type=0x81): Data 为 2 字节大端 uint16，值为 `温度(°C) × 100`。

| 示例 (ID=0x00, 45.63°C → 4563 = 0x11D3) |
|---|
| `aa 55 00 08 81 11 d3 6c` |

---

## 4. 透传 (Type=0x03)

Data 为**原始透传字节**（无命令枚举），用于设备与上位机/MQTT 云端的任意二进制数据双向转发。

### 4.1 上行：hex 侧 → MQTT

UART / RS485 / TCP 任一通道收到 `Type=0x03` 帧后：

1. **不回** `Type=0x83` 应答帧（当前实现回调返回空，无帧应答）；
2. 将 Data 原样经 MQTT 以 method `0x0701` 上报：

```json
{"head":{"method":1793,"req_id":"...","ts":"...","project_code":"...","code":0,"msg":""},"body":{"msg":"<透传Data原始字节>"}}
```

| 示例 (ID=0x00, data="hello") |
|---|
| 发送 `aa 55 00 0b 03 68 65 6c 6c 6f 21` |
| 无帧应答；MQTT 上行 `{"method":1793,"body":{"msg":"hello"}}` |

### 4.2 下行：MQTT → hex 侧

MQTT 收到 method `0x0700` 请求后：

1. 将 `body.msg` 字节封装为 `Type=0x03` 帧，**同时发往 TCP 与 UART**（RS485 不转发）；
2. 应答 `0x0700`（空 body，head 回显）。

```json
{"head":{"method":1792,"req_id":"...","ts":"...","project_code":"...","code":0,"msg":""},"body":{}}
```

| 示例 (ID=0x00, msg="ABC") |
|---|
| MQTT 下行 `{"method":1792,"body":{"msg":"ABC"}}` |
| TCP/UART 收到帧 `aa 55 00 07 03 41 42 43 cf`（校验：AA+55+00+07+03+41+42+43 = 463 = 0x1CF → 0xCF） |

### 4.3 注意事项

- 透传无应答帧，验证上行用 MQTT 订阅看 `0x0701`，验证下行用 `hex_tool.py --listen` 监听 TCP 6789；
- 下行透传不经过 RS485；RS485 仅用于接收 hex 侧上行的透传帧；
- TCP 通道未连接时，下行透传仅 UART 收到（TCP 发送异常被捕获，不影响其他通道）。

---

## 5. 主动上报 (Type=0x81)

进出计数**变化时**设备主动上报，Data 格式固定 24 字节：

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | App Ver | 大端 uint32，如 `0x01000103` = v1.0.1.3 |
| 4 | 4 | IP 地址 | 十六进制 IP，如 `c0 a8 01 64` = 192.168.1.100 |
| 8 | 6 | MAC 地址 | 6 字节 MAC |
| 14 | 6 | 时间 BCD | YY MM DD HH MM SS BCD 码（**UTC**） |
| 20 | 2 | in_count | 大端 uint16 |
| 22 | 2 | out_count | 大端 uint16 |

- TCP：连接后即上报（每次进出计数变化也上报）；
- UART：仅当 `hex_valid_hours > 运行时长`（配置的有效期内）才上报；
- RS485：不主动上报。

| 示例 (ID=0x00, 版本v1.0.1.3 IP=192.168.1.100 MAC=00:11:22:33:44:55 UTC=2026-08-03 12:34:56 in=10 out=5) |
|---|
| `aa 55 00 1e 81 01 00 01 03 c0 a8 01 64 00 11 22 33 44 55 26 08 03 12 34 56 00 0a 00 05 4b` |
| `HEAD=aa55 ID=00 LEN=30(0x1e) TYPE=ACT_REPORT DATA=24B CS=4b` |

---

## 6. 使用 hex_tool.py 测试

工具通过 `adb forward tcp:16789 tcp:6789` 建立 TCP 转发，自动读取设备 `/userdata/config.json` 的 box_id。

```bash
# 查询命令
python3 tools/hex_tool.py 00                    # identify
python3 tools/hex_tool.py 01                    # reset_cnt
python3 tools/hex_tool.py 02                    # heart_beat
python3 tools/hex_tool.py q0                    # get_watchdog_enable
python3 tools/hex_tool.py q1                    # get_cpu_temp

# 设置命令（需要参数）
python3 tools/hex_tool.py 03 01                 # set_in_eg_out enable
python3 tools/hex_tool.py 04 00 0A 00 05        # set_in_out in=10 out=5
python3 tools/hex_tool.py 05 01                 # led_ctrl on
python3 tools/hex_tool.py 06 00                 # wifi_switch STA
python3 tools/hex_tool.py 07 04 74 65 73 74 31 32 33 34   # set_wifi_config ssid=test pass=1234
python3 tools/hex_tool.py 08 6F                 # set_box_id 111
python3 tools/hex_tool.py 09 01                 # set_camera_scan on

# 透传
python3 tools/hex_tool.py --tp 68 65 6c 6c 6f   # 发送透传帧 data="hello"
python3 tools/hex_tool.py --listen 10           # 监听设备 TCP 6789 10 秒（验证 MQTT 0700 下行）

# 交互模式（支持 box/tp/listen/list 子命令）
python3 tools/hex_tool.py

# 指定设备 (ADB serial) 和 Box ID
BOX_ID=111 DEVICE_SERIAL=xxxx python3 tools/hex_tool.py
```

`hex_tool.py` 的 `fmt_pkt` 会校验 CheckSum 并标注 `✓/✗`，可用来验证文档中的示例帧。
