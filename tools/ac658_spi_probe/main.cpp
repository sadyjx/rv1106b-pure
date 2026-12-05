#include "ac658_frame.hpp"
#include "ac658_spi.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <getopt.h>
#include <time.h>
#include <unistd.h>

#include <fstream>

namespace {

void Usage(const char* argv0)
{
    std::fprintf(stderr,
                 "usage: %s [-d device] [-s hz] [-n count] [-w ms] [--ping|--status|--pub TEXT|--e2e|--down|--img]\n"
                 "  -s  控制帧 SPI 时钟，默认 100000（100 kHz）。\n"
                 "  -w  两次 CS 之间的间隔，默认 1000 ms，小于 1 ms 会抬到 1 ms。\n"
                 "      --img 不用这个默认值（1000 ms 在这块板上会卡住）。没写 --gap 时图像步骤间隔是 50 ms。\n"
                 "  默认发演示帧 9F 00 01 00，并检查 MISO 是否为 A1 B2 C3 D4 的循环移位。\n"
                 "  --ping    64 字节 PING，下一拍应对上 seq 且 cmd=0x81。\n"
                 "  --status  发 STATUS，下一拍解析 16 字节状态。\n"
                 "  --pub TEXT  用默认 topic 发 PUB。TEXT 只能是可打印 ASCII，不能含 \" 和 \\。\n"
                 "  --e2e     发一条 e2e seq=N t=<unix秒> 的 PUB，下一拍核对 0x83 空应答，并打印 token。\n"
                 "            -n 是条数。两条之间至少隔 350 ms。SPI 的 0x83 只表示 658 收下，broker 回执看调试口。\n"
                 "  --down    取一条下行。下一拍 payload 为空表示队列空；有字节则打印 hex 和可打印文本。\n"
                 "  --img     半双工 DMA 收图：ARM → 等 → GO → 等 → 原始字节 → 等 → PING 取结果。\n"
                 "            -n 是循环次数。--len 默认 256，最大 2047。--img-hz 是图像段时钟，默认跟 -s。\n"
                 "            --gap ms 代替 PHY_INT（本工具不读 GPIO）。--file 取文件前 len 字节，否则按序号生成。\n"
                 "  一条 PUB（多片 BULK 算一条）和下一条 PUB 至少隔 350ms。分片之间以及 PING/STATUS 只受 -w，且不短于 1ms。\n"
                 "  正式协议的回复在下一次事务里，所以 --ping/--status 的 -n 至少要比帧数多 1。\n"
                 "  退出码 0 传输成功（演示还要回显匹配，--img 要每轮 PASS），2 回显或收图不对，1 打不开设备、参数非法或 ioctl 失败。\n"
                 "  测完后对照本机 /tmp/ac658-mqtt-sub.log 里的 watch/ab5682c/data。收图不进 MQTT。\n",
                 argv0);
}

const char* ErrName(uint8_t code)
{
    switch (code) {
    case 1: return "BAD_CMD";
    case 2: return "BAD_LEN";
    case 3: return "BUSY";
    case 4: return "BULK";
    case 5: return "TOO_BIG";
    case 6: return "PARAM";
    case 7: return "IMG";
    default: return "UNKNOWN";
    }
}

void SleepMs(int ms)
{
    if (ms <= 0)
        return;
    // 这块板的 usleep / sleep_for 会偶发卡在 hrtimer 里几十秒。
    // 相对 CLOCK_MONOTONIC 不会跟着墙上时钟跳。
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == EINTR) {
    }
}

bool LoadImage(const char* path, int len, std::vector<uint8_t>* out, std::string* err)
{
    out->assign(static_cast<std::size_t>(len), 0);
    if (!path) {
        for (int i = 0; i < len; ++i)
            (*out)[static_cast<std::size_t>(i)] = static_cast<uint8_t>((i * 17 + 3) & 0xFF);
        return true;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *err = std::string("open ") + path;
        return false;
    }
    in.read(reinterpret_cast<char*>(out->data()), len);
    if (in.gcount() != len) {
        *err = "file shorter than --len";
        return false;
    }
    return true;
}

