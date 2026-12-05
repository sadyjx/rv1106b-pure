# AC658 SPI 联调

RV1106 做主机，设备节点 `/dev/spidev0.0`（SPI0_M0）。默认 mode 0、8 位、MSB、100 kHz（`ac658_speed_hz` / 测试工具 `-s` 可改）。一次 CS 拉低是一帧。两次 CS 事务至少间隔 1 ms。主程序默认不开这条链路。

## 接线

CON8 按同名对接。主机 MOSI 接从机 DI（PF2），主机 MISO 接从机 DO（PF1）。MISO 读回来全是 `00` 或 `FF` 时，先查这两根线，再看从机有没有上电、CS 有没有跟着拉低。

## IO 电平

SPI0_M0 走 GPIO2：CLK = GPIO2_B0，MOSI = GPIO2_B1，CS0 = GPIO2_B2，MISO = GPIO2_B3。对端 AB5682C 是 3.3V。

GPIO2 这组引脚的 IO 电源域是 3.3V 还是 1.8V：**未确认**。SDK 的 `rv1106b` / `rv1103b` 设备树和板上 `/proc/device-tree` 都没有 `io-domains` 或 `pmu-io-domains`。`pinctrl/gpio@20840000` 下面也没有 supply。内核 `io-domain` 驱动没有 rv1106 / rv1103b 的 compatible。板上同时有 `vcc_1v8`（1.8V）和 `vcc_3v3`（3.3V），但都没有绑到 GPIO2。没有主板原理图，不能从现有设备树判断这组脚的电平。接 3.3V 从机之前要先用万用表或原理图确认。

## 先用测试工具，不动主程序

工具不进主程序的 CMake 目标，编译结果写到 `/tmp`，不会被 `adb push` 到 `/userdata`。

```sh
cd /home/yjx/rv1106b/rv1106b
make -C tools/ac658_spi_probe
adb -s 7e75af16f36c01db push /tmp/ac658_spi_probe /tmp/ac658_spi_probe
adb -s 7e75af16f36c01db shell chmod +x /tmp/ac658_spi_probe
adb -s 7e75af16f36c01db shell /tmp/ac658_spi_probe -n 2 -w 1000
```

- 退出码 0：MISO 是 `A1 B2 C3 D4` 的某个循环移位。
- 退出码 2：时钟出去了，但回显不是这个图案。全 `00` 或全 `FF` 先查 CON8 上主机 MOSI↔从机 DI（PF2）、主机 MISO↔从机 DO（PF1）。
- 退出码 1：打不开 `/dev/spidev0.0`，ioctl 失败，或 `--pub` 的文本不合法。

然后在这台 worker 上看订阅日志：

```sh
tail -n 20 /tmp/ac658-mqtt-sub.log
```

主题 `watch/ab5682c/data`，一行形如 `n=<计数> f=<帧号> l=<长度> <hex>`。演示帧发出去的内容是 `9F 00 01 00`。从机最少 300 ms 才发一条，所以 `-w` 不要小于 300。

正式协议的回复在下一次事务的 MISO 上：seq 与请求相同，成功时 cmd 为 `请求 | 0x80`（PING 是 `0x81`）。第一次还没有上一拍请求，对不上是正常的。`cmd=0` 是空帧，CRC 错只打印丢弃，不把这次传输判失败。`cmd=0xFF` 时打印 `data[0]` 的错误码名字。`-n` 要比发出去的帧数多 1，最后一拍把上一条回复时钟出来。

```sh
adb -s 7e75af16f36c01db shell /tmp/ac658_spi_probe --ping -n 2 -w 1000
adb -s 7e75af16f36c01db shell /tmp/ac658_spi_probe --status -n 2 -w 1000
adb -s 7e75af16f36c01db shell /tmp/ac658_spi_probe --pub 'in=1 out=0' -n 2 -w 1000
```

