#include "ac658_link.hpp"

#include "ac658_dual.hpp"
#include "ac658_frame.hpp"
#include "ac658_spi.hpp"
#include "config.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace Rv1106 {
namespace Ac658 {

namespace {

constexpr int kRstInactive = 1;
constexpr std::size_t kPubQueueMax = 8;

std::mutex              g_pub_mu;
std::deque<std::string> g_pubs;
std::atomic<bool>       g_proto{false};

void Log(const std::string& msg)
{
    std::cout << "[AC658] " << msg << std::endl;
}

bool WriteSysfs(const std::string& path, const std::string& data, std::string* err)
{
    const int fd = ::open(path.c_str(), O_WRONLY);
    if (fd < 0) {
        if (err)
            *err = path + ": " + std::strerror(errno);
        return false;
    }
    const ssize_t n = ::write(fd, data.data(), data.size());
    ::close(fd);
    if (n != static_cast<ssize_t>(data.size())) {
        if (err)
            *err = path + " write failed";
        return false;
    }
    return true;
}

bool ReadSysfsChar(const std::string& path, char* out, std::string* err)
{
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        if (err)
            *err = path + ": " + std::strerror(errno);
        return false;
    }
    char          buf[8] = {};
    const ssize_t n      = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) {
        if (err)
            *err = path + " read failed";
        return false;
    }
    *out = buf[0];
    return true;
}