int RunImg(const char* device,
           uint32_t ctrl_hz,
           uint32_t img_hz,
           int loops,
           int gap_ms,
           int len,
           int msg_id,
           const char* file)
{
    using namespace Rv1106::Ac658;
    std::string err;
    std::vector<uint8_t> image;
    if (!LoadImage(file, len, &image, &err)) {
        std::fprintf(stderr, "img rejected: %s\n", err.c_str());
        return 1;
    }
    const uint16_t crc = Crc16CcittFalse(image.data(), image.size());
    std::printf("img len=%d crc=%04X ctrl=%u img_hz=%u gap=%dms loops=%d file=%s\n",
                len, crc, ctrl_hz, img_hz, gap_ms, loops, file ? file : "(generated)");
    std::printf("note: gap replaces PHY_INT; this probe does not read the INT gpio\n");

    SpiDev spi;
    const uint32_t open_hz = ctrl_hz > img_hz ? ctrl_hz : img_hz;
    if (!spi.Open(device, open_hz, &err)) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }

    int pass = 0;
    int fail = 0;
    for (int n = 0; n < loops; ++n) {
        const uint16_t arm_seq = static_cast<uint16_t>(n * 3 + 1);
        const uint16_t go_seq  = static_cast<uint16_t>(arm_seq + 1);
        const uint16_t ping_seq = static_cast<uint16_t>(arm_seq + 2);
        uint8_t arm_pl[10] = {
            1,
            static_cast<uint8_t>(msg_id),
            static_cast<uint8_t>(len >> 8),
            static_cast<uint8_t>(len & 0xFF),
            static_cast<uint8_t>(crc >> 8),
            static_cast<uint8_t>(crc & 0xFF),
            0, 0, 0, 1,
        };
        uint8_t go_pl[2] = {2, static_cast<uint8_t>(msg_id)};
        Frame arm;
        Frame go;
        Frame ping;
        arm.cmd = kCmdImg;
        arm.seq = arm_seq;
        arm.payload.assign(arm_pl, arm_pl + sizeof(arm_pl));
        go.cmd = kCmdImg;
        go.seq = go_seq;
        go.payload.assign(go_pl, go_pl + sizeof(go_pl));
        ping.cmd = kCmdPing;
        ping.seq = ping_seq;

        uint8_t tx[kFrameSize];
        uint8_t rx[kFrameSize];
        auto xfer_frame = [&](const Frame& frame, uint32_t hz, const char* tag) -> bool {
            if (!Encode(frame, tx, &err)) {
                std::fprintf(stderr, "encode failed: %s\n", err.c_str());
                return false;
            }
            std::memset(rx, 0, sizeof(rx));
            spi.set_speed_hz(hz);
            if (!spi.Transfer(tx, rx, kFrameSize, &err)) {
                std::fprintf(stderr, "transfer failed: %s\n", err.c_str());
                return false;
            }
            std::printf("loop %d %s tx: %s\nrx: %s\n", n, tag, ToHex(tx, kFrameSize).c_str(), ToHex(rx, kFrameSize).c_str());
            return true;
        };

        spi.set_speed_hz(ctrl_hz);
        if (!xfer_frame(arm, ctrl_hz, "ARM"))
            return 1;
        SleepMs(gap_ms);
        if (!xfer_frame(go, ctrl_hz, "GO"))
            return 1;
        RxResult ack = InterpretRx(rx, arm_seq, kCmdImg, true, &err);
        const bool ack_ok = ack.action == RxAction::kAccept && ack.frame.payload.size() >= 4 &&
                            ack.frame.payload[0] == 0 && ack.frame.payload[1] == static_cast<uint8_t>(msg_id);
        std::printf("loop %d arm_ack: %s cmd=0x%02X data0=%u\n",
                    n,
                    ack_ok ? "ok" : "bad",
                    ack.frame.cmd,
                    ack.frame.payload.empty() ? 0 : ack.frame.payload[0]);
        if (!ack_ok) {
            if (ack.action == RxAction::kLogError && ack.has_error_code)
                std::printf("loop %d FAIL code=%u %s\n", n, ack.error_code, ErrName(ack.error_code));
            else
                std::printf("loop %d FAIL arm ack missing (want cmd=0x87 data0=0). %s\n", n, err.c_str());
            ++fail;
            SleepMs(gap_ms);
            continue;
        }

        SleepMs(gap_ms);
        std::vector<uint8_t> junk(image.size());
        spi.set_speed_hz(img_hz);
        if (!spi.Transfer(image.data(), junk.data(), image.size(), &err)) {
            std::fprintf(stderr, "image transfer failed: %s\n", err.c_str());
            return 1;
        }
        const std::size_t show = image.size() < 8 ? image.size() : 8;
        std::printf("loop %d IMG tx len=%zu hz=%u head: %s\n",
                    n, image.size(), img_hz, ToHex(image.data(), show).c_str());
        SleepMs(gap_ms);

        if (!xfer_frame(ping, ctrl_hz, "PING"))
            return 1;
        RxResult got = InterpretRx(rx, go_seq, kCmdImg, true, &err);
        if (got.action == RxAction::kAccept && !got.frame.payload.empty() && got.frame.payload[0] == 0) {
            std::printf("loop %d PASS cmd=0x%02X seq=%u data0=0\n", n, got.frame.cmd, got.frame.seq);
            ++pass;
        } else if (got.action == RxAction::kAccept && got.frame.payload.size() >= 1 && got.frame.payload[0] == 2) {
            std::printf("loop %d FAIL crc data0=2\n", n);
            ++fail;
        } else if (got.action == RxAction::kLogError && got.has_error_code) {
            std::printf("loop %d FAIL code=%u %s\n", n, got.error_code, ErrName(got.error_code));
            ++fail;
        } else {
            std::printf("loop %d FAIL result cmd=0x%02X seq=%u %s\n",
                        n, got.frame.cmd, got.frame.seq, err.c_str());
            ++fail;
        }
        SleepMs(gap_ms);
    }
    std::printf("img summary pass=%d fail=%d\n", pass, fail);
    return fail ? 2 : 0;
}