`--status` 只在第一拍发 STATUS，后面的拍发 PING，用来把 16 字节状态时钟出来。`--pub` 用默认 topic `watch/ab5682c/data`（载荷第一个字节是 0）。TEXT 只能是可打印 ASCII，不能含 `"` 和 `\`，否则工具直接退出码 1，不打开设备。正文超过 54 字节时拆成 BULK，这些分片仍按 `-w` 连续发出（不短于 1 ms），整段算一条 PUB。下一条 PUB 至少再隔 350 ms。后面用来时钟回复的 PING 不受这 350 ms 限制。工具不根据 BUSY 重发；要看完最后一拍回复，`-n` 至少是分片数加 1。

## 主程序

`config.json` 里默认 `enable_ac658` 为 0，不打开 spidev，人数统计和 RTSP 保持原样。要挂进主程序时再改配置并重启进程（不要为了这项去重启板子）：

```json
"enable_ac658": 1,
"ac658_mode": 0,
"ac658_speed_hz": 100000,
"ac658_interval_ms": 1000,
"ac658_pub_gap_ms": 350,
"ac658_int_gpio": -1,
"ac658_rst_gpio": -1,
"ac658_device": "/dev/spidev0.0"
```

`enable_ac658` 为 1 时，主程序改走 v2 AT 会话，独占 `ac658_device`（默认 `/dev/spidev0.0`）。探针不能再打开这个节点，要先停掉主程序。默认仍是 0，人数统计和 RTSP 不碰 SPI。

打开之后：

- 短 JSON 上报（进出 0x0101、遮挡解除 0x0710、上线 0x0100、扫描、透传、OTA）走原来的 WiFi MQTT，同时入队到 658。658 连 `config` 里的云端 host（`GetClIp()`）端口 31193，上行主题 `/hc/cl/{project_code}`，client id 在 WiFi 的后面加 `_4g`。WiFi 失败只打日志，658 仍入队；658 失败同样只打日志。host 为空则不 BringUp，并打 `[AC658 dual] skip bring-up`。
- 进出在 WiFi 上仍发到移动端 `/hc/mo/...`。658 这条蜂窝会话只有云端主题，所以同一份 0x0101 JSON 会发到 `/hc/cl/...`。
- 传图：WiFi 原 HTTP multipart 照旧，同时把同一 URL、同一 `count_img` 文件交给 658 `HttpSession::PostChunked`。URL 里的 `"` 和 `\` 会改成 `%22` / `%5C`，避免 AT 引号被打断。没 host、URL 空、文件打不开，打日志并跳过 658，不编地址。块间不抽 MQTT。658 要等本次 MQTT 订阅成功才发 HTTP（订阅成功说明 PDP 已经起来）。
- 平台下行：658 收到的 payload 进现有 `msg_method`。和 WiFi 下行用 `req_id` 去重，最近 32 条；先到的一侧执行并只从这一侧回包。`req_id` 为空时不去重，两条都会执行。传图过程中下行只排队，传完再处理。
- v1 的 `in=` / `occluded=` 文本不再占用 SPI，也不送上云端 topic。遮挡发生仍只传图，不新增 0x0710。遮挡解除的 0x0710 在云端 MQTT 对象还没建出来时会跳过并打日志。
- 双发 blk-up 始终等 PHY_INT。脚是驱动里的 GPIO1_B1（Linux gpio41），不是 `ac658_int_gpio` 的数值；第一次等待时把 IOMUX `0x20180028` 的 [7:4] 写成 GPIO。`ac658_int_gpio` 缺省 -1 只沿用 v1「不采样」，不再关掉这条等待。SPI 打不开每 5 秒重试，WiFi 路径继续跑。

`ac658_mode` 仍留在配置里。v1 演示回显 / 正式 PUB 循环在主程序里不再启动。

改这些键不会走云端全量配置。进程要重新拉起来才会读到新值。

编译主程序时不要用仓库里的 `./build.sh`：它会写 `build/`、`install/`，并且 CMake 在链接后执行 `adb push` 到 `/userdata`。放到临时目录，并用一个不会真的连板子的 `adb`：

