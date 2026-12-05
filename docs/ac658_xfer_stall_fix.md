# AC658 4G 下行卡顿：定位、修复与现场状态（2026-10-20）

写给接手的人和 AI。先看「现场状态」，再看「根因」。命名：ubuntu＝开发机，上位机＝RV1106B（adb `7e75af16f36c01db`），mcu＝AC658（AB5682C），模组＝ML307Y。

## 现场状态（2026-10-20 19:50）

| 项 | 状态 |
| --- | --- |
| 分支 | 两个仓库都只用 `4g-support`，主目录直接检出，不建 worktree。rv1106b `ab50fcd` 加之后的文档提交；ac658 `fce6761`。都**没有 push** |
| mcu 固件 | `fw=0xFCE67615 dirty=0`，SRAM `remain=0x2074`。等于 `3373475` + 诊断环 + 少打串口日志 + 构建可复现 + 尾部重发 |
| mcu 备份 | home-win `D:\test\claude\`：原版 `ac658-board-a027fed3.dcf`、`ac658-xd-7b1fe2ef.dcf`、`ac658-4g-fce67615.dcf` |
| 上位机 `/userdata` 程序 | `7642e2dd`（c17de7f 构建）。是 2026-10-20 直接 `make` 时意外推上去的，用户决定保留；原版 `f4657f23` 等都备份在 ubuntu `artifacts/userdata_backup/`。部署最终版 ab50fcd 被安全检查拦下，等用户放行 |
| 上位机测试版 | `/tmp/xd/ac658_final_app`（ab50fcd，md5 `0c4b3b56…`，tmpfs，重启即丢）。板上脚本 `stop_main.sh`、`start_main.sh`、`cpu_win.sh` 在 ubuntu `artifacts/board_scripts/` 有底 |
| 长测 | `rtt_0200/soak24_20261020_194917`：测试脚本托管测试版跑 24 h，`AC658_SPI_QUIET=1`，tmux `soak24`；期间守护脚本停着，结束时自动拉回 |
| 编译 | 主程序只用 `/home/yjx/rv1106b/build_4g_app.sh`（挡住 POST_BUILD 的 adb push）；固件在 ac658 主目录 `make` |

## 根因（已确认）

现象：0x0200 经 4G 往返空闲时中位 2–4 s、最长 20+ s；数据 0.25 s 内就到 mcu，却在 mcu 里滞留数秒；抓拍应答等 `+MQTTPUB` 中位 5–7 s；偶发 `publish failed: no +MQTTPUB`、`http post failed: create cme 4`。

机制（上位机 `ac658_v2_link.cpp`）：

1. `Driver::Xfer()` 发新请求前，先用**原 seq** 重发上一拍把它的回复读稳（`CollectHoldReply`），读到的是**上一拍**请求的回复。
2. 只有 `PollOnce()`（XFER 轮询）会把 XFER 回复（cmd `0x90`）的数据交给接收流 `stream_.ApplyXfer`。
   `ReadStatusInto()`、PING、BLK_UP/BLK_DN、CTRL 等十几处直接调 `Xfer()`，拿到上一拍 XFER 的回复后**不看就丢**（也不进 `LogRx`，日志里看不到）。
3. mcu 的 go-back-N（`spi_proto.c` `spi_flow_rx_ack`）只在 `hist>=2 && ack<e2` 时回退，空发送不计历史，效果是**每两个 XFER 回退一次**。
4. 空闲轮询节奏是 `XFER, XFER, STATUS, PING`。回退重发的那一帧恰好总是第二个 XFER 的回复，而它被下一拍 STATUS 读稳、丢弃。
   ⇒ 死锁：mcu 一直回退重发（`c_rewind` 一直涨），上位机 `rx_ack` 一直不动。直到凑够 BLK_DN 拉取阈值（`MqttSession::Tick` 384 B、等待循环 32 B、上行前 64 B）或节奏被打乱才解开。小 URC、`+MQTTPUB` 自己凑不够，只能等下一条下行把它们一起带出来。

证据（按 seq 对齐，不依赖时钟）：`artifacts/mqtt_timing/rtt_0200/xd_20261020_141342/stream.log`。
例：`xd_rec seq=142 next1=283 fl=0x18`（不回退）/ `seq=143 next0=330 next1=236 fl=0x19`（回退到 236）交替；上位机只记到 `frame rx cmd=90 seq=142 rx_off=283`，**没有 seq=143 的 rx**。
68 次卡顿 dump 全是 `rx_next-rx_base=94（两帧）`、`e2=rx_base+47`、`host_expect=rx_base`。15 分钟内 mcu 回退 1037 次，上位机丢弃 964 个带数据的 XFER 帧。

## 修复（上位机）

`link: keep XFER replies that a non-XFER call collects`：在 `Xfer()` 里，读稳到的是上一拍 **XFER** 的回复、而这一拍发的**不是 XFER** 时，就在这里 `ApplyXferReply()` 收下。`PollOnce()` 对同一 seq 不再收第二次。

- 默认生效。`AC658_XFER_ABSORB=0` 恢复旧行为（只做对照）。
- 收下且推进了接收流时，stderr 打 `xfer_absorb seq=… by_cmd=0x02 expect=a->b`。
- mcu 不需要配合改。

对照（各 15 min，同一诊断固件/程序/参数，只差修复开关；查询 10–20 s 一条，抓拍在上一张传完后 10–30 s）：

| 指标 | 修复前 | 修复后 |
| --- | --- | --- |
| 0x0200 经 4G 往返，空闲 | p50 4.4 s / p90 9.9 s / max 20.8 s | p50 1.18 s / p90 1.85 s / max 2.4 s |
| 片间应答 | p50 1.5 s / max 14.4 s | p50 1.27 s / max 1.7 s |
| 传完才应答 | p50 4.1 s（n=2） | p50 3.5 s / max 4.9 s（n=9） |
| 平台 30 s 轮询经 4G | p50 2.4 s / max 19.4 s | p50 1.17 s / max 3.6 s |
| 空闲时 mcu 滞留 | p50 4.9 s / max 19.2 s | p50 0.34 s / max 0.47 s |
| 抓拍应答等 `+MQTTPUB` | p50 5.2 s / max 13.8 s | p50 66 ms / max 79 ms |
| 丢弃 XFER 数据帧 / mcu 回退 | 964 / 1037 | 2 / 1 |
| 4G 传图 | 15 成功 + 2 次 `create cme 4` | 30 成功 0 失败 |
| WiFi 往返（对照） | p50 84 ms | p50 84 ms |

数据：`xd_20261020_141342`（修复前）、`xdfix_20261020_143036`（修复后，用环境变量开）。验收（默认生效 + 新固件）见文末。

## 提交

所有提交都没 push。

rv1106b（上位机）：

| 分支 | 提交 | 说明 |
| --- | --- | --- |
| `feat/ac658-passthrough`（主线） | `df83693` | 诊断读取（`AC658_XFER_DIAG=1`） |
| | `f60cbc1` | 修复（默认生效） |
| | + 本文档 | 已在主线 worktree 编译通过 |
| `claude/xfer-diag-host` | `3b55102`、`a16e4da` + 本文档 | = 开发分支 `cursor/http-at-100k-md5-a36c`（a20ab10）+ 同样两个提交，可直接 fast-forward。验收用的就是它 |

主线没带开发分支上的 `5dfa8f2 / dbeb7ab（片间插发 MQTT）/ a20ab10（TEMP 双路应答）`，挑提交时只有 `ac658_dual.cpp` 一处冲突（`HandleDown` 参数个数），已解决。

ac658（mcu，分支 `claude/xfer-diag`，基于板上原版 `3373475` = `cursor/dma-kick-uart-drain-5065`）：

| 提交 | 说明 |
| --- | --- |
| `1c7af81` | 下行流水诊断环（CTRL sub 10），不改数据路径 |
| `7b1fe2e` | 调试串口不再逐帧打印正常应答（每行约 90 B，1.5 Mbaud 约 0.6 ms，拖慢主循环装回复），只留解码失败和错误应答 |

2026-10-20 起，这些提交都合进了两个仓库的 `4g-support` 分支，在主目录（`/home/yjx/rv1106b/rv1106b`、`/home/yjx/rv1106b/ac658`）直接检出；原来的 worktree 已删，以后不再建 worktree。rv1106b 的 `4g-support` 还合并了 `feat/ac658-passthrough`（`17ad595`，只记合并，代码不变）。

## mcu 诊断环（CTRL sub 10）

- 读：`CTRL data=[10, slot]`，slot 0=最新；回 `b[0]=10 b[1]=0 b[2]=条数 + 每条 24 B`，一次最多 2 条。slot `0xFF` 回摘要：`count total head slots rx_base rx_next rx_end e1 e2 hist c_rewind`。
- 每条（大端 u16）：`seq ack base0 next0 next1 e1 e2 end rep n`，再加 `hist kind fl pad` 各 1 B。
  - `kind`：1=XFER 已处理，3=BLK_DN ARM，4=BLK_DN DMA 发完，5=FLUSH 清 RX。
  - `fl`：`0x01` 回退，`0x02` BLK_DN 从 ack 重启，`0x04` 偏移错，`0x08` ack≠处理前 rx_next，`0x10` 带数据，`0x20` 尾部规则回退（ac658 `fce6761` 起：同一个落后的 ack 连着两次）。
  - `next1`：XFER/ARM 是处理 ack 后、发数据前的 rx_next，即本帧 rx_off；DMA 发完是发完后的 rx_next。
  - 内容不变的空闲 XFER 并进上一条（`rep` 计数）。40 条。
- 代价：`.bss` +968 B，SRAM 代码区 +1 KB，`remain` 0x2A44→0x227C。写记录的 `xd_push` 在 SRAM（CS 快路里的 BLK_DN 也会调）。
- 主程序读取：`Driver::PrintXferDiag(tag, n)`，打 `xd_sum` / `xd_rec` 到 stderr。`AC658_XFER_DIAG=1` 时，每次 4G 传图后（`after_http`）和空闲时 XFER 连续 ≥4 帧被丢弃（`stall`，≥3 s 一次）各读一次。

## 怎么编、怎么烧、怎么测

**mcu 编译**（ac658 主目录 `4g-support`，直接 `make`）：

- `.wine` 与 `tools/rv32-toolchain` 就在主目录（都不进 git）。全新检出时要从这里拷或软链过去。
- 从 `d9df1c5`（`claude/xfer-diag`）起，全新检出直接 `make` 就行。
  - 不用再拷 `Output/bin`：输入都在 git 里，缺的空目录 `ui_external` 由 make 自己建。
  - 更早的提交仍要从主树拷：`cp -a ac658/sdk/app/projects/AB5682C_240/Output/bin <wt>/sdk/app/projects/AB5682C_240/Output/`。
- **链接脚本（已修，`d9df1c5`）**：
  - 原问题：主树 `Output/obj/ram.o` 是 10/15 生成的，当时 `BT_PBAP_EN/BT_MAP_EN` 开着，`.pbap_buf` 在 `.bss`。`ram.o` 规则不依赖 `config.h`，之后一直没重生成。
  - 后果：干净编译时 `.pbap_buf` 成了孤立段（PROGBITS，0x61C 字节），被放进 Flash 区，`remain` 也和板上不同。7b1fe2ef 诊断固件当时是拷主树这份 `ram.o` 链接的。
  - 修法：`ram.ld` 无条件把 `.pbap_buf` 收进 `.bss`；`ram.o`、`appxm.o` 用 `-MMD` 记录头文件；prebuild 依赖 `config.h`。
  - 新增检查：`make check`（`check_flash_ram.py`）遇到链接脚本没写的可分配段就判失败。
  - 验证：全新检出 `d9df1c5` 后干净编译，带上同样的版本戳（`make PT_FW_HASH=7b1fe2ef PT_FW_DIRTY=0 PT_BUILD_UNIX=1792479255`），`app.bin` 和 `app.dcf` 与板上固件逐字节一致（dcf sha256 `041a50a8…`）。
- 版本戳会改变代码长度：`PT_BUILD_UNIX` 低 12 位较小时，编译器用 2 字节的 `c.addi`，所以不同时刻编出的布局可能差几个字节。比较固件时 `PT_FW_HASH`/`PT_BUILD_UNIX` 要取相同值。
- 先 commit 再编，`fw` 才是干净哈希。`make check` 必须通过。

**mcu 烧录**（home-win `yjx@192.168.31.239`，ubuntu 已免密：`C:\ProgramData\ssh\administrators_authorized_keys`）：

1. 烧前先停板上主程序：`adb shell sh /tmp/xd/stop_main.sh`。
2. `scp app.dcf` 到 `D:\test\ac658.dcf`（Downloader 选的就是这个路径）。
3. `powershell -NoProfile -ExecutionPolicy Bypass -File D:\test\claude\run_interactive.ps1 -Script D:\test\claude\dl_flash.ps1 -Out D:\test\claude\dl_flash.txt -TimeoutSec 230`。
   - 从 ubuntu 经 ssh 调用时不加 `-ExecutionPolicy Bypass` 会被执行策略拦下。
   - 换固件前先把 `dl_flash.ps1` 里的 `$expectedSha` 改成新 dcf sha256 的前 16 位，用 `Set-Content -Encoding ascii` 写回。当前是 fce67615 的 `70f9d0a3c21c979c`。
   - home-win 的时钟比 ubuntu 慢约 1 分钟，看日志时间要换算。
   - 它建一个临时 `/IT` 计划任务，在 yjx 的桌面会话里跑 `dl_flash.ps1`，跑完立刻删掉。用户已授权。
   - `dl_flash.ps1` 先校验 DownFile 路径、dcf 的 sha256 前缀（脚本里 `$expectedSha`，换固件要改）、「开始」图标像素是绿色。然后对顶部工具栏 PostMessage 一次点击（工具栏内坐标 221,15，不动鼠标），等日志出现「完成」和 `remain = 0x…`，截图后把窗口最小化。
   - **绝不碰第三行的「擦除」。**
   - 脚本必须纯 ASCII：PowerShell 5.1 按 ANSI 读无 BOM 文件，中文注释会把 `param()` 读坏。
4. Downloader 日志框就是 mcu 的调试串口（COM5，1.5 Mbaud），用 UIA 读日志窗格的 Name 可以拿到。
5. 烧完 `adb shell sh /tmp/xd/start_main.sh`，或者直接跑测试脚本（它会自己恢复）。

**主程序编译**：只用 `/home/yjx/rv1106b/build_4g_app.sh`（编 rv1106b 主目录 `4g-support`，产物 `/tmp/rv1106b-4g-build/rv1106b_rtsp_yolov5`）。

- `CMakeLists.txt` 的 POST_BUILD 会 `adb push` 到上位机 `/userdata` 并 `chmod`。仓库 `./build.sh` 会推，在构建目录里直接 `make` 也会推。
- 脚本把 `/home/yjx/rv1106b/.fakebin/adb`（只记日志，不推）放在 PATH 最前面，编完打印被挡次数，正常是 2。
- 2026-10-20 曾因直接 `make` 把测试版推进了 `/userdata`，详见 ubuntu 工作区 `AC658_4G_TODO.md` 第 1 项。

**测试**（ubuntu `artifacts/mqtt_timing/rtt_0200/`，解释器 `/home/yjx/services/.venv/bin/python`，有 paho）：

- 跑：`rtt_0200.py --duration 900 --qmin 10 --qmax 20 --cmin 10 --cmax 30 [--app /tmp/xd/<测试程序> --app-env "AC658_XFER_DIAG=1"]`。
  - 不给 `--app` 就跑 `/userdata` 里的正式程序。
  - 现在 `/tmp/xd` 里只有 `ac658_req_app`（c17de7f）。
  - 故障注入用 `--app-env` 传 `AC658_TEST_HTTP_ORIGIN`、`AC658_TEST_HTTP_PATH` 或 `AC658_TEST_NETDROP`，用法见 ubuntu 工作区 `AC658_4G_TODO.md` 第 2 节。
  - 停守护脚本，用 `adb shell` 拉起主程序，stdout/stderr 流回本机，按本机 `CLOCK_MONOTONIC` 打戳。
  - 发 0x0200（本次 req 前缀）和 0x0225 抓拍；退出时恢复守护脚本。
  - 板上 gap 行 `mono_ms` 用下包络 + 线性插值换到本机时钟（漂移约 20–80 ppm，误差 <3 ms）。
- 统计：`analyze_0200.py <run>` 生成 `summary.md`、`queries.csv`、`uploads.csv`；`--verify` 回读 4G/WiFi 上传图比 MD5。对比用 `compare_runs.py <runA> <runB>`。
- **注意**：
  - 查询太密（<10 s）会让下一条下行替上一条「凑阈值」，空闲时延偏乐观。
  - 停测试只对它自己的 PID 发 SIGTERM，不要 `pgrep -f`：会连 tmux 外壳一起杀，收尾被打断，板上主程序就没了。
  - TEMP `ac658_dual_reply=1` 是区分 WiFi/4G 两份应答的前提。

数据目录：

| 目录 | 内容 |
| --- | --- |
| `run_20261020_124320` | 原版固件+原版主程序，30 min 稀疏 |
| `smoke_20261020_123316` | 冒烟 |
| `xd_*` | 诊断，修复前 |
| `xdfix_*` | 诊断，修复后 |
| `final_*` | 验收，最终程序+新固件 |
| `health_*`、`health2_*` | 第 8 项：健康行和 gap 日志轮转（`AC658_GAP_LOG_MAX=8192`） |
| `base_20261020_161040` | 第 4 项基线：45cb83c，10 min |
| `eff_20261020_155915`、`eff2_20261020_162133` | 第 4 项改后：中间版与最终版 40d360a，10 min |
| `*.cpu` | 同名那一轮里，上位机主程序 120 s 平均 CPU（`/tmp/xd/cpu_win.sh`） |
| `req_20261020_171409` | 第 2 项：等回应时服务 MQTT，正常流量 10 min（c17de7f） |
| `f1blackhole_*`、`f2path404_*`、`f3dropreq_*`、`f4droppiece_*`、`fendnormal_*`、`f1cpu_*` | 第 2 项故障注入：服务器不可达、404、等回应时断网、写正文中途断网、收尾正常、不可达时的 CPU |

## 其他发现

- 修复后剩下的时延构成：
  - 空闲 1.2 s ≈ 下行网络 0.25 s + mcu 逐帧送 XFER 约 0.34 s（47 B / 约 100 ms 一拍）+ 主机写 1.1 KB 应答约 0.7 s。
  - 落在 HTTP「发请求/等响应」窗口（正常约 1.9 s，`WaitBody` 超时 90 s）的查询要等传完才应答。
- 0x0200 应答 1114 B，写进模组约 0.7 s，期间 4G 工作线程不做别的事。
- 第 4 项（`40d360a`）之后：
  - 空闲 0x0200 往返 p50 0.65 s：mcu 滞留约 0.1 s（≥64 B 直接 BLK_DN），1.1 KB 发布约 0.23 s，其余是下行网络和模组。
  - HTTP 每片 4 KB 约 0.32 s，传图 72–81 KB 约 8.2 s。
  - 细节和 A/B 见 ubuntu 工作区 `/home/yjx/rv1106b/AC658_4G_TODO.md` 第 4 节，或 `40d360a` 的提交说明。
- 冒烟 30 min 内见过一次「发布判失败（no +MQTTPUB）」，实际已送达，也是这个卡顿造成的误判。

## 后续工作（不含经模组 OTA）

最新状态以 ubuntu 工作区 `/home/yjx/rv1106b/AC658_4G_TODO.md` 为准；下面是 2026-10-20 当时的列表。按优先级排列：

1. **P0 上线修复并长测**
   - 板上正式程序还没有修复。用含修复的构建替换 `/userdata`（先备份原文件），跑 24 h：真实相机负载 + 平台轮询 + 抓拍/进出传图。
   - 同时定下开发分支三个未合提交的去留：`dbeb7ab` 片间插发、`a20ab10` TEMP 双路应答（量产前应去掉或改成配置项）、`5dfa8f2`。
   - 再 push。
2. **P0 HTTP 等响应窗口不服务 MQTT**（基本完成：rv1106b `claude/xfer-diag-host` `c17de7f`；服务器慢回/5xx、弱信号待测）
   - 发完末片后的 `MHTTPREQUEST` + `WaitBody`（正常约 1.9 s，超时 15 s + 90 s）期间不处理下行，查询要等传完。
   - 要么在等响应时也按片间规则处理短查询，要么把超时按图片大小收紧。
   - 配套故障注入：服务器慢回/不回/5xx、传到一半断网、弱信号。看 MQTT 最长被挡多久，以及超时后 `MHTTPDEL` 是否清干净。
3. **P1 mcu go-back-N 加尾部丢包超时回退**（纵深防御）
   - ack 落后 rx_next 且连续 2 个请求没前进就回退。
   - 现在的 `ack<e2` + 空发送不计历史，在主机修好后不再锁死，但规则本身脆弱。
4. **P1 下行接收与上行发布的效率**（已完成：rv1106b `claude/xfer-diag-host` `40d360a`）
   - 空闲时小 URC 靠 XFER 每拍 47 B 慢慢收（约 0.34 s），可在 rx_unsent ≥ 约 100 B 时直接 BLK_DN。
   - 1.1 KB 应答写模组要约 0.7 s（BLK_UP 每块等 PHY_INT，约 9.7 ms 的 hold），值得查节拍或精简 0x0200 应答体。
5. **P1 异常恢复**
   - 4G 断网/弱信号、broker 踢线、模组重启（IPR 掉电不保存导致波特率失配）、mcu 复位（主程序 Worker 只在启动时开一次链路）、每日 3 点重启和看门狗重启后 4G 能否自动上线、冷启动上线时间。
6. **P2 构建可复现**（已完成：ac658 `d9df1c5`，见上文「mcu 编译」）
   - `ram.o` 规则补上对 `config.h`/`xcfg` 的依赖，并确认 `.pbap_buf` 该放哪（BT 关了但 libbtstack 仍被链接）。
   - 让干净编译 = 实测固件，固件信息里记录链接脚本来源。
7. **P2 业务语义**
   - req_id 为空的指令两路各执行一次（重启/OTA 有风险）。
   - 同一张图 WiFi 和 4G 各传一次（平台是否去重）。
   - 队列上限（上行 32 / 下行 16 / 图 2）在人流高峰下会丢。
   - 双发下的月流量估算。
8. **P2 现场可观测性**（已完成：rv1106b `claude/xfer-diag-host` `45cb83c`，每分钟一行 `ac658_health`，gap 日志 256 KB 轮转）
   - 主程序周期日志带上 `xfer_absorbed`、XFER 丢弃计数、发布等确认耗时，量产时能看出链路是否健康。
   - mcu 诊断环保留，可按需用 `AC658_XFER_DIAG=1` 读。
9. **P2 清理**
   - ubuntu 上 30 多个空闲 tmux 会话、`/tmp/rl20.py`。
   - 上位机 `/tmp` 里旧测试二进制（tmpfs 只剩约 4 MB）。
   - 本文的 worktree 已合并到 `4g-support` 并删除（2026-10-20）。

## 验收（默认生效 + 新固件 7b1fe2ef）

条件：`final_20261020_145754`，10 min，`claude/xfer-diag-host` 构建（修复默认开，只设 `AC658_XFER_DIAG=1`），mcu `fw=0x7B1FE2EF dirty=0 remain=0x227C`，参数同上。

| 指标 | 结果 |
| --- | --- |
| 0x0200 经 4G 往返，空闲 | p50 1.16 s / p90 1.44 s / max 2.2 s（n=21） |
| 片间应答 | p50 1.49 s / max 2.4 s（n=11） |
| 传完才应答 | p50 4.3 s / max 4.8 s（n=6）←「后续工作 2」 |
| 空闲时 mcu 滞留 | p50 0.30 s / max 0.46 s |
| 发布等 `+MQTTPUB`（0x0200 应答 / 抓拍应答） | p50 62 ms / 64 ms，max 81 ms / 77 ms |
| 4G 传图 | 20/20 成功，回读 MD5 与 WiFi 同一帧 20/20 一致，0 失败 |
| 卡顿 dump / 丢弃 XFER 数据帧 / mcu 回退 / absorb | 0 / 1 / 1 / 187 |
| WiFi 往返（对照） | p50 78 ms |

去掉逐帧串口日志后没看到回归。它单独带来多少收益没有单独测（主要矛盾是上面的死锁）。