void PrintReply(const Rv1106::Ac658::RxResult& got, uint8_t prev_cmd, const std::string& err)
{
    using namespace Rv1106::Ac658;
    switch (got.action) {
    case RxAction::kAccept:
        std::printf("reply: match seq=%u cmd=0x%02X len=%zu\n", got.frame.seq, got.frame.cmd, got.frame.payload.size());
        if (prev_cmd == kCmdStatus) {
            Status st;
            std::string st_err;
            if (!ParseStatus(got.frame.payload.data(), got.frame.payload.size(), &st, &st_err)) {
                std::printf("status: %s\n", st_err.c_str());
                break;
            }
            std::printf("status: link=%s mqtt=%u csq=%u/%u ok=%u size_err=%u crc=%u hdr=%u drop=%u down=%u flags=0x%02X\n",
                        LinkName(st.link),
                        st.mqtt_up,
                        st.csq_rssi,
                        st.csq_ber,
                        st.frames_ok,
                        st.frames_size,
                        st.crc_errors,
                        st.header_errors,
                        st.drops,
                        st.down_queued,
                        st.flags);
        }
        break;
    case RxAction::kIgnoreEmpty:
        std::printf("reply: empty cmd=0\n");
        break;
    case RxAction::kLogError:
        std::printf("reply: error seq=%u code=%s %s\n",
                    got.frame.seq,
                    got.has_error_code ? std::to_string(got.error_code).c_str() : "missing",
                    got.has_error_code ? ErrorName(got.error_code) : "");
        break;
    case RxAction::kDiscardCrc:
        std::printf("reply: crc discarded\n");
        break;
    case RxAction::kMismatch: {
        const std::string code = got.has_error_code ? " code=" + std::to_string(got.error_code) + " " + ErrorName(got.error_code) : "";
        std::printf("reply: mismatch seq=%u cmd=0x%02X%s\n", got.frame.seq, got.frame.cmd, code.c_str());
        break;
    }
    case RxAction::kNoRequest:
        std::printf("reply: no previous request yet cmd=0x%02X seq=%u\n", got.frame.cmd, got.frame.seq);
        break;
    case RxAction::kDiscardOther:
        std::printf("reply: discarded (%s)\n", err.c_str());
        break;
    }
}