```sh
mkdir -p /tmp/rv1106b-fakebin /tmp/rv1106b-ac658-build
printf '%s\n' '#!/bin/sh' 'echo "BLOCKED $*" >> /tmp/rv1106b-ac658-adb.log' 'exit 0' > /tmp/rv1106b-fakebin/adb
chmod +x /tmp/rv1106b-fakebin/adb
cd /tmp/rv1106b-ac658-build
PATH="/tmp/rv1106b-fakebin:$PATH" cmake /home/yjx/rv1106b/rv1106b
PATH="/tmp/rv1106b-fakebin:$PATH" make -j"$(nproc)" rv1106b_rtsp_yolov5
```

不要 `make install`。确认 `/tmp/rv1106b-ac658-adb.log` 里只有被拦住的 push，板子上的 `/userdata/rv1106b_rtsp_yolov5` 没有被换掉。

## CRC16

正式帧使用 CRC-16/CCITT-FALSE：

- 多项式 `0x1021`
- 初值 `0xFFFF`
- 输入不反转，输出不反转
- 结果不异或（xorout = 0）
- 校验范围是帧头加数据区，也就是字节 0..61。8 字节帧头之后的数据区固定 54 字节，没用到的字节填 0，这些 0 也参与校验。最后 2 字节 CRC 本身不参与。
- CRC 按大端放在字节 62、63：高字节在前。标准校验值 `0x29B1` 在线上就是 `29 B1`。ASCII `"123456789"` 的结果是 `0x29B1`。

序号（字节 4..5）和长度（字节 6..7）同样是大端，高字节在前。

## 回复

对端固件沿用上面的帧格式、CRC 和 BULK，另外三条：

- 回复帧的 seq 与请求相同。`cmd = 请求 cmd | 0x80`。PING（1）的回复是 `0x81`。主机按 seq 和 cmd 一起核对。
- 出错时 `cmd=0xFF`，数据区第 1 字节是错误码。主机把这个错误码记到日志。seq 对不上时也记下错误码，但不把链路判死。
- 从机没有数据时回 `cmd=0` 的空帧，CRC 照常计算。主机忽略这种帧。CRC 不对的帧丢掉并计数，不当成链路故障。

回复出现在下一次 CS 事务的 MISO 上。两次事务之间至少 1 ms。默认时钟 100 kHz。

错误码（`cmd=0xFF`，载荷长度 1，`data[0]`）：

| 码 | 名字 | 含义 |
| --- | --- | --- |
| 1 | BAD_CMD | 不认识的命令 |
| 2 | BAD_LEN | 长度和这条命令的布局对不上 |
| 3 | BUSY | 上一条 MQTT 还没交给模块，或分片缓冲还被占用 |
| 4 | BULK | 分片头非法、最后一片标志不对、或同一序号内容冲突 |
| 5 | TOO_BIG | 拼起来超过 2048 字节 |
| 6 | PARAM | topic 或 payload 含有不能放进 AT 行的字节 |

主机在发出 PUB 之前就拒绝非可打印 ASCII，以及 `"` 和 `\`，并打日志。短帧、坏魔数、坏版本、坏长度、坏 CRC 从机不回 `0xFF`，主机只丢弃并计数。

## PUB

载荷：`data[0]` 是 topic 长度，接着 topic，再是 payload。`len == 0` 或 `data[0] == 0` 都用默认 topic `watch/ab5682c/data`。topic 最长 63 字节。topic 和 payload 只能是 `0x20..0x7E`，且不能含 `"` 和 `\`。放得进 54 字节就一帧 PUB，否则拆成 BULK。拼完的上限是 2048 字节。

下面是 v1 PUB 帧的格式，探针和旧循环仍按这个发。主程序在 `enable_ac658=1` 时不再走这条，JPEG 走 HTTP AT。v1 队列最多留 8 条，满了丢掉最新的。从机 MQTT 队列深度是 1。

