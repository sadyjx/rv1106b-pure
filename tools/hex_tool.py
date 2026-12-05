#!/usr/bin/env python3
"""
HexProto 命令测试工具
用法:
  python3 hex_tool.py                          # 交互模式，逐条发送命令
  python3 hex_tool.py 03 01                    # 发送 set_in_eg_out，payload=01
  python3 hex_tool.py 07 09 74 65 73 74        # 发送 set_wifi_config, ssid_len=9, ssid="test"
  python3 hex_tool.py --shell                  # 进入交互 shell
  python3 hex_tool.py --list                   # 列出所有命令

数据格式:
  HEAD(AA55) | ID(1B) | Len(1B) | Type(02) | Data(NB) | CS(1B)
  Data 首字节为命令枚举值，后续为 payload

透传 (Type=0x03):
  python3 hex_tool.py --tp 68 65 6c 6c 6f       # 发送透传帧, data="hello"
  python3 hex_tool.py --listen 10               # 监听设备 TCP 6789 10 秒(验证 MQTT 0700 下行)
"""
import socket, subprocess, sys, json, os, time

# ======================== 配置 ========================
DEVICE_PORT = 6789
FORWARD_PORT = 16789
CONFIG_PATH = "/userdata/config.json"
ADB_SERIAL = subprocess.run(["adb", "devices"], capture_output=True, text=True).stdout.strip().split('\n')[1].split('\t')[0] if len(subprocess.run(["adb", "devices"], capture_output=True, text=True).stdout.strip().split('\n')) > 1 else None

HEAD = b'\xAA\x55'

CMDS = {
    "00": ("identify",        "LED 闪烁 3 次 (需要 ~1.8s)",           []),
    "01": ("reset_cnt",       "重置计数器",                          []),
    "02": ("heart_beat",      "心跳",                               []),
    "03": ("set_in_eg_out",   "设置入出口模式",                       ["enable: 01=是, 02=否"]),
    "04": ("set_in_out",      "设置进出计数",                         ["in_hi in_lo out_hi out_lo, 如 00 00 00 00"]),
    "05": ("led_ctrl",        "LED 开关",                            ["enable: 01=开, 02=关"]),
    "06": ("wifi_switch",     "WiFi 模式切换",                        ["mode: 00=STA, 非0=AP"]),
    "07": ("set_wifi_config", "设置 WiFi 账号密码",                   ["ssid_len(hex) + ssid + password, 如 04 74 65 73 74 31 32 33 34 表示 ssid=test,pass=1234"]),
    "08": ("set_box_id",      "设置 box_id",                         ["box_id(hex), 如 00"]),
    "09": ("set_camera_scan", "摄像头扫描开关",                        ["enable: 01=开, 02=关"]),
}


# ======================== 工具函数 ========================
def cs(data):
    return sum(data) & 0xFF

def build(box_id, cmd_id, payload=b'', typ=0x02):
    data = bytes([cmd_id]) + payload
    plen = 6 + len(data)
    body = bytearray(HEAD + bytes([box_id, plen, typ]) + data)
    body.append(cs(body))
    return bytes(body)

def build_transparent(box_id, data):
    """透传帧: Type=0x03, Data 直接为透传内容(无命令枚举)"""
    plen = 6 + len(data)
    body = bytearray(HEAD + bytes([box_id, plen, 0x03]) + data)
    body.append(cs(body))
    return bytes(body)

def parse_raw(raw):
    """从字节流中提取所有 HexProto 包"""
    pkts = []
    i = 0
    while i <= len(raw) - 6:
        if raw[i:i+2] == HEAD:
            plen = raw[i+3]
            if plen >= 6 and len(raw) - i >= plen:
                if cs(raw[i:i+plen-1]) == raw[i+plen-1]:
                    pkts.append(raw[i:i+plen])
                    i += plen
                    continue
        i += 1
    return pkts

def fmt_pkt(raw, label):
    b = raw
    hex_str = ' '.join(f"{x:02x}" for x in b)
    typ = {0x02: "CMD", 0x82: "CMD_RESP", 0x01: "QUERY", 0x81: "QUERY_RESP",
           0x03: "TRANSP", 0x83: "TRANSP_RESP"}.get(b[4], f"0x{b[4]:02x}")
    csm = "✓" if cs(b[:-1]) == b[-1] else "✗"
    return f"  {label}: {hex_str}\n       HEAD={b[0]:02x} {b[1]:02x}  ID={b[2]:02x}  Len={b[3]}(0x{b[3]:02x})  Type={typ}  Data={b[5:-1].hex(' ') or '(空)'}  CS=0x{b[-1]:02x} [{csm}]"