bool XferPrint(Rv1106::Ac658::SpiDev& spi,
               const Rv1106::Ac658::Frame& frame,
               uint8_t* rx,
               std::string* err)
{
    uint8_t tx[Rv1106::Ac658::kFrameSize];
    if (!Rv1106::Ac658::Encode(frame, tx, err)) {
        std::fprintf(stderr, "encode failed: %s\n", err->c_str());
        return false;
    }
    if (!spi.Transfer(tx, rx, Rv1106::Ac658::kFrameSize, err)) {
        std::fprintf(stderr, "transfer failed: %s\n", err->c_str());
        return false;
    }
    std::printf("tx: %s\nrx: %s\n",
                Rv1106::Ac658::ToHex(tx, Rv1106::Ac658::kFrameSize).c_str(),
                Rv1106::Ac658::ToHex(rx, Rv1106::Ac658::kFrameSize).c_str());
    return true;
}

int RunE2E(const char* device, uint32_t speed, int repeats, int wait_ms)
{
    using namespace Rv1106::Ac658;
    std::string err;
    SpiDev      spi;
    if (!spi.Open(device, speed, &err)) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    int      fail     = 0;
    bool     have_req = false;
    uint16_t prev_seq = 0;
    uint8_t  prev_cmd = 0;
    int      gap      = wait_ms < kDefaultPubGapMs ? kDefaultPubGapMs : wait_ms;
    int      clock_ms = wait_ms < kMinCsGapMs ? kMinCsGapMs : wait_ms;
    std::printf("dev=%s mode=0 bits=8 speed=%u e2e repeats=%d gap=%d\n", device, speed, repeats, gap);
    for (int i = 0; i < repeats; ++i) {
        if (i > 0)
            SleepMs(gap);
        char text[80];
        const long now = static_cast<long>(time(nullptr));
        std::snprintf(text, sizeof(text), "e2e seq=%d t=%ld", i + 1, now);
        std::vector<Frame> planned;
        if (!PlanPublish("", text, 1, &planned, &err) || planned.size() != 1) {
            std::fprintf(stderr, "e2e rejected: %s\n", err.c_str());
            return 1;
        }
        std::printf("e2e token: %s\n", text);
        Frame pub = planned[0];
        pub.seq   = static_cast<uint16_t>(i * 2 + 1);
        uint8_t rx[kFrameSize] = {};
        if (!XferPrint(spi, pub, rx, &err))
            return 1;
        PrintReply(InterpretRx(rx, prev_seq, prev_cmd, have_req, &err), prev_cmd, err);
        prev_seq = pub.seq;
        prev_cmd = pub.cmd;
        have_req = true;
        SleepMs(clock_ms);
        Frame ping;
        ping.cmd = kCmdPing;
        ping.seq = static_cast<uint16_t>(pub.seq + 1);
        if (!XferPrint(spi, ping, rx, &err))
            return 1;
        const RxResult got = InterpretRx(rx, pub.seq, kCmdPub, true, &err);
        PrintReply(got, kCmdPub, err);
        const bool pass = got.action == RxAction::kAccept && got.frame.seq == pub.seq &&
                          got.frame.cmd == static_cast<uint8_t>(kCmdPub | 0x80) && got.frame.payload.empty();
        std::printf("e2e spi: %s token=%s\n", pass ? "PASS" : "FAIL", text);
        if (!pass)
            ++fail;
        prev_seq = ping.seq;
        prev_cmd = ping.cmd;
    }
    std::printf("e2e summary pass=%d fail=%d topic=watch/ab5682c/data\n", repeats - fail, fail);
    std::printf("SPI PASS 只表示 658 收下。broker 是否收到，看调试口 [MQTT] PUB n=.. acked 和远端订阅。\n");
    return fail ? 2 : 0;
}