两条 PUB 之间至少隔 `ac658_pub_gap_ms`，默认 350 ms。BULK 的多片算同一条，分片之间不加这 350 ms。间隔从上一条被收下（最后一片回复匹配）算到下一条的第一片发出。PING / STATUS 不受这 350 ms 限制，两次 CS 仍至少 1 ms，轮询间隔仍是 `ac658_interval_ms`。

主机发出一片 PUB/BULK 后，先插一拍 PING 或 STATUS，看到这一片的回复再发下一片。收到 BUSY 时把原文放回队首，约 100 ms 后再发，这次重发不套用 350 ms。CRC 丢弃、其它丢弃或空帧也放回队首。其它 `0xFF` 或 seq/cmd 对不上则丢掉并记日志。SPI 收下不等于 broker 已经确认。

## BULK

载荷前 6 字节是 `flags msg_id index count`（index/count 为 uint16 大端，flags bit0 表示最后一片），后面最多 48 字节。非最后一片必须是 48 字节。片可以乱序。同一 index 再来一次、数据相同，忽略；数据不同，整条失败。重组结果超过 2048 字节则拒绝。

## STATUS

成功回复固定 16 字节，多字节字段是大端：

| 偏移 | 字段 |
| --- | --- |
| 0 | 链路：0 开机，1 等 SIM，2 等注网，3 等 PDP，4 正在连 MQTT，5 MQTT 已连，6 失败 |
| 1 | MQTT 已连则为 1 |
| 2 | CSQ rssi，0..31 或 99；还没查过是 `0xFF` |
| 3 | CSQ ber；还没查过是 `0xFF` |
| 4..5 | 通过校验的帧数，饱和在 65535 |
| 6..7 | 短帧或超长帧 |
| 8..9 | CRC 错 |
| 10..11 | 魔数 / 版本 / 长度错 |
| 12..13 | 分片作废、下行队列满等丢弃 |
| 14 | 下行队列里还有几条（0..2） |
| 15 | bit0：MQTT 发送排队中 |

## 和从机文档仍不一致的地方

- 主机不发 CFG、DOWN。从机 CFG 只留下最多 16 字节，回复两字节（0 表示没写进模块，第二字节是留下的长度）。DOWN 订的是 `watch/ab5682c/down`。
- 从机 PHY_INT 是 PB5、高有效，PHY_RST 是 PA4、低有效。这两根在 RV1106 上的 GPIO 号还没有，配置默认 -1：INT 不采样，RST 不碰。
- GPIO2 的 IO 电平仍是**未确认**。
- 主机 `ReassembleBulk` 是整批检查：缺片，或同一批里 msg_id / count 不一致，直接失败。从机是边收边拼，msg_id 或 count 变了会丢掉未完成的那条，从新片重新开始。单片结束位置超过 2048 时，从机立刻回 TOO_BIG；主机要等这一批凑齐后才按总长度拒绝。
- 从机模块自己两条 MQTT 至少隔 300 ms。主机另按 `ac658_pub_gap_ms`（默认 350 ms）限速，BUSY 仍会在约 100 ms 后重发。分片报错是整批检查还是边收边拼，两边不要求对齐。
- 从机下行 URC 取最后一个逗号后面的内容，载荷里再有逗号会切错。这是从机待模块核对的行为，主机没有 DOWN。

## 还没和硬件对过的假设

- 命令号：PING=1，STATUS=2，PUB=3，CFG=4，DOWN=5，BULK=6。版本号固定 1。这些和从机文档一致，但这条链路还没在板上对过。
- INT 按高有效、上升沿。配了 GPIO 时沿到了就发；一个间隔内没有沿，到点仍发一帧。RST 按低有效；配了 GPIO 时只拉高，启动不发复位脉冲。
- 设备树里 SPI 速率上限是 5 MHz。演示从机没接过，之前空板上的 RX 是 `00 00 00 00`。