def get_box_id():
    try:
        raw = subprocess.run(["adb", "-s", ADB_SERIAL, "shell", f"cat {CONFIG_PATH}"], capture_output=True, text=True, timeout=5).stdout
        cfg = json.loads(raw)
        return cfg.get("box_id", 0)
    except:
        return 0

def setup_forward():
    subprocess.run(f"adb forward --remove tcp:{FORWARD_PORT}", shell=True, capture_output=True)
    subprocess.run(f"adb forward tcp:{FORWARD_PORT} tcp:{DEVICE_PORT}", shell=True, capture_output=True)

def send_cmd(box_id, cmd_id, payload, tout=3.0):
    pkt = build(box_id, cmd_id, payload)
    print(fmt_pkt(pkt, "SEND"))
    
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(tout)
    try:
        s.connect(("127.0.0.1", FORWARD_PORT))
        s.sendall(pkt)

        # 等待第一条响应
        resp = b''
        try:
            c = s.recv(4096)
            if c:
                resp += c
        except socket.timeout:
            pass

        # 响应已到，快速收尾 (<100ms)
        s.settimeout(0.1)
        t0 = time.time()
        while time.time() - t0 < 0.5:
            try:
                c = s.recv(4096)
                if not c:
                    break
                resp += c
            except socket.timeout:
                break
        
        if resp:
            pkts = parse_raw(resp)
            if pkts:
                for p in pkts:
                    print(fmt_pkt(p, "RECV"))
            else:
                print(f"  RECV: {resp.hex(' ')}  (非 HexProto 包)")
        else:
            print(f"  RECV: (超时/无响应)")
        print()
    except Exception as e:
        print(f"  ERROR: {e}\n")
    finally:
        s.close()


def send_transparent(box_id, data, tout=3.0):
    """发送透传帧 (Type=0x03), data 为原始字节"""
    pkt = build_transparent(box_id, data)
    print(fmt_pkt(pkt, "SEND-TP"))
    send_raw(pkt, tout)