int RunDown(const char* device, uint32_t speed, int repeats, int wait_ms)
{
    using namespace Rv1106::Ac658;
    std::string err;
    SpiDev      spi;
    if (!spi.Open(device, speed, &err)) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    int      fail     = 0;
    bool     have_req = false;
    uint16_t prev_seq = 0;
    uint8_t  prev_cmd = 0;
    int      clock_ms = wait_ms < kMinCsGapMs ? kMinCsGapMs : wait_ms;
    std::printf("dev=%s mode=0 bits=8 speed=%u down repeats=%d\n", device, speed, repeats);
    for (int i = 0; i < repeats; ++i) {
        if (i > 0)
            SleepMs(clock_ms);
        Frame down;
        down.cmd = kCmdDown;
        down.seq = static_cast<uint16_t>(i * 2 + 1);
        uint8_t rx[kFrameSize] = {};
        if (!XferPrint(spi, down, rx, &err))
            return 1;
        PrintReply(InterpretRx(rx, prev_seq, prev_cmd, have_req, &err), prev_cmd, err);
        prev_seq = down.seq;
        prev_cmd = down.cmd;
        have_req = true;
        SleepMs(clock_ms);
        Frame ping;
        ping.cmd = kCmdPing;
        ping.seq = static_cast<uint16_t>(down.seq + 1);
        if (!XferPrint(spi, ping, rx, &err))
            return 1;
        const RxResult got = InterpretRx(rx, down.seq, kCmdDown, true, &err);
        PrintReply(got, kCmdDown, err);
        if (got.action != RxAction::kAccept || got.frame.seq != down.seq ||
            got.frame.cmd != static_cast<uint8_t>(kCmdDown | 0x80)) {
            std::printf("down: FAIL seq=%u\n", down.seq);
            ++fail;
        } else if (got.frame.payload.empty()) {
            std::printf("down: empty\n");
        } else {
            std::string text;
            bool        printable = true;
            for (uint8_t b : got.frame.payload) {
                if (b < 0x20 || b > 0x7E) {
                    printable = false;
                    break;
                }
                text.push_back(static_cast<char>(b));
            }
            std::printf("down: %zu bytes %s\n",
                        got.frame.payload.size(),
                        ToHex(got.frame.payload.data(), got.frame.payload.size()).c_str());
            if (printable)
                std::printf("down text: %s\n", text.c_str());
        }
        prev_seq = ping.seq;
        prev_cmd = ping.cmd;
    }
    return fail ? 2 : 0;
}

}  // namespace

