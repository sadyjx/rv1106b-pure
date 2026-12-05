# 工作基线（AC658 v2 / ARMGO）

## Git tag `v2-armgo-67k`

- 指向 commit **`8c2cc9a`**（`fix: --wait-int 默认电平轮询，边沿后可 settle`）。
- 名字里的 **67k 不准确**：当时约 67 KB/s 的读数很可能是在 **f383d835** 固件上测的。板上 `STATUS` 里的 `fw=` 字段**不可靠**；区分固件请用 AC658 调试口 COM3 的 **`remain`**：
  - **cad77e95**（干净 cad77）：`remain = 0x4984`
  - **f383d835**：`remain = 0x373C`

## 当前推荐工作基线

| 组件 | 版本 |
|------|------|
| 658 固件 | **cad77e95**（COM3 `remain=0x4984`） |
| 主机探针 commit | **`8c2cc9a`**（或该 tag） |

运行 BLK_UP ARMGO 压测时**必须**同时带上：

- `--wait-int`（默认电平轮询 GPIO41）
- `--xfer-delay-ms 1`

从 **`a3185b9`** 起，仅写 `--wait-int` 会把每次 SPI 传输前的 Pace 设为 **0 ms**。在 **cad77** 上 FLUSH/控制帧容易出现 **miso_magic**，整轮 **0/200**。显式 `--xfer-delay-ms 1` 恢复名义 1 ms 间隔，会话才能稳定起来。

### 示例：200×2044 ARMGO（100 kHz 控制 / 1 MHz DMA）

交叉编译（产物默认 `/tmp/ac658_spi_probe`）：

```bash
make -C tools/ac658_spi_probe OUT=/tmp/ac658_spi_probe
```

板上（主程序勿与探针争用 `/dev/spidev0.0`；IOMUX `0x20180028` 需为 GPIO，约 `0x00005000`）：

```bash
/tmp/ac658_spi_probe \
  --blk-up --len 2044 -n 200 \
  --blk-armgo --wait-int --xfer-delay-ms 1 \
  -d /dev/spidev0.0 -s 100000 --dma-hz 1000000
```

`--blk-armgo` 可省略（v2 默认即为 ARMGO）。`--gap` 默认 **50** ms，一般不必改。

## 2026-10-10 实测（cad77e95，主程序已停，独占 SPI）

探针 **`8c2cc9a`**，`--wait-int --xfer-delay-ms 1`，连跑 5 轮 200×2044：

- 吞吐约 **50 KB/s**（墙钟约 8–9 s/轮，块均约 40–45 ms）。
- **首轮常见 199/200**（第 0 块 `OFFSET`、`fallback=1` 一类）；**软复位后**可回到 **200/200**。
- 5 轮内**未出现**此前那种 Start/FLUSH 级 **会话全挂（0/200）**；汇总里 **miso_magic=0**。

## 历史参考（非当前基线）

| 组合 | 备注 |
|------|------|
| **`c3849b7` + cad77 + `--wait-int --gap 1`** | 2026-10-09 曾测 **61571 B/s、200/200**（见 worker `/tmp/hscad_c384/AG200.out`），但稳定性波动大（同配置也有 199/200、偶发全挂）。 |
| **`8c2cc9a` 仅 `--wait-int`（无 xfer-delay）** | cad77 上易 FLUSH **miso_magic**，**0/200**。 |

较新的探针 commit（如 `8d3d21e` 边沿等待等）用于实验，**不以 tag `v2-armgo-67k` 为准**；稳定性对照仍以 **`8c2cc9a` + `--xfer-delay-ms 1`** 为工作基线。