def send_raw(pkt, tout=3.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(tout)
    try:
        s.connect(("127.0.0.1", FORWARD_PORT))
        s.sendall(pkt)
        resp = b''
        try:
            c = s.recv(4096)
            if c:
                resp += c
        except socket.timeout:
            pass
        s.settimeout(0.1)
        t0 = time.time()
        while time.time() - t0 < 0.5:
            try:
                c = s.recv(4096)
                if not c:
                    break
                resp += c
            except socket.timeout:
                break
        if resp:
            pkts = parse_raw(resp)
            if pkts:
                for p in pkts:
                    print(fmt_pkt(p, "RECV"))
            else:
                print(f"  RECV: {resp.hex(' ')}  (非 HexProto 包)")
        else:
            print(f"  RECV: (超时/无响应)")
        print()
    except Exception as e:
        print(f"  ERROR: {e}\n")
    finally:
        s.close()

def listen(duration=10.0):
    """连接设备 TCP 6789 持续收包 duration 秒, 用于验证 MQTT 0700 下行透传"""
    print(f"  [LISTEN] 监听设备 TCP:{DEVICE_PORT} {duration}s ... (Ctrl-C 退出)")
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(0.5)
    try:
        s.connect(("127.0.0.1", FORWARD_PORT))
        buf = b''
        t0 = time.time()
        while time.time() - t0 < duration:
            try:
                c = s.recv(4096)
                if not c:
                    break
                buf += c
                pkts = parse_raw(buf)
                for p in pkts:
                    print(fmt_pkt(p, "RECV"))
                if pkts:
                    buf = b''
            except socket.timeout:
                continue
        print(f"  [LISTEN] 结束, 共收到 {len(buf)} bytes 未解析数据")
    except KeyboardInterrupt:
        print(f"\n  [LISTEN] 手动停止")
    except Exception as e:
        print(f"  ERROR: {e}")
    finally:
        s.close()


# ======================== 交互 shell ========================
def interactive(box_id):
    print(f"\n  box_id = {box_id} (0x{box_id:02x})")
    print(f"  输入: <命令> [payload...]")
    print(f"  例:  03 01          → set_in_eg_out enable=1")
    print(f"  例:  07 09 74 65 73 74 5f 73 73 69 64 74 65 73 74 5f 70 61 73 73")
    print(f"        → set_wifi_config ssid_len=9 ssid=test_ssid pass=test_pass")
    print(f"  命令: list | box <id> | tp <hex...> | listen <sec> | quit\n")

    while True:
        try:
            line = input("  hex> ").strip()
        except (EOFError, KeyboardInterrupt):
            print("\n  Bye.")
            break
        
        if not line:
            continue
        
        parts = line.split()
        cmd = parts[0].lower()

        if cmd == "quit" or cmd == "q":
            break
        elif cmd == "list":
            for k, (name, desc, args) in CMDS.items():
                print(f"  {k}  {name:<18} {desc}")
                for a in args:
                    print(f"      {a}")
            print()
        elif cmd == "box":
            if len(parts) > 1:
                try:
                    box_id = int(parts[1]) & 0xFF
                    print(f"  box_id → {box_id} (0x{box_id:02x})\n")
                except:
                    print("  无效的 box_id\n")
            else:
                print(f"  box_id = {box_id} (0x{box_id:02x})\n")
        elif cmd == "tp" or cmd == "transparent":
            data = bytes(int(x, 16) for x in parts[1:]) if len(parts) > 1 else b''
            print(f"\n  [transparent] 发送透传帧 data={data.hex(' ') or '(空)'}")
            try:
                send_transparent(box_id, data)
            except Exception as e:
                print(f"  ERROR: {e}\n")
        elif cmd == "listen":
            dur = float(parts[1]) if len(parts) > 1 else 10.0
            listen(dur)
        elif cmd.startswith("0x"):
            cmd = cmd[2:]
            pass
        elif cmd in CMDS:
            cmd_id = int(cmd, 16)
            name, desc, _ = CMDS[cmd]
            payload = bytes(int(x, 16) for x in parts[1:]) if len(parts) > 1 else b''
            print(f"\n  [{name}] {desc}")
            try:
                send_cmd(box_id, cmd_id, payload)
            except Exception as e:
                print(f"  ERROR: {e}\n")
        else:
            print(f"  未知命令 '{cmd}'，输入 list 查看\n")


# ======================== 一次性模式 ========================
def one_shot(box_id, cmd_hex, payload_strs):
    cmd_id = int(cmd_hex, 16)
    payload = bytes(int(x, 16) for x in payload_strs) if payload_strs else b''
    name = CMDS.get(cmd_hex, (f"0x{cmd_hex}","",[]))[0]
    print(f"[{name}]")
    send_cmd(box_id, cmd_id, payload)


# ======================== main ========================
def main():
    box_id = get_box_id()
    setup_forward()

    if len(sys.argv) == 1 or "--shell" in sys.argv or "-s" in sys.argv:
        # 交互模式
        print("=" * 60)
        print("HexProto 命令测试工具")
        print(f"  设备: {ADB_SERIAL}  TCP={DEVICE_PORT}  forward={FORWARD_PORT}")
        print("=" * 60)
        interactive(box_id)

    elif "--list" in sys.argv or "-l" in sys.argv:
        for k, (name, desc, args) in CMDS.items():
            print(f"  {k}  {name:<18} {desc}")
            for a in args:
                print(f"      {a}")

    elif "--tp" in sys.argv or "--transparent" in sys.argv:
        # 发送透传帧: python3 hex_tool.py --tp 68 65 6c 6c 6f
        idx = sys.argv.index("--tp") if "--tp" in sys.argv else sys.argv.index("--transparent")
        data = bytes(int(x, 16) for x in sys.argv[idx + 1:])
        print(f"box_id={box_id} (0x{box_id:02x})  device={ADB_SERIAL}")
        print(f"[transparent] data={data.hex(' ') or '(空)'}")
        send_transparent(box_id, data)

    elif "--listen" in sys.argv:
        idx = sys.argv.index("--listen")
        dur = float(sys.argv[idx + 1]) if len(sys.argv) > idx + 1 else 10.0
        listen(dur)

    else:
        # 一次性模式: python3 hex_tool.py <cmd_hex> [payload_hex...]
        cmd_hex = sys.argv[1]
        payload_strs = sys.argv[2:]
        print(f"box_id={box_id} (0x{box_id:02x})  device={ADB_SERIAL}")
        one_shot(box_id, cmd_hex, payload_strs)


if __name__ == "__main__":
    main()