// gpio < 0 表示未配置。导出失败时调用方退回轮询，不碰别的引脚。
bool ExportGpio(int gpio, const char* direction, std::string* err)
{
    const std::string base = "/sys/class/gpio/gpio" + std::to_string(gpio);
    std::string       ignored;
    if (!WriteSysfs("/sys/class/gpio/export", std::to_string(gpio), &ignored)) {
        char value = 0;
        if (!ReadSysfsChar(base + "/value", &value, &ignored)) {
            if (err)
                *err = "export gpio " + std::to_string(gpio) + " failed";
            return false;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return WriteSysfs(base + "/direction", direction, err);
}

bool ReadGpio(int gpio, int* level, std::string* err)
{
    char value = 0;
    if (!ReadSysfsChar("/sys/class/gpio/gpio" + std::to_string(gpio) + "/value", &value, err))
        return false;
    *level = value == '1' ? 1 : 0;
    return true;
}

struct Settings {
    int         mode        = 0;
    int         speed_hz    = kDefaultSpeedHz;
    int         interval_ms = 1000;
    int         pub_gap_ms  = kDefaultPubGapMs;
    int         int_gpio    = -1;
    int         rst_gpio    = -1;
    std::string device      = "/dev/spidev0.0";
};

Settings LoadSettings()
{
    Settings s;
    s.mode        = kV1Mode;
    s.speed_hz    = kSpiSpeedHz;
    s.interval_ms = kPollIntervalMs;
    s.pub_gap_ms  = kDefaultPubGapMs;
    s.int_gpio    = kIntGpio;
    s.rst_gpio    = kRstGpio;
    s.device      = kSpiDevice;
    if (s.speed_hz <= 0)
        s.speed_hz = kDefaultSpeedHz;
    if (s.pub_gap_ms < 0) {
        Log("pub gap " + std::to_string(s.pub_gap_ms) + "ms raised to " + std::to_string(kDefaultPubGapMs) + "ms");
        s.pub_gap_ms = kDefaultPubGapMs;
    }
    if (s.interval_ms < kMinCsGapMs) {
        Log("interval " + std::to_string(s.interval_ms) + "ms raised to " + std::to_string(kMinCsGapMs) +
            "ms");
        s.interval_ms = kMinCsGapMs;
    }
    if (s.device.empty())
        s.device = "/dev/spidev0.0";
    return s;
}

void SetupRst(const Settings& s)
{
    if (s.rst_gpio < 0) {
        Log("rst gpio not configured, skip");
        return;
    }
    std::string err;
    if (!ExportGpio(s.rst_gpio, "out", &err)) {
        Log("rst gpio setup failed: " + err);
        return;
    }
    // 假设低有效。启动时只拉高，不发复位脉冲。
    if (!WriteSysfs("/sys/class/gpio/gpio" + std::to_string(s.rst_gpio) + "/value",
                    std::to_string(kRstInactive),
                    &err)) {
        Log("rst gpio drive failed: " + err);
        return;
    }
    Log("rst gpio " + std::to_string(s.rst_gpio) + " held high, no pulse");
}

void WaitTurn(const Settings& s, bool* use_int, std::chrono::steady_clock::time_point last_tx)
{
    const auto interval = std::chrono::milliseconds(s.interval_ms);
    if (!*use_int) {
        std::this_thread::sleep_for(interval);
        return;
    }

    int         last = 0;
    std::string err;
    if (!ReadGpio(s.int_gpio, &last, &err)) {
        Log("int gpio read failed, fall back to poll: " + err);
        *use_int = false;
        std::this_thread::sleep_for(interval);
        return;
    }

    // 上升沿可以提前结束等待，但两次事务不短于 1ms；没有沿就在 interval 到点补一帧。
    const auto earliest = last_tx + std::chrono::milliseconds(kMinCsGapMs);
    const auto deadline = last_tx + interval;
    bool       edged    = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        int level = 0;
        if (!ReadGpio(s.int_gpio, &level, &err)) {
            Log("int gpio read failed, fall back to poll: " + err);
            *use_int = false;
            return;
        }
        if (last == 0 && level == 1)
            edged = true;
        last = level;
        if (edged && std::chrono::steady_clock::now() >= earliest)
            return;
    }
}

void RunDemo(SpiDev& spi, const Settings& s, bool* use_int)
{
    uint8_t tx[4];
    std::memcpy(tx, kDemoTx, sizeof(tx));
    auto last_tx = std::chrono::steady_clock::time_point{};
    while (true) {
        if (last_tx.time_since_epoch().count() != 0)
            WaitTurn(s, use_int, last_tx);
        uint8_t     rx[4] = {};
        std::string err;
        if (!spi.Transfer(tx, rx, sizeof(tx), &err)) {
            Log("demo transfer failed: " + err);
            last_tx = std::chrono::steady_clock::now();
            continue;
        }
        const std::string rx_hex = ToHex(rx, sizeof(rx));
        last_tx = std::chrono::steady_clock::now();
        if (IsDemoEcho(rx, sizeof(rx)))
            Log("demo echo ok rx=" + rx_hex);
        else
            Log("demo echo mismatch rx=" + rx_hex + " tx=" + ToHex(tx, sizeof(tx)));
    }
}

void NoteRx(const RxResult& rx, uint32_t* crc_errors, uint16_t req_seq, uint8_t req_cmd, const std::string& err)
{
    switch (rx.action) {
    case RxAction::kDiscardCrc:
        ++(*crc_errors);
        Log("crc discarded count=" + std::to_string(*crc_errors));
        break;
    case RxAction::kDiscardOther:
        Log("rx discarded: " + err);
        break;
    case RxAction::kIgnoreEmpty:
        break;
    case RxAction::kLogError:
        Log("slave error seq=" + std::to_string(rx.frame.seq) + " code=" +
            (rx.has_error_code ? std::to_string(rx.error_code) + " " + ErrorName(rx.error_code)
                               : std::string("missing")));
        break;
    case RxAction::kAccept:
        if (rx.frame.cmd == static_cast<uint8_t>(kCmdStatus | kCmdReplyBit)) {
            Status      st;
            std::string st_err;
            if (!ParseStatus(rx.frame.payload.data(), rx.frame.payload.size(), &st, &st_err)) {
                Log("status parse failed: " + st_err);
                break;
            }
            Log(std::string("status link=") + LinkName(st.link) + " mqtt=" + std::to_string(st.mqtt_up) +
                " csq=" + std::to_string(st.csq_rssi) + "/" + std::to_string(st.csq_ber) +
                " ok=" + std::to_string(st.frames_ok) + " size_err=" + std::to_string(st.frames_size) +
                " crc=" + std::to_string(st.crc_errors) + " hdr=" + std::to_string(st.header_errors) +
                " drop=" + std::to_string(st.drops) + " down=" + std::to_string(st.down_queued) +
                " flags=" + std::to_string(st.flags));
            break;
        }
        Log("reply ok cmd=" + std::to_string(rx.frame.cmd) + " seq=" + std::to_string(rx.frame.seq) +
            " len=" + std::to_string(rx.frame.payload.size()));
        break;
    case RxAction::kMismatch:
        Log("reply mismatch req_seq=" + std::to_string(req_seq) + " req_cmd=" + std::to_string(req_cmd) +
            " rx_seq=" + std::to_string(rx.frame.seq) + " rx_cmd=" + std::to_string(rx.frame.cmd) +
            (rx.has_error_code ? " code=" + std::to_string(rx.error_code) : ""));
        break;
    case RxAction::kNoRequest:
        Log("rx before first reply slot cmd=" + std::to_string(rx.frame.cmd) +
            " seq=" + std::to_string(rx.frame.seq));
        break;
    }
}

bool PopPub(std::string* text)
{
    std::lock_guard<std::mutex> lock(g_pub_mu);
    if (g_pubs.empty())
        return false;
    *text = g_pubs.front();
    g_pubs.pop_front();
    return true;
}

void PushPubFront(const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_pub_mu);
    g_pubs.push_front(text);
}

