#!/bin/sh

# 1. 打开 WDT_NS 的 PCLK/TCLK
io -4 0x20000808 0x00030000

# 2. 释放 WDT_NS reset
io -4 0x20000a08 0x00030000

# 3. 设置超时时间：TOP=12，约 11.18 秒
# TORR = TOP | (TOP << 4) = 0x0c | 0xc0 = 0xcc
io -4 0x208d0004 0x000000cc

# 4. 启动前先喂一次
io -4 0x208d000c 0x00000076

# 5. 启动 WDT，reset 模式
io -4 0x208d0000 0x00000001

#喂狗

io -4 0x208d000c 0x00000076

#持续喂狗示例：

while true; do
    io -4 0x208d000c 0x00000076
    sleep 5
done