int RunV2(int argc, char** argv);

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--at") == 0 || std::strcmp(argv[i], "--blk-up") == 0 ||
            std::strcmp(argv[i], "--blk-dn") == 0 || std::strcmp(argv[i], "--v2-status") == 0 ||
            std::strcmp(argv[i], "--v2-info") == 0 ||
            std::strcmp(argv[i], "--at-cpin") == 0 || std::strcmp(argv[i], "--at-cereg") == 0 ||
            std::strcmp(argv[i], "--at-mipcall") == 0 || std::strcmp(argv[i], "--at-mqttstate") == 0 ||
            std::strcmp(argv[i], "--boot-mqtt") == 0 || std::strcmp(argv[i], "--mqtt-pub") == 0 ||
            std::strcmp(argv[i], "--mqtt-pub-file") == 0 || std::strcmp(argv[i], "--mqtt-pub-hex") == 0 ||
            std::strcmp(argv[i], "--mqtt-run") == 0 || std::strcmp(argv[i], "--mqtt-help") == 0 ||
            std::strcmp(argv[i], "--mqtt-env") == 0 || std::strcmp(argv[i], "--mqtt-fresh") == 0 ||
            std::strcmp(argv[i], "--pub-file") == 0 || std::strcmp(argv[i], "--pub-interval-ms") == 0 ||
            std::strcmp(argv[i], "--pub-count") == 0 || std::strcmp(argv[i], "--run-for-sec") == 0 ||
            std::strcmp(argv[i], "--pub-blk") == 0 || std::strcmp(argv[i], "--pub-inline") == 0 ||
            std::strcmp(argv[i], "--pub-piece-ms") == 0 ||
            std::strcmp(argv[i], "--down-blk") == 0 || std::strcmp(argv[i], "--bench-up-size") == 0 ||
            std::strcmp(argv[i], "--bench-up-count") == 0 ||
            std::strcmp(argv[i], "--http-get") == 0 || std::strcmp(argv[i], "--http-post") == 0 ||
            std::strcmp(argv[i], "--http-body") == 0 || std::strcmp(argv[i], "--http-body-file") == 0 ||
            std::strcmp(argv[i], "--http-body-hex") == 0 || std::strcmp(argv[i], "--http-blk") == 0 ||
            std::strcmp(argv[i], "--http-upload-img") == 0 || std::strcmp(argv[i], "--tcp-http-upload-img") == 0 ||
            std::strcmp(argv[i], "--tcp-http-latency") == 0 || std::strcmp(argv[i], "--tcp-http-get") == 0 ||
            std::strcmp(argv[i], "--mqtt-down-bench") == 0 ||
            std::strcmp(argv[i], "--mqtt-down-disc-cycle") == 0 || std::strcmp(argv[i], "--mqtt-down-disc-segment") == 0 ||
            std::strcmp(argv[i], "--mqtt-down-dn-thr") == 0 || std::strcmp(argv[i], "--mqtt-down-xfer-only") == 0 ||
            std::strcmp(argv[i], "--mqtt-down-force-blk") == 0 || std::strcmp(argv[i], "--mqtt-down-payload") == 0 ||
            std::strcmp(argv[i], "--mqtt-cached-mode") == 0 || std::strcmp(argv[i], "--mqtt-up-bench") == 0 ||
            std::strcmp(argv[i], "--mqtt-up-payload") == 0 || std::strcmp(argv[i], "--spi-pump-bench") == 0 ||
            std::strcmp(argv[i], "--mqtt-tcp-mix-img") == 0 || std::strcmp(argv[i], "--mqtt-tcp-stress") == 0 ||
            std::strcmp(argv[i], "--mqtt-tcp-stress-pre") == 0 || std::strcmp(argv[i], "--mqtt-updown-mix") == 0 ||
            std::strcmp(argv[i], "--mqtt-updown-combo") == 0 || std::strcmp(argv[i], "--mqtt-http-mix-sec") == 0 ||
            std::strcmp(argv[i], "--mqtt-http-mix-interval") == 0 ||
            std::strcmp(argv[i], "--mqtt-tcp-coexist") == 0 || std::strcmp(argv[i], "--ctrl") == 0 ||
            std::strcmp(argv[i], "--reset-658-soft") == 0 || std::strcmp(argv[i], "--reset-658") == 0 ||
            std::strcmp(argv[i], "--wait-int") == 0 ||
            std::strcmp(argv[i], "--wait-int-edge") == 0 || std::strcmp(argv[i], "--wait-int-poll-level") == 0 ||
            std::strcmp(argv[i], "--int-settle-us") == 0 ||
            std::strcmp(argv[i], "--xfer-delay-ms") == 0 ||
            std::strcmp(argv[i], "--blk-armgo") == 0 || std::strcmp(argv[i], "--blk-legacy") == 0 ||
            std::strcmp(argv[i], "--timing") == 0 || std::strcmp(argv[i], "--blk-timing") == 0 ||
            std::strcmp(argv[i], "--blk-timeline") == 0 || std::strcmp(argv[i], "--blk-pipe") == 0 ||
            std::strcmp(argv[i], "--retries") == 0)
            return RunV2(argc, argv);
    }
    const char* device   = "/dev/spidev0.0";
    uint32_t    speed    = Rv1106::Ac658::kDefaultSpeedHz;
    int         repeats  = 1;
    int         wait_ms  = 1000;
    int         mode     = 0;
    const char* pub_text = nullptr;
    int         img_len  = 256;
    uint32_t    img_hz   = 0;
    int         gap_ms   = -1;
    int         msg_id   = 1;
    const char* img_file = nullptr;
    bool        saw_w    = false;
    const option longopts[] = {
        {"ping", no_argument, nullptr, 'p'},
        {"status", no_argument, nullptr, 'T'},
        {"pub", required_argument, nullptr, 'P'},
        {"e2e", no_argument, nullptr, 1005},
        {"down", no_argument, nullptr, 1006},
        {"img", no_argument, nullptr, 'I'},
        {"len", required_argument, nullptr, 'L'},
        {"img-hz", required_argument, nullptr, 1001},
        {"gap", required_argument, nullptr, 1002},
        {"file", required_argument, nullptr, 1003},
        {"id", required_argument, nullptr, 1004},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "d:s:n:w:hpP:TIL:", longopts, nullptr)) != -1) {
        switch (opt) {
        case 'd':
            device = optarg;
            break;
        case 's':
            speed = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 0));
            break;
        case 'n':
            repeats = std::atoi(optarg);
            break;
        case 'w':
            wait_ms = std::atoi(optarg);
            saw_w = true;
            break;
        case 'p':
            mode = 1;
            break;
        case 'T':
            mode = 2;
            break;
        case 'P':
            mode     = 3;
            pub_text = optarg;
            break;
        case 1005:
            mode = 5;
            break;
        case 1006:
            mode = 6;
            break;
        case 'I':
            mode = 4;
            break;
        case 'L':
            img_len = std::atoi(optarg);
            break;
        case 1001:
            img_hz = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 0));
            break;
        case 1002:
            gap_ms = std::atoi(optarg);
            break;
        case 1003:
            img_file = optarg;
            break;
        case 1004:
            msg_id = std::atoi(optarg);
            break;
        default:
            Usage(argv[0]);
            return 1;
        }
    }
    if (speed == 0 || repeats < 1 || wait_ms < 0 || img_len < 1 || img_len > 2047 || msg_id < 0 || msg_id > 255) {
        Usage(argv[0]);
        return 1;
    }
    if (mode == 4) {
        if (img_hz == 0)
            img_hz = speed;
        if (gap_ms < 0)
            gap_ms = saw_w ? wait_ms : 50;
        if (gap_ms < 1)
            gap_ms = 1;
        return RunImg(device, speed, img_hz, repeats, gap_ms, img_len, msg_id, img_file);
    }
    if (mode == 5 || mode == 6) {
        int clock_ms = saw_w ? wait_ms : 50;
        if (clock_ms < 1)
            clock_ms = 1;
        if (mode == 5)
            return RunE2E(device, speed, repeats, clock_ms);
        return RunDown(device, speed, repeats, clock_ms);
    }
    if (wait_ms < Rv1106::Ac658::kMinCsGapMs) {
        std::fprintf(stderr, "warn: wait %dms raised to %dms (min CS gap)\n", wait_ms, Rv1106::Ac658::kMinCsGapMs);
        wait_ms = Rv1106::Ac658::kMinCsGapMs;
    }
    else if (mode == 0 && wait_ms < 300)
        std::fprintf(stderr, "warn: wait %dms < 300ms, slave MQTT may drop frames\n", wait_ms);

    std::string err;
    std::vector<Rv1106::Ac658::Frame> planned;
    if (mode == 3) {
        if (!pub_text) {
            std::fprintf(stderr, "pub rejected: missing text\n");
            return 1;
        }
        if (!Rv1106::Ac658::PlanPublish("", pub_text, 1, &planned, &err)) {
            std::fprintf(stderr, "pub rejected: %s\n", err.c_str());
            return 1;
        }
        if (repeats < static_cast<int>(planned.size()) + 1)
            std::fprintf(stderr, "warn: -n %d may not clock out the last reply; need at least %zu\n",
                         repeats, planned.size() + 1);
    }

    Rv1106::Ac658::SpiDev spi;
    if (!spi.Open(device, speed, &err)) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    const char* mode_name = "demo";
    if (mode == 1)
        mode_name = "ping";
    else if (mode == 2)
        mode_name = "status";
    else if (mode == 3)
        mode_name = "pub";
    std::printf("dev=%s mode=0 bits=8 speed=%u repeats=%d %s\n", device, speed, repeats, mode_name);

    int      mismatch    = 0;
    bool     have_req    = false;
    uint16_t prev_seq    = 0;
    uint8_t  prev_cmd    = 0;
    bool     pub_open    = false;
    bool     have_pub    = false;
    auto     pub_end     = std::chrono::steady_clock::time_point{};
    for (int i = 0; i < repeats; ++i) {
        const bool pub_frame = mode == 3 && static_cast<std::size_t>(i) < planned.size();
        const bool pub_start = pub_frame && !pub_open;
        if (i > 0) {
            int sleep_ms = wait_ms;
            if (pub_start && have_pub) {
                const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - pub_end)
                                       .count();
                const int gap = Rv1106::Ac658::PubRestartWaitMs(
                    Rv1106::Ac658::kDefaultPubGapMs, static_cast<int>(since), true, false, 0);
                if (gap > sleep_ms)
                    sleep_ms = gap;
            }
            SleepMs(sleep_ms);
        }

        if (mode == 0) {
            uint8_t tx[4];
            uint8_t rx[4] = {};
            std::memcpy(tx, Rv1106::Ac658::kDemoTx, sizeof(tx));
            if (!spi.Transfer(tx, rx, sizeof(tx), &err)) {
                std::fprintf(stderr, "transfer failed: %s\n", err.c_str());
                return 1;
            }
            const std::string rx_hex = Rv1106::Ac658::ToHex(rx, sizeof(rx));
            const bool        ok     = Rv1106::Ac658::IsDemoEcho(rx, sizeof(rx));
            std::printf("tx: %s\nrx: %s\n%s\n",
                        Rv1106::Ac658::ToHex(tx, sizeof(tx)).c_str(),
                        rx_hex.c_str(),
                        ok ? "echo: match" : "echo: mismatch");
            if (!ok)
                ++mismatch;
            continue;
        }

        Rv1106::Ac658::Frame frame;
        if (mode == 3 && static_cast<std::size_t>(i) < planned.size())
            frame = planned[static_cast<std::size_t>(i)];
        else if (mode == 2 && i == 0)
            frame.cmd = Rv1106::Ac658::kCmdStatus;
        else
            frame.cmd = Rv1106::Ac658::kCmdPing;
        frame.seq = static_cast<uint16_t>(i + 1);
        uint8_t tx[Rv1106::Ac658::kFrameSize];
        uint8_t rx[Rv1106::Ac658::kFrameSize] = {};
        if (!Rv1106::Ac658::Encode(frame, tx, &err)) {
            std::fprintf(stderr, "encode failed: %s\n", err.c_str());
            return 1;
        }
        if (!spi.Transfer(tx, rx, sizeof(tx), &err)) {
            std::fprintf(stderr, "transfer failed: %s\n", err.c_str());
            return 1;
        }
        std::printf("tx: %s\nrx: %s\n",
                    Rv1106::Ac658::ToHex(tx, sizeof(tx)).c_str(),
                    Rv1106::Ac658::ToHex(rx, sizeof(rx)).c_str());
        const Rv1106::Ac658::RxResult got =
            Rv1106::Ac658::InterpretRx(rx, prev_seq, prev_cmd, have_req, &err);
        PrintReply(got, prev_cmd, err);
        prev_seq = frame.seq;
        prev_cmd = frame.cmd;
        have_req = true;
        if (pub_frame) {
            pub_open = static_cast<std::size_t>(i + 1) < planned.size();
            if (!pub_open) {
                have_pub = true;
                pub_end  = std::chrono::steady_clock::now();
            }
        }
    }

    std::printf("compare MQTT on the worker: /tmp/ac658-mqtt-sub.log\n");
    std::printf("topic watch/ab5682c/data, line looks like: n=<count> f=<frame> l=<len> <hex>\n");
    if (mode == 0)
        std::printf("demo tx hex to look for: 9F 00 01 00 (slave may publish at most once per 300ms)\n");
    else if (mode == 3)
        std::printf("pub uses default topic watch/ab5682c/data; one message (bulk slices included) then %dms before the next\n",
                    Rv1106::Ac658::kDefaultPubGapMs);

    if (mode == 0 && mismatch)
        return 2;
    return 0;
}