struct OutSeries {
    std::string        text;
    std::vector<Frame> frames;
    std::size_t        next = 0;
};

Frame IdleCmd(int* idle_turns)
{
    Frame frame;
    ++(*idle_turns);
    frame.cmd = (*idle_turns % 10 == 0) ? kCmdStatus : kCmdPing;
    return frame;
}

int SinceMs(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point now)
{
    if (now <= from)
        return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count();
    if (ms > 1000000000)
        return 1000000000;
    return static_cast<int>(ms);
}

bool IsPubChunk(uint8_t cmd)
{
    return cmd == kCmdPub || cmd == kCmdBulk;
}

void RunProto(SpiDev& spi, const Settings& s, bool* use_int)
{
    uint16_t seq           = 0;
    uint32_t crc_errors    = 0;
    uint8_t  msg_id        = 1;
    int      idle_turns    = 0;
    auto     last_tx       = std::chrono::steady_clock::time_point{};
    OutSeries series;
    bool      have_series  = false;
    bool      have_pending = false;
    uint16_t  pending_seq  = 0;
    uint8_t   pending_cmd  = 0;
    Frame tx_frame;
    tx_frame.cmd = kCmdPing;
    // 上一拍发出去的是不是 PUB/BULK。它的回复要等下一拍传完才到。
    bool awaiting_chunk_reply = false;
    bool have_pub_accept      = false;
    bool busy_retry           = false;
    bool hold_logged          = false;
    auto pub_accepted_at      = std::chrono::steady_clock::time_point{};
    auto busy_at              = std::chrono::steady_clock::time_point{};
    Log("proto mode: PUB gap " + std::to_string(s.pub_gap_ms) +
        "ms per message, BUSY retry " + std::to_string(kPubBusyBackoffMs) +
        "ms, else STATUS every 10 turns, else PING");
    g_proto.store(true);

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (last_tx.time_since_epoch().count() != 0) {
            if (busy_retry) {
                const int wait = PubRestartWaitMs(s.pub_gap_ms, 0, false, true, SinceMs(busy_at, now));
                const auto earliest = last_tx + std::chrono::milliseconds(kMinCsGapMs);
                auto       target   = now + std::chrono::milliseconds(wait);
                if (target < earliest)
                    target = earliest;
                if (std::chrono::steady_clock::now() < target)
                    std::this_thread::sleep_until(target);
            }
            else {
                WaitTurn(s, use_int, last_tx);
            }
        }

        const bool starting_pub = have_series && series.next == 0 && IsPubChunk(tx_frame.cmd);
        if (starting_pub && !busy_retry) {
            const int since = have_pub_accept ? SinceMs(pub_accepted_at, std::chrono::steady_clock::now()) : 0;
            const int wait  = PubRestartWaitMs(s.pub_gap_ms, since, have_pub_accept, false, 0);
            if (wait > 0) {
                if (!hold_logged) {
                    Log("pub holdoff " + std::to_string(wait) + "ms");
                    hold_logged = true;
                }
                tx_frame = IdleCmd(&idle_turns);
            }
        }

        tx_frame.seq = seq++;
        uint8_t     tx[kFrameSize];
        uint8_t     rx[kFrameSize];
        std::string err;
        if (!Encode(tx_frame, tx, &err)) {
            Log("encode failed: " + err);
            last_tx               = std::chrono::steady_clock::now();
            tx_frame              = IdleCmd(&idle_turns);
            awaiting_chunk_reply  = false;
            continue;
        }
        std::memset(rx, 0, sizeof(rx));
        const bool tx_is_chunk = IsPubChunk(tx_frame.cmd);
        const bool sent_first  = tx_is_chunk && have_series && series.next == 0;
        if (!spi.Transfer(tx, rx, kFrameSize, &err)) {
            Log("transfer failed: " + err);
            last_tx = std::chrono::steady_clock::now();
            continue;
        }
        last_tx = std::chrono::steady_clock::now();
        if (sent_first) {
            busy_retry  = false;
            hold_logged = false;
        }

        const RxResult got = InterpretRx(rx, pending_seq, pending_cmd, have_pending, &err);
        NoteRx(got, &crc_errors, pending_seq, pending_cmd, err);
        if (awaiting_chunk_reply && have_pending) {
            if (got.action == RxAction::kAccept) {
                ++series.next;
                if (series.next >= series.frames.size()) {
                    have_series      = false;
                    have_pub_accept  = true;
                    pub_accepted_at  = last_tx;
                }
            }
            else {
                const bool is_busy = got.action == RxAction::kLogError && got.error_code == kErrBusy;
                const bool retry   = got.action == RxAction::kDiscardCrc || got.action == RxAction::kDiscardOther ||
                                   got.action == RxAction::kIgnoreEmpty || is_busy;
                if (retry)
                    PushPubFront(series.text);
                else
                    Log("pub dropped");
                if (is_busy) {
                    busy_retry = true;
                    busy_at    = last_tx;
                    Log("pub busy, retry in " + std::to_string(kPubBusyBackoffMs) + "ms");
                }
                have_series = false;
            }
        }

        pending_seq          = tx_frame.seq;
        pending_cmd          = tx_frame.cmd;
        have_pending         = true;
        awaiting_chunk_reply = tx_is_chunk;

        if (have_series && awaiting_chunk_reply) {
            tx_frame = IdleCmd(&idle_turns);
        }
        else if (have_series) {
            tx_frame = series.frames[series.next];
        }
        else {
            std::string text;
            if (PopPub(&text)) {
                if (!PlanPublish("", text, msg_id, &series.frames, &err) || series.frames.empty()) {
                    Log("pub rejected: " + err);
                    busy_retry = false;
                    tx_frame   = IdleCmd(&idle_turns);
                }
                else {
                    if (++msg_id == 0)
                        msg_id = 1;
                    series.text = std::move(text);
                    series.next = 0;
                    have_series = true;
                    tx_frame    = series.frames[0];
                }
            }
            else {
                tx_frame = IdleCmd(&idle_turns);
            }
        }
    }
}

void Run()
{
    try {
        const Settings s = LoadSettings();
        Log(std::string("start mode=") + (s.mode == 0 ? "demo" : "proto") + " dev=" + s.device +
            " speed=" + std::to_string(s.speed_hz) + " interval=" + std::to_string(s.interval_ms) +
            " pub_gap=" + std::to_string(s.pub_gap_ms) +
            " int_gpio=" + std::to_string(s.int_gpio) + " rst_gpio=" + std::to_string(s.rst_gpio));

        SpiDev      spi;
        std::string err;
        if (!spi.Open(s.device, static_cast<uint32_t>(s.speed_hz), &err)) {
            Log("open failed, link stopped: " + err);
            return;
        }

        SetupRst(s);
        bool use_int = false;
        if (s.int_gpio < 0) {
            Log("int gpio not configured, poll every " + std::to_string(s.interval_ms) + "ms");
        }
        else if (!ExportGpio(s.int_gpio, "in", &err)) {
            Log("int gpio setup failed, poll instead: " + err);
        }
        else {
            use_int = true;
            Log("int gpio " + std::to_string(s.int_gpio) + " rising edge, active-high assumed");
        }

        if (s.mode == 0)
            RunDemo(spi, s, &use_int);
        else
            RunProto(spi, s, &use_int);
    }
    catch (const std::exception& e) {
        g_proto.store(false);
        Log(std::string("thread exit: ") + e.what());
    }
}

}  // namespace

void StartIfEnabled()
{
#if !RV1106_HAS_AC658
    Log("not compiled");
    return;
#else
    // 没有单独的启用开关。mix / 4G 启动就占 SPI；纯 WiFi 不占，切回来再 StartDual。
    if (Config::manager.GetNetPath() == "WiFi") {
        Log("net_path WiFi, spi not started");
        return;
    }
    Log("v2 dual owns spi; v1 loop not started");
    StartDual();
#endif
}

}  // namespace Ac658
}  // namespace Rv1106
