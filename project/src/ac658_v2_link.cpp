#include "ac658_v2_link.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

namespace {

void SleepMs(int ms)
{
    if (ms <= 0)
        return;
    struct timespec req;
    req.tv_sec  = ms / 1000;
    req.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == EINTR) {
    }
}

void PutBe16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

uint16_t Be16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void Hex(FILE* fp, const uint8_t* p, int n)
{
    if (n <= 0 || !p) {
        std::fputs("-", fp);
        return;
    }
    for (int i = 0; i < n; ++i)
        std::fprintf(fp, "%02X", p[i]);
}

// 逐帧 frame tx / frame rx 默认不打。AC658_SPI_FRAME=1 才打到 stderr。
// AC658_SPI_QUIET 仍表示关掉；未设置时也是关。
static bool SpiQuiet()
{
    static int cached = -1;
    if (cached < 0) {
        const char* frame = std::getenv("AC658_SPI_FRAME");
        const bool  want  = frame && frame[0] == '1' && frame[1] == '\0';
        cached            = (want && !std::getenv("AC658_SPI_QUIET")) ? 0 : 1;
    }
    return cached != 0;
}

void LogTx(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, bool redact)
{
    if (SpiQuiet())
        return;
    if (cmd == kCmdXfer && data && len >= 4) {
        const int pay = len - 4;
        std::fprintf(stderr, "frame tx cmd=10 seq=%u tx_off=%u rx_ack=%u len=%d data=",
                     seq, Be16(data), Be16(data + 2), pay);
        if (redact)
            std::fputs("<redacted>", stderr);
        else
            Hex(stderr, data + 4, pay);
    } else {
        std::fprintf(stderr, "frame tx cmd=%02X seq=%u len=%d data=", cmd, seq, len);
        Hex(stderr, data, len);
    }
    std::fputc('\n', stderr);
}

void LogRx(const Frame& rep, bool ok, bool before_flush)
{
    if (SpiQuiet())
        return;
    if (!ok) {
        std::fprintf(stderr, "%s\n", UndecodedRxNote(before_flush));
        return;
    }
    if (rep.cmd == static_cast<uint8_t>(kCmdXfer | kCmdReply) && rep.payload.size() >= 7) {
        const int pay = static_cast<int>(rep.payload.size()) - 7;
        std::fprintf(stderr,
                     "frame rx cmd=90 seq=%u flags=0x%02X tx_ack=%u rx_off=%u rx_avail=%u len=%d data=",
                     rep.seq, rep.payload[0], Be16(&rep.payload[1]), Be16(&rep.payload[3]),
                     Be16(&rep.payload[5]), pay);
        Hex(stderr, rep.payload.data() + 7, pay);
    } else {
        std::fprintf(stderr, "frame rx cmd=%02X seq=%u len=%zu data=", rep.cmd, rep.seq, rep.payload.size());
        Hex(stderr, rep.payload.data(), static_cast<int>(rep.payload.size()));
    }
    std::fputc('\n', stderr);
}

void PrintStatus(const Status& st)
{
    std::printf("status ver=%u flags=0x%02X modem=%u baud=%u rx_used=%u rx_unsent=%u rx_cap=%u tx_used=%u tx_cap=%u\n",
                st.proto_ver, st.flags, st.modem_state, st.uart_baud, st.rx_used, st.rx_unsent, st.rx_cap,
                st.tx_used, st.tx_cap);
    std::printf("  ok=%u size=%u crc=%u fmt=%u rx_drop=%u uart_err=%u blk_ok=%u blk_fail=%u rewind=%u hs_fail=%u fw=0x%08X up=%us\n",
                st.frames_ok, st.err_size, st.err_crc, st.err_fmt, st.rx_drop, st.uart_err, st.blk_ok,
                st.blk_fail, st.rx_rewind, st.handshake_fail, st.fw_build, st.uptime_s);
}

bool HasAtResult(const std::string& s)
{
    return s.find("OK") != std::string::npos || s.find("ERROR") != std::string::npos;
}

int ElapsedMs(const struct timespec& start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int>((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000);
}

int64_t MonoUs(const struct timespec& a, const struct timespec& b)
{
    return (b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000;
}

int64_t MonoNowUs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

// 忙等到满 us。这块板上 clock_nanosleep(1ms) 会被拉成一个 tick，几十微秒不能靠它。
int64_t SpinUs(int us)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (us <= 0)
        return 0;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &b);
        const int64_t elapsed = MonoUs(a, b);
        if (elapsed >= us)
            return elapsed;
    }
}

bool WriteFile(const char* path, const char* text)
{
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const size_t n = std::strlen(text);
    const ssize_t w = write(fd, text, n);
    close(fd);
    return w == static_cast<ssize_t>(n);
}

void RelaxExportedInput(int gpio)
{
    const std::string dir = "/sys/class/gpio/gpio" + std::to_string(gpio) + "/direction";
    const int fd = open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    char c = 0;
    const ssize_t n = read(fd, &c, 1);
    close(fd);
    if (n == 1 && c == 'o')
        WriteFile(dir.c_str(), "in\n");
}

}  // namespace

Driver::Driver()
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint32_t mixed = static_cast<uint32_t>(ts.tv_sec) ^ static_cast<uint32_t>(ts.tv_nsec) ^
                           (static_cast<uint32_t>(getpid()) * 0x9E3779B9u);
    session_id_ = mixed == 0 ? 1u : mixed;
}

Driver::~Driver()
{
    ReleaseInt();
}

bool Driver::Open(const char* dev, std::string* err)
{
    spi_.set_pace_us(XferPaceMs(wait_int_, xfer_delay_ms_) * 1000);
    return spi_.Open(dev ? dev : "", ctrl_hz_, err);
}

void Driver::ReleaseSpi()
{
    started_          = false;
    have_uptime_      = false;
    mcu_restart_seen_ = false;
    stream_.Clear();
    hold_.on = false;
    spi_.Close();
    ReleaseInt();
}

void Driver::WaitPaceSubstituteInt()
{
    if (!wait_int_ || XferPaceMs(wait_int_, xfer_delay_ms_) > 0) {
        last_int_hit_ = true;
        return;
    }
    EnsureIntWait();
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (int_wait_ != IntWaitKind::kEdge) {
        // 回复装好后 PHY_INT 一直保持高，直到下一帧的第一个字节才拉低。
        // 已经是高就说明这一拍可以发；再等下降沿会每次空等满 gap（50ms）。
        FinishIntWait(start, WaitLevel(gap_ms_));
        return;
    }
    bool hit = false;
    if (!WaitEdge(gap_ms_, &hit))
        hit = WaitLevel(gap_ms_);
    FinishIntWait(start, hit);
}

// SPI ioctl 放到旁路线程。主线程自己采样 PHY_INT，避免采样线程在脉冲期间抢不到 CPU。
struct ArmXferJob {
    SpiDev*          spi = nullptr;
    const uint8_t*   tx  = nullptr;
    uint8_t*         rx  = nullptr;
    std::size_t      len = 0;
    std::string*     err = nullptr;
    std::atomic<int> done{0};
    bool             ok = false;

    static void* Entry(void* arg)
    {
        auto* job = static_cast<ArmXferJob*>(arg);
        job->ok   = job->spi->Transfer(job->tx, job->rx, job->len, job->err);
        job->done.store(1, std::memory_order_release);
        return nullptr;
    }
};

bool Driver::Transmit(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, uint8_t* rx, std::string* err)
{
    uint8_t tx[kFrameSize];
    const bool stamp = time_blk_ && (time_slot_ == 1 || time_slot_ == 3);
    struct timespec a, b;
    if (stamp)
        clock_gettime(CLOCK_MONOTONIC, &a);
    if (!Encode(cmd, seq, data, len, tx)) {
        if (err)
            *err = "encode failed";
        return false;
    }
    if (stamp) {
        clock_gettime(CLOCK_MONOTONIC, &b);
        t_prep_.Add(MonoUs(a, b));
    }
    spi_.set_speed_hz(ctrl_hz_);
    if (blk_skip_pace_int_)
        blk_skip_pace_int_ = false;
    else
        WaitPaceSubstituteInt();
    if (abort_on_int_miss_ && !last_int_hit_) {
        if (err)
            *err = "blk-dn int timeout";
        return false;
    }
    // 只盯 BLK_UP 的 GO/ARMGO。BLK_DN 的 GO 若在这里等脉冲，55ms 会超过从机 100ms 未启动超时，
    // 突发落到字节模式。CTRL FLUSH 的 sub 也是 3，不能按载荷首字节判断。
    const bool watch_arm = !skip_arm_watch_ && wait_int_ && cmd == kCmdBlkUp && data != nullptr && len >= 1 &&
                           (data[0] == kBlkArmGo || data[0] == kBlkGo);
    bool ok = false;
    if (watch_arm)
        EnsureIntWait();
    if (watch_arm && int_level_ != nullptr) {
        // 主线程从发出这一帧就开始采样。ioctl 返回后若线还是高，那已不是帧前的粘高。
        ArmXferJob job;
        job.spi = &spi_;
        job.tx  = tx;
        job.rx  = rx;
        job.len = kFrameSize;
        job.err = err;
        pthread_t      tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64 * 1024);
        const int rc = pthread_create(&tid, &attr, &ArmXferJob::Entry, &job);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            std::fprintf(stderr, "blk-up arm watch pthread_create rc=%d\n", rc);
            arm_watch_valid_ = false;
            ok               = spi_.Transfer(tx, rx, kFrameSize, err);
        } else {
            ArmTrackState   st;
            struct timespec after {};
            bool            after_on = false;
            int             spins    = 0;
            while (st.phase != ArmTrack::kArmed && st.phase != ArmTrack::kReply) {
                const int     lv  = static_cast<int>((*int_level_ >> 9) & 1u);
                const int64_t now = MonoNowUs();
                if (job.done.load(std::memory_order_acquire) && st.phase == ArmTrack::kNeedLow && lv == 1) {
                    st.phase   = ArmTrack::kTiming;
                    st.high_at = now;
                }
                st = StepArmTrack(st, lv, now);
                if (st.phase == ArmTrack::kArmed || st.phase == ArmTrack::kReply)
                    break;
                if (job.done.load(std::memory_order_acquire)) {
                    if (!after_on) {
                        clock_gettime(CLOCK_MONOTONIC, &after);
                        after_on = true;
                    } else if (ElapsedMs(after) >= 55) {
                        break;
                    }
                }
                if ((++spins & 7) == 0)
                    sched_yield();
            }
            pthread_join(tid, nullptr);
            ok                 = job.ok;
            arm_watch_valid_   = true;
            arm_watch_hold_us_ = st.hold_us;
            if (st.phase == ArmTrack::kArmed)
                arm_watch_verdict_ = 1;
            else if (st.phase == ArmTrack::kReply)
                arm_watch_verdict_ = 2;
            else
                arm_watch_verdict_ = 3;
        }
    } else {
        arm_watch_valid_ = false;
        ok               = spi_.Transfer(tx, rx, kFrameSize, err);
    }
    if (stamp && spi_.pace_timed())
        t_fixed_.Add(spi_.last_pace_us());
    if (time_blk_ && spi_.ioctl_timed())
        NoteIoctl();
    if (!ok)
        return false;
    // 开 timing 时不逐帧打日志，避免 adb 回压进块墙钟。
    if (!time_blk_)
        LogTx(cmd, seq, data, len, redact_tx_);
    return true;
}

void Driver::NoteIoctl()
{
    const int64_t us = spi_.last_ioctl_us();
    if (time_slot_ == 1)
        t_ctrl_.Add(us);
    else if (time_slot_ == 2)
        t_tail_.Add(us);
    else if (time_slot_ == 3)
        t_retry_.Add(us);
}

int Driver::CollectHoldReply(uint8_t* miso, std::string* err)
{
    for (;;) {
        skip_arm_watch_ = true;
        const bool sent =
            Transmit(hold_.cmd, hold_.seq, hold_.payload.empty() ? nullptr : hold_.payload.data(),
                     static_cast<int>(hold_.payload.size()), miso, err);
        skip_arm_watch_ = false;
        if (!sent)
            return -1;
        const RetryDecision d = DecideRetry(miso, hold_retries_, max_retries_);
        if (!d.retry && !d.fatal)
            return 1;
        // ARMGO 成功不装回复。同一 seq 重放不会再武装，MISO 仍可能是预装 BAD_FRAME。
        if (hold_.cmd == kCmdBlkUp &&
            (d.fault == MisoFault::kBadDrop || d.fault == MisoFault::kMisoMagic)) {
            std::fprintf(stderr, "blk-up reply defer seq=%u reason=%s miso=%02X%02X%02X%02X\n", hold_.seq,
                         FaultName(d.fault), miso[0], miso[1], miso[2], miso[3]);
            return 1;
        }
        // MISO 全 0：DMA 还开着。继续钟帧会把完成标志清掉。先静默超过 PT_DMA_MS。
        if (miso[0] == 0 && miso[1] == 0 && miso[2] == 0 && miso[3] == 0) {
            stats_.Add(d.fault, false);
            std::fprintf(stderr, "frame zero idle seq=%u\n", hold_.seq);
            hold_retries_ = 0;
            hold_.on      = false;
            hold_.payload.clear();
            SleepMs(560);
            return 0;
        }
        if (arm_watch_valid_ && arm_watch_verdict_ == 1 && hold_.cmd == kCmdBlkUp) {
            std::fprintf(stderr, "blk-up arm pulse seen, skip resend seq=%u reason=%s\n", hold_.seq,
                         FaultName(d.fault));
            return 1;
        }
        // 上一拍是 BLK_DN。同一 seq 只是重放已装回复；解不出来就丢掉，不要换成新序号再进 DMA。
        if (hold_.cmd == kCmdBlkDn) {
            stats_.Add(d.fault, false);
            std::fprintf(stderr, "blk-dn hold drop seq=%u reason=%s miso=%02X%02X%02X%02X\n", hold_.seq,
                         FaultName(d.fault), miso[0], miso[1], miso[2], miso[3]);
            hold_retries_ = 0;
            hold_.on      = false;
            hold_.payload.clear();
            return 0;
        }
        stats_.Add(d.fault, d.retry);
        if (d.fatal) {
            std::fprintf(stderr, "frame retry limit seq=%u reason=%s\n", hold_.seq, FaultName(d.fault));
            hold_retries_ = 0;
            if (d.fault == MisoFault::kMisoMagic) {
                hold_.on = false;
                hold_.payload.clear();
            }
            return 0;
        }
        ++hold_retries_;
        std::fprintf(stderr, "frame resend cmd=%02X seq=%u reason=%s miso=%02X%02X%02X%02X\n", hold_.cmd, hold_.seq,
                     FaultName(d.fault), miso[0], miso[1], miso[2], miso[3]);
        SpinUs(2000);
    }
}

bool Driver::Xfer(uint8_t cmd, const uint8_t* data, int len, uint8_t* rx, std::string* err, bool allow_retry)
{
    uint8_t miso[kFrameSize];
    bool    have_reply = false;
    // 先把上一拍的回复用原 seq 读稳，再发新序号。若先发新帧，从机已经把 rx_ack 前移，
    // 再重发旧 XFER 会让 rx_next 退到 rx_base 后面，环上的 '>' / 末包被卷走。
    const bool     held_xfer = hold_.on && hold_.cmd == kCmdXfer;
    const uint16_t held_seq  = hold_.seq;
    if (allow_retry && hold_.on) {
        const int collected = CollectHoldReply(miso, err);
        if (collected < 0)
            return false;
        have_reply = collected > 0;
    }
    // STATUS/PING/BLK/CTRL 的调用方不看 0x90。上一拍 XFER 的回复（可能正是 658 回退重发的那一帧）
    // 若在这里被读稳却没人收，接收偏移会卡死，658 每两拍回退一次也救不回来（rtt_0200 xd 诊断）。
    // 默认收下；AC658_XFER_ABSORB=0 恢复旧行为（只做对照）。
    if (have_reply && held_xfer && cmd != kCmdXfer) {
        static const bool absorb = [] {
            const char* e = std::getenv("AC658_XFER_ABSORB");
            return !(e && std::atoi(e) == 0);
        }();
        Frame hr;
        if (absorb && Decode(miso, &hr) && hr.cmd == static_cast<uint8_t>(kCmdXfer | kCmdReply) &&
            hr.seq == held_seq) {
            const uint16_t exp0 = stream_.rx_expect();
            ApplyXferReply(hr);
            absorbed_valid_ = true;
            absorbed_seq_   = held_seq;
            if (stream_.rx_expect() != exp0) {
                ++xfer_absorbed_;
                std::fprintf(stderr, "xfer_absorb seq=%u by_cmd=0x%02X expect=%u->%u\n", held_seq, cmd, exp0,
                             stream_.rx_expect());
            }
        }
    }
    const uint16_t seq = seq_;
    seq_ = static_cast<uint16_t>(seq_ + 1);
    uint8_t neu[kFrameSize];
    if (!Transmit(cmd, seq, data, len, neu, err))
        return false;
    if (!have_reply)
        std::memcpy(miso, neu, kFrameSize);
    struct timespec post0, post1;
    const bool stamp_post = time_blk_ && time_slot_ == 1;
    if (stamp_post)
        clock_gettime(CLOCK_MONOTONIC, &post0);
    std::memcpy(rx, miso, kFrameSize);
    hold_.on  = true;
    hold_.cmd = cmd;
    hold_.seq = seq;
    if (len > 0 && data)
        hold_.payload.assign(data, data + len);
    else
        hold_.payload.clear();
    hold_retries_ = 0;
    if (stamp_post) {
        clock_gettime(CLOCK_MONOTONIC, &post1);
        t_post_.Add(MonoUs(post0, post1));
    }
    return true;
}

bool Driver::IntIsUsable()
{
    if (int_checked_)
        return int_usable_;
    int_checked_ = true;
    int_fd_ = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (int_fd_ < 0) {
        std::fprintf(stderr, "PHY_INT cannot read registers, use --gap\n");
        return false;
    }
    const long page = sysconf(_SC_PAGESIZE);
    const off_t iomux_pa = 0x20180028;
    const off_t iomux_base = iomux_pa & ~(off_t)(page - 1);
    void* iomux_map = mmap(nullptr, static_cast<size_t>(page), PROT_READ | PROT_WRITE, MAP_SHARED, int_fd_,
                           iomux_base);
    if (iomux_map == MAP_FAILED) {
        std::fprintf(stderr, "PHY_INT cannot map IOMUX, use --gap\n");
        return false;
    }
    volatile uint32_t* iomux_reg =
        reinterpret_cast<volatile uint32_t*>(static_cast<char*>(iomux_map) + (iomux_pa - iomux_base));
    const uint32_t before = *iomux_reg;
    uint32_t       iomux  = before;
    if (!Gpio1B1IsGpio(before)) {
        const uint32_t wr = Gpio1B1ToGpioWrite();
        *iomux_reg        = wr;
        iomux             = *iomux_reg;
        std::fprintf(stderr, "PHY_INT iomux before=0x%08X write=0x%08X after=0x%08X\n", before, wr, iomux);
    } else {
        std::fprintf(stderr, "PHY_INT iomux already GPIO 0x%08X\n", before);
    }
    munmap(iomux_map, static_cast<size_t>(page));
    if (!Gpio1B1IsGpio(iomux)) {
        std::fprintf(stderr, "PHY_INT IOMUX is not GPIO (0x%08X), use --gap\n", iomux);
        return false;
    }
    const off_t ext_pa = 0x20D80070;
    const off_t ext_base = ext_pa & ~(off_t)(page - 1);
    void* ext_map = mmap(nullptr, static_cast<size_t>(page), PROT_READ, MAP_SHARED, int_fd_, ext_base);
    if (ext_map == MAP_FAILED) {
        std::fprintf(stderr, "PHY_INT cannot map GPIO, use --gap\n");
        return false;
    }
    int_map_     = ext_map;
    int_map_len_ = static_cast<std::size_t>(page);
    int_level_ = reinterpret_cast<volatile uint32_t*>(static_cast<char*>(ext_map) + (ext_pa - ext_base));
    int_usable_ = true;
    return true;
}

void Driver::ReleaseInt()
{
    if (gpio_fd_ >= 0) {
        close(gpio_fd_);
        gpio_fd_ = -1;
    }
    if (gpio_own_ || gpio_exported_) {
        WriteFile("/sys/class/gpio/gpio41/edge", "none\n");
        WriteFile("/sys/class/gpio/gpio41/direction", "in\n");
        WriteFile("/sys/class/gpio/unexport", "41\n");
        gpio_own_      = false;
        gpio_exported_ = false;
    }
    RelaxExportedInput(42);
    if (int_map_) {
        munmap(int_map_, int_map_len_);
        int_map_   = nullptr;
        int_level_ = nullptr;
    }
    if (int_fd_ >= 0) {
        close(int_fd_);
        int_fd_ = -1;
    }
}

bool Driver::SetupEdge()
{
    const char* base = "/sys/class/gpio/gpio41";
    if (access(base, F_OK) != 0) {
        if (!WriteFile("/sys/class/gpio/export", "41\n")) {
            std::fprintf(stderr, "PHY_INT export gpio41 failed: %s\n", std::strerror(errno));
            return false;
        }
        gpio_exported_ = true;
        for (int i = 0; i < 20 && access(base, F_OK) != 0; ++i)
            SleepMs(5);
    }
    gpio_own_ = true;
    if (!WriteFile("/sys/class/gpio/gpio41/direction", "in\n")) {
        std::fprintf(stderr, "PHY_INT direction failed: %s\n", std::strerror(errno));
        return false;
    }
    const char* edges[] = {"both", "rising"};
    bool        edged   = false;
    for (const char* e : edges) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%s\n", e);
        if (!WriteFile("/sys/class/gpio/gpio41/edge", buf))
            continue;
        edge_name_ = e;
        edged      = true;
        break;
    }
    if (!edged) {
        std::fprintf(stderr, "PHY_INT edge failed: %s\n", std::strerror(errno));
        return false;
    }
    gpio_fd_ = open("/sys/class/gpio/gpio41/value", O_RDONLY | O_CLOEXEC);
    if (gpio_fd_ < 0) {
        std::fprintf(stderr, "PHY_INT value open failed: %s\n", std::strerror(errno));
        return false;
    }
    return true;
}

void Driver::EnsureIntWait()
{
    if (int_wait_ != IntWaitKind::kUnset)
        return;
    if (!IntIsUsable()) {
        int_wait_ = IntWaitKind::kGap;
        return;
    }
    if (wait_int_edge_ && SetupEdge()) {
        int_wait_ = IntWaitKind::kEdge;
        std::fprintf(stderr, "PHY_INT wait edge gpio41 %s settle_us=%d\n", edge_name_, settle_us_);
        return;
    }
    int_wait_ = IntWaitKind::kLevel;
    if (wait_int_edge_)
        std::fprintf(stderr, "PHY_INT edge poll unavailable, level poll\n");
    else
        std::fprintf(stderr, "PHY_INT wait level poll high-active bit9 level=%d\n", ReadIntLevel());
}

int Driver::ReadGpioFd()
{
    if (gpio_fd_ < 0)
        return -1;
    char buf[8] = {};
    if (lseek(gpio_fd_, 0, SEEK_SET) < 0)
        return -1;
    const ssize_t n = read(gpio_fd_, buf, sizeof(buf) - 1);
    if (n <= 0)
        return -1;
    if (buf[0] == '1')
        return 1;
    if (buf[0] == '0')
        return 0;
    return -1;
}

bool Driver::WaitForLevel(int want, int timeout_ms, bool* reached)
{
    *reached = false;
    const int now = ReadGpioFd();
    if (now < 0)
        return false;
    if (now == want) {
        *reached = true;
        return true;
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (ElapsedMs(start) < timeout_ms) {
        int left = timeout_ms - ElapsedMs(start);
        if (left < 1)
            left = 1;
        struct pollfd pfd;
        pfd.fd      = gpio_fd_;
        pfd.events  = POLLPRI | POLLERR;
        pfd.revents = 0;
        const int rc    = poll(&pfd, 1, left);
        const int err   = errno;
        const int level = ReadGpioFd();
        if (level < 0)
            return false;
        if (level == want) {
            *reached = true;
            return true;
        }
        // 想等低电平时，不能把「仍然是高」当成命中。
        const IntEdgeAct act = DecideIntEdge(rc, 0, rc < 0 && err == EINTR);
        if (act == IntEdgeAct::kTimeout)
            break;
        if (act == IntEdgeAct::kRetry)
            continue;
    }
    const int last = ReadGpioFd();
    if (last < 0)
        return false;
    *reached = last == want;
    return true;
}

bool Driver::WaitEdge(int timeout_ms, bool* hit)
{
    *hit = false;
    // 武装等待：沿可能发生在进 poll 之前。已经是高就当成 INT 已到。
    // 突发后的结果等待不走这里的「已是高」捷径，见 WaitGapAfterBurst。
    const int now = ReadGpioFd();
    if (now < 0)
        return false;
    if (now == 1) {
        *hit = true;
        return true;
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (ElapsedMs(start) < timeout_ms) {
        int left = timeout_ms - ElapsedMs(start);
        if (left < 1)
            left = 1;
        struct pollfd pfd;
        pfd.fd      = gpio_fd_;
        pfd.events  = POLLPRI | POLLERR;
        pfd.revents = 0;
        const int rc  = poll(&pfd, 1, left);
        const int err = errno;
        const int level = ReadGpioFd();
        if (level < 0)
            return false;
        const IntEdgeAct act = DecideIntEdge(rc, level, rc < 0 && err == EINTR);
        if (act == IntEdgeAct::kHit) {
            *hit = true;
            return true;
        }
        if (act == IntEdgeAct::kTimeout)
            return true;
        if (act == IntEdgeAct::kRetry)
            continue;
    }
    if (ReadGpioFd() == 1)
        *hit = true;
    return true;
}

bool Driver::WaitLevel(int timeout_ms)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    auto stable = [this]() {
        if (ReadIntLevel() != 1)
            return false;
        // 滤掉毛刺，并给从机把 SPI1BUF 装完。确认到高之后再等 200us。
        SpinUs(200);
        return ReadIntLevel() == 1;
    };
    if (stable())
        return true;
    // clock_nanosleep(1ms) 在这块板上会被拉成一个 tick，每帧白等约 10ms。
    const int cap_us = timeout_ms > 0 ? timeout_ms * 1000 : 0;
    int       spun   = 0;
    while (spun < cap_us) {
        SpinUs(200);
        spun += 200;
        if (stable())
            return true;
    }
    return stable();
}

int Driver::ReadIntLevel()
{
    if (!int_level_)
        return -1;
    return (int)((*int_level_ >> 9) & 1u);
}

void Driver::WaitGap()
{
    struct timespec a, b;
    if (!wait_int_) {
        if (time_wait_)
            clock_gettime(CLOCK_MONOTONIC, &a);
        SleepMs(gap_ms_);
        if (time_wait_) {
            clock_gettime(CLOCK_MONOTONIC, &b);
            t_gap_.Add(MonoUs(a, b));
        }
        return;
    }
    EnsureIntWait();
    if (int_wait_ == IntWaitKind::kGap) {
        if (time_wait_)
            clock_gettime(CLOCK_MONOTONIC, &a);
        SleepMs(gap_ms_);
        if (time_wait_) {
            clock_gettime(CLOCK_MONOTONIC, &b);
            t_gap_.Add(MonoUs(a, b));
        }
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &a);
    bool hit = false;
    if (int_wait_ == IntWaitKind::kEdge && !WaitEdge(gap_ms_, &hit)) {
        std::fprintf(stderr, "PHY_INT edge poll failed, level poll\n");
        int_wait_ = IntWaitKind::kLevel;
    }
    if (int_wait_ == IntWaitKind::kLevel)
        hit = WaitLevel(gap_ms_);
    FinishIntWait(a, hit);
}

void Driver::FinishIntWait(const struct timespec& start, bool hit)
{
    last_int_hit_ = hit;
    if (time_wait_) {
        struct timespec b;
        clock_gettime(CLOCK_MONOTONIC, &b);
        const int64_t us = MonoUs(start, b);
        if (hit)
            t_wait_.Add(us);
        else
            t_wait_to_.Add(us);
    }
    const int settle = IntSettleUs(int_wait_ == IntWaitKind::kEdge && hit, settle_us_);
    if (settle > 0) {
        const int64_t spent = SpinUs(settle);
        if (time_wait_)
            t_settle_.Add(spent);
    }
}

bool Driver::WaitGapAfterBurst()
{
    if (!wait_int_) {
        WaitGap();
        return true;
    }
    EnsureIntWait();
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (int_wait_ != IntWaitKind::kEdge && XferPaceMs(wait_int_, xfer_delay_ms_) == 0) {
        const bool hit = WaitBlkResultLevel();
        FinishIntWait(start, hit);
        return hit;
    }
    if (int_wait_ != IntWaitKind::kEdge) {
        WaitGap();
        return true;
    }
    bool low = false;
    if (!WaitForLevel(0, gap_ms_, &low)) {
        std::fprintf(stderr, "PHY_INT edge poll failed, level poll\n");
        int_wait_ = IntWaitKind::kLevel;
        const bool hit = WaitLevel(gap_ms_);
        FinishIntWait(start, hit);
        return true;
    }
    if (!low) {
        ++int_low_timeout_;
        std::fprintf(stderr, "PHY_INT low timeout count=%d\n", int_low_timeout_);
        FinishIntWait(start, false);
        return false;
    }
    bool high = false;
    if (!WaitEdge(gap_ms_, &high)) {
        std::fprintf(stderr, "PHY_INT edge poll failed, level poll\n");
        int_wait_ = IntWaitKind::kLevel;
        high = WaitLevel(gap_ms_);
    }
    FinishIntWait(start, high);
    return true;
}

bool Driver::WaitDmaArmed()
{
    // 武装只看 dma_kick 的 PHY_INT 脉冲，不看 xfer-delay，也不把「一直为低」当成已踢 DMA。
    // 没开 --wait-int 就读不到脉冲，不能用睡眠冒充武装。
    // ARMGO/GO 的结果在 Transmit 里已经采完（覆盖 ioctl 阻塞的那段）。
    if (arm_watch_valid_) {
        const int     verdict = arm_watch_verdict_;
        const int64_t hold_us = arm_watch_hold_us_;
        arm_watch_valid_      = false;
        if (verdict == 1) {
            std::fprintf(stderr, "blk-up dma armed hold_us=%lld\n", static_cast<long long>(hold_us));
            return true;
        }
        if (verdict == 2) {
            std::fprintf(stderr, "blk-up dma not armed reason=reply_high hold_us=%lld\n",
                         static_cast<long long>(hold_us));
            return false;
        }
        std::fprintf(stderr, "blk-up dma not armed reason=pulse_timeout wait_ms=55 level=%d\n", ReadIntLevel());
        return false;
    }
    if (!wait_int_) {
        std::fprintf(stderr, "blk-up dma not armed reason=no_wait_int\n");
        return false;
    }
    EnsureIntWait();
    if (int_wait_ == IntWaitKind::kGap || !int_level_) {
        std::fprintf(stderr, "blk-up dma not armed reason=int_unusable\n");
        return false;
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    bool    saw_high = false;
    int64_t high_at  = 0;
    while (ElapsedMs(start) < 40) {
        const int lv = ReadIntLevel();
        if (lv < 0)
            return false;
        const int64_t high_us = saw_high ? MonoNowUs() - high_at : 0;
        const DmaArmSeen seen = ClassifyDmaArm(saw_high, lv == 1, high_us);
        if (seen == DmaArmSeen::kArmed)
            return true;
        if (seen == DmaArmSeen::kReply) {
            std::fprintf(stderr, "blk-up dma not armed reason=reply_high hold_us=%lld\n",
                         static_cast<long long>(high_us));
            return false;
        }
        if (lv == 1) {
            if (!saw_high) {
                saw_high = true;
                high_at  = MonoNowUs();
            }
        } else if (saw_high && high_us < kDmaArmPulseMinUs) {
            saw_high = false;
        }
        SpinUs(80);
    }
    std::fprintf(stderr, "blk-up dma not armed reason=pulse_timeout wait_ms=%d level=%d\n", ElapsedMs(start),
                 ReadIntLevel());
    return false;
}

bool Driver::WaitBlkResultLevel()
{
    // 突发刚结束时 INT 可能仍是「可以发块」的高。先等它拉低（DMA 进行），再等结果拉高。
    // 一直为高则结果已经装好，最多等 8ms，避免把下一拍控制帧打进还开着的 DMA。
    if (ReadIntLevel() == 1) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        bool low = false;
        while (ElapsedMs(start) < 8) {
            if (ReadIntLevel() == 0) {
                low = true;
                break;
            }
            SpinUs(100);
        }
        if (!low)
            return true;
    }
    return WaitLevel(gap_ms_);
}

bool Driver::Burst(const uint8_t* tx, uint8_t* rx, int len, uint32_t hz, std::string* err)
{
    spi_.set_speed_hz(hz);
    const bool ok = spi_.Transfer(tx, rx, static_cast<std::size_t>(len), err);
    if (time_blk_ && time_slot_ == 1 && spi_.pace_timed())
        t_fixed_.Add(spi_.last_pace_us());
    if (time_blk_ && time_slot_ == 1 && spi_.ioctl_timed())
        t_dma_.Add(spi_.last_ioctl_us());
    spi_.set_speed_hz(ctrl_hz_);
    return ok;
}

bool Driver::Transact(uint8_t cmd, const uint8_t* data, int len, Frame* rep, bool* decoded, std::string* err,
                      bool before_flush)
{
    uint8_t rx[kFrameSize];
    if (!Xfer(cmd, data, len, rx, err, !before_flush))
        return false;
    const bool ok = Decode(rx, rep);
    if (decoded)
        *decoded = ok;
    LogRx(*rep, ok, before_flush);
    return true;
}

void Driver::ApplyXferReply(const Frame& rep)
{
    // 测试用：AC658_TEST_DROP_XFER=N 时，每 N 个带数据的 XFER 回复丢一个（当成没收到），
    // 造出 658 要重发的场景，验证尾部重发。正式运行不设。
    static const int drop_n = [] {
        const char* e = std::getenv("AC658_TEST_DROP_XFER");
        return e ? std::atoi(e) : 0;
    }();
    static unsigned  drop_ctr = 0;
    if (drop_n > 0) {
        XferReply peek;
        if (ParseXferReply(rep.payload.data(), rep.payload.size(), &peek) && peek.len > 0 &&
            ++drop_ctr % static_cast<unsigned>(drop_n) == 0) {
            std::fprintf(stderr, "test drop xfer seq=%u rx_off=%u len=%d\n", rep.seq, peek.rx_off, peek.len);
            return;
        }
    }
    const uint16_t exp0 = stream_.rx_expect();
    stream_.ApplyXfer(rep.payload.data(), rep.payload.size());
    XferReply xr;
    if (!ParseXferReply(rep.payload.data(), rep.payload.size(), &xr))
        return;
    last_rx_unsent_ = xr.rx_avail;
    if (xr.len <= 0)
        return;
    if (stream_.rx_expect() == exp0) {
        if (xfer_reject_streak_ != 0xFFFF)
            ++xfer_reject_streak_;
        ++xfer_reject_total_;
    } else {
        xfer_reject_streak_ = 0;
    }
}

bool Driver::PollOnce(int wait_ms, std::string* err)
{
    ++dn_stats_.xfer_polls;
    if (wait_ms > 1)
        SleepMs(wait_ms - 1);
    uint8_t body[kPayloadMax];
    const int n = stream_.FillXfer(body);
    Frame     rep;
    bool      decoded = false;
    if (!Transact(kCmdXfer, body, n, &rep, &decoded, err))
        return false;
    if (decoded && rep.cmd == static_cast<uint8_t>(kCmdXfer | kCmdReply)) {
        if (!(absorbed_valid_ && rep.seq == absorbed_seq_))
            ApplyXferReply(rep);
    }
    absorbed_valid_ = false;
    if (stream_.txq().empty())
        redact_tx_ = false;
    return true;
}

bool Driver::ResetStream(std::string* err)
{
    uint8_t probe[4];
    std::memset(probe, 0, sizeof probe);
    Frame rep;
    bool  decoded = false;
    if (!Transact(kCmdXfer, probe, 4, &rep, &decoded, err, true))
        return false;
    SleepMs(2);
    if (!Transact(kCmdXfer, probe, 4, &rep, &decoded, err, true))
        return false;
    uint8_t flush[6];
    FlushRequest(flush, session_id_);
    SleepMs(2);
    if (!Transact(kCmdCtrl, flush, 6, &rep, &decoded, err))
        return false;
    bool saw = false;
    for (int i = 0; i < 4 && !saw; ++i) {
        SleepMs(2);
        if (!Transact(kCmdPing, nullptr, 0, &rep, &decoded, err))
            return false;
        if (decoded && rep.cmd == static_cast<uint8_t>(kCmdCtrl | kCmdReply) && rep.payload.size() >= 6)
            saw = true;
    }
    if (!saw) {
        std::fprintf(stderr, "flush reply missing\n");
        return false;
    }
    FlushReply fr;
    if (!ParseFlushReply(rep.payload.data(), rep.payload.size(), &fr))
        return false;
    if (fr.has_ext) {
        std::fprintf(stderr,
                     "flush tx_expect=%u rx_base=%u rx_next=%u fw=0x%08X dirty=%u remain=0x%08X session=0x%08X\n",
                     fr.tx_expect, fr.rx_base, fr.rx_next, fr.fw_build, fr.dirty, fr.remain, fr.session);
    } else {
        std::fprintf(stderr, "flush tx_expect=%u rx_base=%u session_sent=0x%08X short_reply=1\n", fr.tx_expect,
                     fr.rx_base, session_id_);
    }
    stream_.Clear();
    if (fr.status != 0) {
        std::fprintf(stderr, "flush status=%u\n", fr.status);
        return false;
    }
    if (fr.tx_expect != 0 || fr.rx_base != 0 || (fr.has_ext && fr.rx_next != 0)) {
        std::fprintf(stderr, "flush left nonzero offsets\n");
        return false;
    }
    if (fr.has_ext && fr.session != session_id_) {
        std::fprintf(stderr, "flush session mismatch sent=0x%08X echo=0x%08X\n", session_id_, fr.session);
        return false;
    }
    return true;
}

bool Driver::WaitModemReady(std::string* err)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    uint8_t last_flags = 0;
    bool    have_flags = false;
    uint8_t rx[kFrameSize];
    // 上一拍 PING 的回复还在从机里。这一拍把它时钟出来，同时发出第一条 STATUS。
    if (!Xfer(kCmdStatus, nullptr, 0, rx, err))
        return false;
    while (true) {
        if (!Xfer(kCmdStatus, nullptr, 0, rx, err))
            return false;
        Frame rep;
        if (Decode(rx, &rep) && rep.cmd == static_cast<uint8_t>(kCmdStatus | kCmdReply) && rep.payload.size() >= 2) {
            last_flags = rep.payload[1];
            have_flags = true;
        }
        const ReadyWait step = ReadyWaitState(ElapsedMs(start), ready_ms_, have_flags, last_flags);
        if (step == ReadyWait::kReady) {
            std::fprintf(stderr, "modem ready flags=0x%02X\n", last_flags);
            if (uart_baud_req_ == 0 || uart_baud_req_ == kUartBaudDefault || uart_baud_applied_)
                return true;
            uart_baud_applied_ = true;
            uint8_t be[4] = {
                static_cast<uint8_t>(uart_baud_req_ >> 24),
                static_cast<uint8_t>(uart_baud_req_ >> 16),
                static_cast<uint8_t>(uart_baud_req_ >> 8),
                static_cast<uint8_t>(uart_baud_req_),
            };
            std::fprintf(stderr, "uart baud switch %u\n", uart_baud_req_);
            if (Ctrl(kCtrlSetBaud, be, 4) != 0) {
                if (err)
                    *err = "set baud";
                return false;
            }
            return WaitModemReady(err);
        }
        if (step == ReadyWait::kTimeout) {
            if (have_flags)
                std::fprintf(stderr, "modem not ready flags=0x%02X\n", last_flags);
            else
                std::fprintf(stderr, "modem not ready flags=missing\n");
            if (err)
                *err = "modem not ready";
            return false;
        }
        const int left  = ready_ms_ - ElapsedMs(start);
        const int pause = left < 20 ? left : 20;
        if (pause > 1)
            SleepMs(pause - 1);
    }
}

bool Driver::Start(std::string* err)
{
    if (started_)
        return true;
    if (!ResetStream(err))
        return false;
    if (!WaitModemReady(err))
        return false;
    started_ = true;
    return true;
}

int Driver::ExchangeAt(const std::string& cmd, int timeout_ms)
{
    std::string err;
    if (!Start(&err)) {
        std::fprintf(stderr, "reset failed: %s\n", err.c_str());
        return 1;
    }
    std::string line = cmd;
    if (line.empty() || line.back() != '\r')
        line.push_back('\r');
    if (line.find("MQTTCONN") != std::string::npos)
        redact_tx_ = true;
    stream_.SetTx(line);
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    // 只把这次调用之后新到的字节当这条 AT 的应答。前面已经收下的 OK 不算。
    const std::size_t mark  = stream_.rxq().size();
    std::string       shown = stream_.rxq();
    int               quiet = 0;
    while (ElapsedMs(start) <= timeout_ms) {
        const std::string& rx      = stream_.rxq();
        const bool         replied = rx.size() >= mark && HasAtResult(rx.substr(mark));
        const bool         pending = !stream_.txq().empty() || !replied;
        const int          wait    = pending ? 1 : idle_ms_;
        const std::size_t  before  = rx.size();
        if (!PollOnce(wait, &err)) {
            std::fprintf(stderr, "xfer failed: %s\n", err.c_str());
            return 1;
        }
        if (stream_.rxq().size() > shown.size()) {
            std::fwrite(stream_.rxq().data() + shown.size(), 1, stream_.rxq().size() - shown.size(), stdout);
            std::fflush(stdout);
            shown = stream_.rxq();
            quiet = 0;
        } else if (replied && stream_.txq().empty() && stream_.rxq().size() == before) {
            quiet += wait > 0 ? wait : 1;
            if (quiet >= 80)
                break;
        }
    }
    std::printf("\n");
    if (stream_.rxq().size() < mark || !HasAtResult(stream_.rxq().substr(mark))) {
        std::fprintf(stderr, "no OK/ERROR in reply (%zu bytes)\n", stream_.rxq().size() - mark);
        return 2;
    }
    return 0;
}

bool Driver::Poll(int wait_ms, std::string* err)
{
    if (!started_) {
        if (err)
            *err = "v2 driver not started";
        return false;
    }
    return PollOnce(wait_ms, err);
}

bool Driver::Write(const std::string& bytes, std::string* err)
{
    if (!started_) {
        if (err)
            *err = "v2 driver not started";
        return false;
    }
    if (bytes.find("MQTTCONN") != std::string::npos)
        redact_tx_ = true;
    stream_.AppendTx(bytes);
    return true;
}

bool Driver::ReadStatusInto(Status* st, std::string* err)
{
    uint8_t rx[kFrameSize];
    if (!Xfer(kCmdStatus, nullptr, 0, rx, err))
        return false;
    // --wait-int 时下一拍会等 PHY_INT，不必再睡 1ms（这块板上 1ms 会被拉成一个 tick）。
    if (!wait_int_)
        SleepMs(1);
    if (!Xfer(kCmdPing, nullptr, 0, rx, err))
        return false;
    Frame rep;
    if (!Decode(rx, &rep) || rep.cmd != static_cast<uint8_t>(kCmdStatus | kCmdReply))
        return false;
    if (!ParseStatus(rep.payload.data(), rep.payload.size(), st))
        return false;
    last_rx_unsent_ = st->rx_unsent;
    // 658 重启后流偏移、会话都对不上，主机自己察觉不到，只能看开机时长倒退。
    if (have_uptime_ && st->uptime_s + 2 < last_uptime_s_) {
        mcu_restart_seen_ = true;
        std::fprintf(stderr, "mcu uptime went back %u -> %u\n", last_uptime_s_, st->uptime_s);
    }
    last_uptime_s_ = st->uptime_s;
    have_uptime_   = true;
    return true;
}

int Driver::ReadStatus()
{
    std::string err;
    Status      st;
    if (!ReadStatusInto(&st, &err)) {
        std::fprintf(stderr, "status failed: %s\n", err.c_str());
        return 1;
    }
    PrintStatus(st);
    return 0;
}

bool Driver::SnapshotStatus(Status* st, std::string* err)
{
    if (!st) {
        if (err)
            *err = "null status";
        return false;
    }
    return ReadStatusInto(st, err);
}

int Driver::ReadInfo()
{
    std::string err;
    if (!ResetStream(&err)) {
        std::fprintf(stderr, "flush failed: %s\n", err.empty() ? "no reply" : err.c_str());
        return 1;
    }
    uint8_t   body[1];
    const int n = CtrlRequest(kCtrlInfo, nullptr, 0, body);
    if (n != 1) {
        std::fprintf(stderr, "info request build failed\n");
        return 1;
    }
    Frame          rep;
    bool           decoded  = false;
    const uint16_t ctrl_seq = seq_;
    if (!Transact(kCmdCtrl, body, n, &rep, &decoded, &err)) {
        std::fprintf(stderr, "info send failed: %s\n", err.c_str());
        return 1;
    }
    CtrlReply cr;
    bool      saw = false;
    for (int i = 0; i < 4 && !saw; ++i) {
        SleepMs(2);
        if (!Transact(kCmdPing, nullptr, 0, &rep, &decoded, &err)) {
            std::fprintf(stderr, "info clock failed: %s\n", err.c_str());
            return 1;
        }
        if (decoded && rep.seq == ctrl_seq && ParseCtrlReply(rep.cmd, rep.payload.data(), rep.payload.size(), &cr))
            saw = true;
    }
    if (!saw) {
        std::fprintf(stderr, "info reply missing\n");
        return 2;
    }
    if (!cr.accepted) {
        std::fprintf(stderr, "info rejected status=%u %s\n", cr.status, CtrlErrName(cr.status));
        return 2;
    }
    InfoReply info;
    if (!ParseInfoReply(rep.payload.data(), rep.payload.size(), &info) || info.status != 0) {
        std::fprintf(stderr, "info payload rejected\n");
        return 2;
    }
    std::printf("info ver=%u dirty=%u fw=0x%08X built=%u remain=0x%08X\n", info.ver, info.dirty, info.fw_build,
                info.build_unix, info.remain);
    std::fflush(stdout);
    return 0;
}

static void PrintDnDiagLine(const DnDiagArm& d)
{
    if (d.is_summary) {
        std::fprintf(stderr,
                     "dn_diag summary count=%u head=%u last_emit_start=%u last_emit_len=%u\n", d.count, d.head,
                     d.emit_start, d.emit_len);
        return;
    }
    std::fprintf(stderr,
                 "dn_diag slot rel=%u ring=%u rx_r=%u rx_w=%u rx_base=%u rx_next=%u rx_ack=%u "
                 "rx_unsent=%u ring_used=%u arm_idx=%u rx_dn_phys=%u rx_idx=%u idx_use_dn=%u idx_match=%u "
                 "blen=%u arm_crc=%04x emit_start=%u emit_len=%u\n",
                 d.rel_slot, d.ring_slot, d.rx_r, d.rx_w, d.rx_base, d.rx_next, d.rx_ack, d.rx_unsent, d.ring_used,
                 d.arm_idx, d.rx_dn_phys, d.rx_idx_u16, d.idx_use_dn, d.idx_match, d.blen, d.arm_crc, d.emit_start,
                 d.emit_len);
}

bool Driver::ReadDnDiag(uint8_t slot, DnDiagArm* out, std::string* err)
{
    if (!out) {
        if (err)
            *err = "null out";
        return false;
    }
    if (!started_) {
        if (err)
            *err = "not started";
        return false;
    }
    uint8_t req[2] = {kCtrlDnDiag, slot};
    Frame          rep;
    bool           decoded  = false;
    const uint16_t ctrl_seq = seq_;
    std::string    local_err;
    if (!Transact(kCmdCtrl, req, 2, &rep, &decoded, &local_err)) {
        if (err)
            *err = local_err;
        return false;
    }
    YieldSpi(6);
    CtrlReply cr;
    bool      saw = false;
    for (int i = 0; i < 8 && !saw; ++i) {
        SleepMs(4);
        if (!Transact(kCmdPing, nullptr, 0, &rep, &decoded, &local_err)) {
            if (err)
                *err = local_err;
            return false;
        }
        if (decoded && rep.seq == ctrl_seq && ParseCtrlReply(rep.cmd, rep.payload.data(), rep.payload.size(), &cr))
            saw = true;
    }
    if (!saw || !cr.accepted) {
        if (err)
            *err = "dn_diag reply missing";
        return false;
    }
    if (!ParseDnDiagReply(rep.payload.data(), rep.payload.size(), out)) {
        if (err)
            *err = "dn_diag parse";
        return false;
    }
    return true;
}

int Driver::PrintDnDiagAll()
{
    std::string err;
    DnDiagArm   sum;
    if (!ReadDnDiag(0xFF, &sum, &err)) {
        std::fprintf(stderr, "dn_diag summary fail: %s\n", err.c_str());
        return 1;
    }
    PrintDnDiagLine(sum);
    for (uint8_t i = 0; i < sum.count && i < 16; ++i) {
        DnDiagArm d;
        if (!ReadDnDiag(i, &d, &err)) {
            std::fprintf(stderr, "dn_diag slot %u fail: %s\n", i, err.c_str());
            return 1;
        }
        PrintDnDiagLine(d);
    }
    return 0;
}

static uint16_t XdBe16(const uint8_t* p)
{
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

static long long XdMonoMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<long long>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

bool Driver::ReadXferDiagRaw(uint8_t slot, std::vector<uint8_t>* payload, std::string* err)
{
    if (!payload) {
        if (err)
            *err = "null out";
        return false;
    }
    if (!started_) {
        if (err)
            *err = "not started";
        return false;
    }
    uint8_t        req[2]   = {kCtrlXferDiag, slot};
    Frame          rep;
    bool           decoded  = false;
    const uint16_t ctrl_seq = seq_;
    std::string    local_err;
    if (!Transact(kCmdCtrl, req, 2, &rep, &decoded, &local_err)) {
        if (err)
            *err = local_err;
        return false;
    }
    YieldSpi(6);
    CtrlReply cr;
    bool      saw = false;
    for (int i = 0; i < 8 && !saw; ++i) {
        SleepMs(4);
        if (!Transact(kCmdPing, nullptr, 0, &rep, &decoded, &local_err)) {
            if (err)
                *err = local_err;
            return false;
        }
        if (decoded && rep.seq == ctrl_seq && ParseCtrlReply(rep.cmd, rep.payload.data(), rep.payload.size(), &cr))
            saw = true;
    }
    if (!saw || !cr.accepted) {
        if (err)
            *err = saw ? "xfer_diag rejected" : "xfer_diag reply missing";
        return false;
    }
    payload->assign(rep.payload.begin(), rep.payload.end());
    return true;
}

int Driver::PrintXferDiag(const char* tag, int max_slots)
{
    std::vector<uint8_t> p;
    std::string          err;
    const long long      t   = XdMonoMs();
    const unsigned       exp = stream_.rx_expect();
    if (!ReadXferDiagRaw(0xFF, &p, &err) || p.size() < 22) {
        std::fprintf(stderr, "xd_sum tag=%s fail=%s mono_ms=%lld\n", tag, err.empty() ? "short" : err.c_str(), t);
        return -1;
    }
    const int count = XdBe16(&p[2]);
    std::fprintf(stderr,
                 "xd_sum tag=%s count=%d total=%u head=%u slots=%u rx_base=%u rx_next=%u rx_end=%u e1=%u e2=%u hist=%u "
                 "c_rewind=%u host_expect=%u host_streak=%u host_rej_total=%u mono_ms=%lld\n",
                 tag, count, XdBe16(&p[4]), p[6], p[7], XdBe16(&p[8]), XdBe16(&p[10]), XdBe16(&p[12]), XdBe16(&p[14]),
                 XdBe16(&p[16]), p[18], XdBe16(&p[20]), exp, static_cast<unsigned>(xfer_reject_streak_),
                 static_cast<unsigned>(xfer_reject_total_), t);
    int       printed = 0;
    const int want    = max_slots < count ? max_slots : count;
    for (int slot = 0; slot < want; slot += 2) {
        if (!ReadXferDiagRaw(static_cast<uint8_t>(slot), &p, &err) || p.size() < 3) {
            std::fprintf(stderr, "xd_rec tag=%s slot=%d fail=%s\n", tag, slot, err.c_str());
            break;
        }
        const int cnt = p[2];
        for (int k = 0; k < cnt && 3 + (k + 1) * 24 <= static_cast<int>(p.size()); ++k) {
            const uint8_t* r = &p[3 + k * 24];
            std::fprintf(stderr,
                         "xd_rec tag=%s slot=%d kind=%u seq=%u ack=%u base0=%u next0=%u next1=%u e1=%u e2=%u end=%u "
                         "rep=%u n=%u hist=%u fl=0x%02X\n",
                         tag, slot + k, r[21], XdBe16(r + 0), XdBe16(r + 2), XdBe16(r + 4), XdBe16(r + 6),
                         XdBe16(r + 8), XdBe16(r + 10), XdBe16(r + 12), XdBe16(r + 14), XdBe16(r + 16),
                         XdBe16(r + 18), r[20], r[22]);
            ++printed;
        }
    }
    return printed;
}

int Driver::Ctrl(uint8_t sub, const uint8_t* extra, int extra_len)
{
    uint8_t body[kPayloadMax];
    const int n = CtrlRequest(sub, extra, extra_len, body);
    if (n < 0) {
        std::fprintf(stderr, "ctrl payload too long\n");
        return 1;
    }
    std::string err;
    Frame       rep;
    bool        decoded  = false;
    const uint16_t ctrl_seq = seq_;
    if (!Transact(kCmdCtrl, body, n, &rep, &decoded, &err)) {
        std::fprintf(stderr, "ctrl send failed: %s\n", err.c_str());
        return 1;
    }
    CtrlReply cr;
    bool      saw = false;
    for (int i = 0; i < 4 && !saw; ++i) {
        SleepMs(2);
        if (!Transact(kCmdPing, nullptr, 0, &rep, &decoded, &err)) {
            std::fprintf(stderr, "ctrl clock failed: %s\n", err.c_str());
            return 1;
        }
        if (decoded && rep.seq == ctrl_seq &&
            ParseCtrlReply(rep.cmd, rep.payload.data(), rep.payload.size(), &cr))
            saw = true;
    }
    if (!saw) {
        std::fprintf(stderr, "ctrl reply missing\n");
        return 2;
    }
    if (cr.cmd == kCmdError) {
        std::printf("ctrl reply cmd=0xFF status=%u %s data=", cr.status, CtrlErrName(cr.status));
    } else {
        std::printf("ctrl reply cmd=0x93 sub=%u status=%u data=", cr.sub, cr.status);
    }
    Hex(stdout, rep.payload.data(), static_cast<int>(rep.payload.size()));
    std::fputc('\n', stdout);
    return cr.accepted ? 0 : 2;
}

namespace {

bool WriteSysfs(const char* path, const char* val)
{
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const std::size_t n = std::strlen(val);
    const ssize_t     w = write(fd, val, n);
    close(fd);
    return w == static_cast<ssize_t>(n);
}

int ReadSysfsInt(const char* path)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char    buf[16];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    return std::atoi(buf);
}

void LogBeijingMs(const char* tag)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    // 板端 RTC 常为 UTC；无 tzdata 时 localtime 不偏移，手动 +8h 记北京时间。
    ts.tv_sec += 8 * 3600;
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    std::fprintf(stderr, "%s beijing=%04d-%02d-%02d %02d:%02d:%02d.%03ld\n", tag, tm.tm_year + 1900, tm.tm_mon + 1,
                 tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
}

bool MapIomuxReg(int* mem_fd, volatile uint32_t** reg, std::string* err)
{
    if (*mem_fd >= 0) {
        const long     page = sysconf(_SC_PAGESIZE);
        const off_t    iomux_pa = 0x20180028;
        const off_t    iomux_base = iomux_pa & ~(off_t)(page - 1);
        void*          iomux_map = mmap(nullptr, static_cast<size_t>(page), PROT_READ | PROT_WRITE, MAP_SHARED, *mem_fd,
                                        iomux_base);
        if (iomux_map == MAP_FAILED) {
            if (err)
                *err = "iomux mmap";
            return false;
        }
        *reg = reinterpret_cast<volatile uint32_t*>(static_cast<char*>(iomux_map) + (iomux_pa - iomux_base));
        return true;
    }
    *mem_fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (*mem_fd < 0) {
        if (err)
            *err = "open /dev/mem";
        return false;
    }
    return MapIomuxReg(mem_fd, reg, err);
}

}  // namespace

bool EnsurePhyRstIomux(volatile uint32_t* iomux_reg, std::string* err)
{
    if (!iomux_reg) {
        if (err)
            *err = "no iomux";
        return false;
    }
    const uint32_t before = *iomux_reg;
    if (Gpio1B2IsGpio(before)) {
        std::fprintf(stderr, "PHY_RST iomux already GPIO 0x%08X\n", before);
        return true;
    }
    const uint32_t wr = Gpio1B2ToGpioWrite();
    *iomux_reg      = wr;
    const uint32_t after = *iomux_reg;
    std::fprintf(stderr, "PHY_RST iomux before=0x%08X write=0x%08X after=0x%08X\n", before, wr, after);
    if (!Gpio1B2IsGpio(after)) {
        if (err)
            *err = "PHY_RST iomux not GPIO";
        return false;
    }
    return true;
}

int Driver::HardResetPhyRst()
{
    setenv("TZ", "Asia/Shanghai", 1);
    tzset();
    int                mem_fd = -1;
    volatile uint32_t* iomux_reg = nullptr;
    std::string        err;
    if (!MapIomuxReg(&mem_fd, &iomux_reg, &err)) {
        std::fprintf(stderr, "PHY_RST iomux map fail: %s\n", err.c_str());
        return 1;
    }
    if (!EnsurePhyRstIomux(iomux_reg, &err)) {
        std::fprintf(stderr, "PHY_RST iomux fail: %s\n", err.c_str());
        if (mem_fd >= 0)
            close(mem_fd);
        return 1;
    }
    (void)WriteSysfs("/sys/class/gpio/export", "42");
    if (!WriteSysfs("/sys/class/gpio/gpio42/direction", "out")) {
        std::fprintf(stderr, "PHY_RST gpio42 direction out fail\n");
        close(mem_fd);
        return 1;
    }
    LogBeijingMs("PHY_RST assert-low-start");
    if (!WriteSysfs("/sys/class/gpio/gpio42/value", "0")) {
        std::fprintf(stderr, "PHY_RST gpio42 value 0 fail\n");
        close(mem_fd);
        return 1;
    }
    const int rb_low = ReadSysfsInt("/sys/class/gpio/gpio42/value");
    std::fprintf(stderr, "PHY_RST gpio42 readback_low=%d (expect 0)\n", rb_low);
    usleep(10000);
    (void)WriteSysfs("/sys/class/gpio/gpio42/value", "1");
    (void)WriteSysfs("/sys/class/gpio/gpio42/direction", "in");
    LogBeijingMs("PHY_RST released-input");
    const int rb_hi = ReadSysfsInt("/sys/class/gpio/gpio42/value");
    std::fprintf(stderr, "PHY_RST gpio42 readback_release=%d\n", rb_hi);
    if (mem_fd >= 0)
        close(mem_fd);
    SleepMs(8000);
    return rb_low == 0 ? 0 : 2;
}

int Driver::PulsePhyRstForTest()
{
    int                mem_fd    = -1;
    volatile uint32_t* iomux_reg = nullptr;
    std::string        err;
    if (!MapIomuxReg(&mem_fd, &iomux_reg, &err) || !EnsurePhyRstIomux(iomux_reg, &err)) {
        std::fprintf(stderr, "PHY_RST pulse setup fail: %s\n", err.c_str());
        if (mem_fd >= 0)
            close(mem_fd);
        return 1;
    }
    (void)WriteSysfs("/sys/class/gpio/export", "42");
    const bool ok = WriteSysfs("/sys/class/gpio/gpio42/direction", "out") &&
                    WriteSysfs("/sys/class/gpio/gpio42/value", "0");
    usleep(10000);
    (void)WriteSysfs("/sys/class/gpio/gpio42/value", "1");
    (void)WriteSysfs("/sys/class/gpio/gpio42/direction", "in");
    if (mem_fd >= 0)
        close(mem_fd);
    return ok ? 0 : 1;
}

int Driver::RestartAfterPhyRst(std::string* err)
{
    const int rc = HardResetPhyRst();
    if (rc != 0)
        return rc;
    started_ = false;
    stream_.Clear();
    return Start(err) ? 0 : 1;
}

bool Driver::FlushStream(std::string* err)
{
    return ResetStream(err);
}

bool Driver::SyncHostUartStream(std::string* err)
{
    Status st{};
    if (!ReadStatusInto(&st, err)) {
        std::fprintf(stderr, "tcp_http_get_sync_stream sync_stream_fail reason=status_before\n");
        if (err && err->empty())
            *err = "sync_stream_fail status_before";
        return false;
    }
    std::fprintf(stderr, "tcp_http_get_sync_stream before rx_unsent=%u rx_expect=%u\n",
                 static_cast<unsigned>(st.rx_unsent), static_cast<unsigned>(stream_.rx_expect()));
    if (!FlushStream(err)) {
        std::fprintf(stderr, "tcp_http_get_sync_stream sync_stream_fail reason=flush_stream detail=%s\n",
                     err ? err->c_str() : "");
        if (err && err->empty())
            *err = "sync_stream_fail flush";
        return false;
    }
    stream_.Clear();
    stream_.set_rx_expect(0);
    if (!stream_.rxq().empty())
        stream_.DropRx(stream_.rxq().size());
    ResetDownPathStats();
    if (!ReadStatusInto(&st, err)) {
        std::fprintf(stderr, "tcp_http_get_sync_stream sync_stream_fail reason=status_after\n");
        if (err && err->empty())
            *err = "sync_stream_fail status_after";
        return false;
    }
    std::fprintf(stderr, "tcp_http_get_sync_stream after rx_unsent=%u rx_expect=%u\n",
                 static_cast<unsigned>(st.rx_unsent), static_cast<unsigned>(stream_.rx_expect()));
    if (st.rx_unsent > 0) {
        std::fprintf(stderr, "tcp_http_get_sync_stream sync_stream_fail reason=rx_unsent_remain %u\n",
                     static_cast<unsigned>(st.rx_unsent));
        if (err)
            *err = "sync_stream_fail rx_unsent";
        return false;
    }
    return true;
}

int Driver::SoftReset()
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    std::string err;
    Status      before{};
    if (ReadStatusInto(&before, &err))
        std::printf("reset-658-soft before fw=0x%08X\n", before.fw_build);
    else
        std::printf("reset-658-soft before fw=missing\n");

    uint8_t body[3];
    McuResetRequest(body);
    Frame rep;
    bool  decoded = false;
    // 回复晚一拍。这一拍只把命令送出去，不跟 PING，所以读不到 0x93。
    if (!Transact(kCmdCtrl, body, 3, &rep, &decoded, &err)) {
        std::fprintf(stderr, "mcu reset send failed: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "mcu reset sent, not waiting for 0x93\n");
    SleepMs(kMcuResetSettleMs);

    started_     = false;
    have_uptime_ = false;
    stream_.Clear();
    bool flushed = false;
    while (ElapsedMs(t0) < ready_ms_) {
        if (ResetStream(&err)) {
            flushed = true;
            break;
        }
        const int left = ready_ms_ - ElapsedMs(t0);
        if (left <= 0)
            break;
        SleepMs(left < 200 ? left : 200);
    }
    if (!flushed) {
        std::fprintf(stderr, "mcu reset flush failed\n");
        return 1;
    }
    const int saved = ready_ms_;
    int       left  = ready_ms_ - ElapsedMs(t0);
    if (left < 1)
        left = 1;
    ready_ms_       = left;
    const bool ready = WaitModemReady(&err);
    ready_ms_        = saved;
    if (!ready) {
        std::fprintf(stderr, "mcu reset not ready: %s\n", err.c_str());
        return 1;
    }
    started_ = true;
    Status after{};
    if (!ReadStatusInto(&after, &err)) {
        std::fprintf(stderr, "mcu reset status failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("reset-658-soft after fw=0x%08X elapsed=%dms\n", after.fw_build, ElapsedMs(t0));
    return 0;
}

void Driver::ResetStatusPeak()
{
    status_peak_.Reset();
    last_peak_sample_ms_ = 0;
}

bool Driver::SampleStatusPeakNow(std::string* err)
{
    Status st;
    if (!ReadStatusInto(&st, err))
        return false;
    status_peak_.Update(st);
    return true;
}

void Driver::MaybeSampleStatusPeak(int now_ms)
{
    if (now_ms <= 0)
        return;
    if (last_peak_sample_ms_ != 0 && now_ms - last_peak_sample_ms_ < 1000)
        return;
    last_peak_sample_ms_ = now_ms;
    (void)SampleStatusPeakNow(nullptr);
}

Driver::TimingSnap Driver::TimingSnapNow() const
{
    TimingSnap s;
    s.prep       = t_prep_.sum_us;
    s.fixed      = t_fixed_.sum_us;
    s.gap        = t_gap_.sum_us;
    s.wait       = t_wait_.sum_us;
    s.wait_to    = t_wait_to_.sum_us;
    s.ctrl       = t_ctrl_.sum_us;
    s.retry      = t_retry_.sum_us;
    s.tail       = t_tail_.sum_us;
    s.dma        = t_dma_.sum_us;
    s.post       = t_post_.sum_us;
    s.settle     = t_settle_.sum_us;
    s.block_wall = t_block_.sum_us;
    s.block_n    = t_block_.n;
    return s;
}

void Driver::PrintBlkTimelineSummary(const char* tag) const
{
    double gap = 0, gap_st = 0, gap_ot = 0, body = 0, prep = 0, fixed = 0, wi = 0, ctrl = 0, retry = 0, dma = 0;
    double post = 0, settle = 0, bres = 0, fin = 0, fwait = 0, ftail = 0, fping = 0, iter = 0;
    int    pings = 0;
    for (const BlkTimelineRow& r : blk_timeline_rows_) {
        gap += r.gap_ms;
        gap_st += r.gap_status_ms;
        gap_ot += r.gap_other_ms;
        body += r.body_ms;
        prep += r.prep_ms;
        fixed += r.fixed_ms;
        wi += r.wait_int_ms;
        ctrl += r.ctrl_ms;
        retry += r.retry_ms;
        dma += r.dma_ms;
        post += r.post_ms;
        settle += r.settle_ms;
        bres += r.body_resid_ms;
        fin += r.finish_ms;
        fwait += r.finish_wait_ms;
        ftail += r.finish_tail_ms;
        fping += r.finish_ping_ms;
        iter += r.iter_ms;
        pings += r.ping_tries;
    }
    const int n = static_cast<int>(blk_timeline_rows_.size());
    std::printf(
        "blk-timeline-summary tag=%s blocks=%d gap_ms=%.2f gap_status_ms=%.2f gap_other_ms=%.2f body_ms=%.2f "
        "prep_ms=%.2f fixed_ms=%.2f wait_int_ms=%.2f ctrl_ms=%.2f retry_ms=%.2f dma_ms=%.2f post_ms=%.2f "
        "settle_ms=%.2f body_resid_ms=%.2f finish_ms=%.2f finish_wait_ms=%.2f finish_tail_ms=%.2f "
        "finish_ping_ms=%.2f iter_sum_ms=%.2f ping_tries=%d\n",
        tag ? tag : "", n, gap, gap_st, gap_ot, body, prep, fixed, wi, ctrl, retry, dma, post, settle, bres, fin,
        fwait, ftail, fping, iter, pings);
}

void Driver::ResetBlkTimingStats()
{
    t_wait_    = {};
    t_wait_to_ = {};
    t_gap_     = {};
    t_ctrl_    = {};
    t_retry_   = {};
    t_tail_    = {};
    t_dma_     = {};
    t_block_   = {};
    t_prep_    = {};
    t_fixed_   = {};
    t_post_    = {};
    t_resid_   = {};
    t_settle_  = {};
    blk_ping_tries_ = 0;
}

bool Driver::BlkUpConsumeOutstandingMiso(const uint8_t* rx, std::string* err)
{
    if (!blk_up_outstanding_)
        return true;
    // 结果帧没在这一拍 MISO 上：孤立 BLK 仍突发下一块。pipe 已把上一段从队列丢掉，
    // 这里同样按已提交放行，避免 HTTP 上传在武装成功后被 result missing 掐断。
    const auto assume_commit = [this, err]() {
        std::fprintf(stderr, "blk-up result unseen seq=%u len=%d assume_commit=1\n", blk_up_out_seq_,
                     blk_up_out_len_);
        if (blk_up_pipe_dropped_) {
            blk_up_pipe_hold_.clear();
            blk_up_pipe_dropped_ = false;
        } else {
            const int drop = blk_up_out_len_;
            if (drop > 0 && static_cast<std::size_t>(drop) <= stream_.txq().size())
                stream_.DropTx(static_cast<std::size_t>(drop));
        }
        blk_up_outstanding_ = false;
        if (err)
            err->clear();
        return true;
    };
    Frame rep;
    if (!Decode(rx, &rep) || rep.seq != blk_up_out_seq_)
        return assume_commit();
    BlkUpReply br;
    if (ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) && br.phase == 3) {
        if (br.status != 0) {
            std::fprintf(stderr, "blk-pipe result bad st=%u id=%u tx_ack=%u tx_sent=%u\n", br.status, br.id,
                         br.tx_ack, stream_.tx_sent());
            if (blk_up_pipe_dropped_ && !blk_up_pipe_hold_.empty()) {
                stream_.PrependTx(blk_up_pipe_hold_);
                blk_up_pipe_hold_.clear();
                blk_up_pipe_dropped_ = false;
            }
            if (err)
                *err = "blk-up result bad";
            stream_.set_tx_sent(br.tx_ack);
            blk_up_outstanding_ = false;
            return false;
        }
        if (br.tx_ack != stream_.tx_sent())
            stream_.set_tx_sent(br.tx_ack);
        if (blk_up_pipe_dropped_) {
            blk_up_pipe_hold_.clear();
            blk_up_pipe_dropped_ = false;
        } else {
            const int drop = blk_up_out_len_;
            if (drop > 0 && static_cast<std::size_t>(drop) <= stream_.txq().size())
                stream_.DropTx(static_cast<std::size_t>(drop));
        }
        blk_up_outstanding_ = false;
        return true;
    }
    if (rep.cmd == kCmdError && !rep.payload.empty()) {
        std::fprintf(stderr, "blk-pipe reject seq=%u want=%u err0=%u err_len=%zu\n", rep.seq, blk_up_out_seq_,
                     static_cast<unsigned>(rep.payload[0]), rep.payload.size());
        if (err)
            *err = "blk-up rejected";
        blk_up_outstanding_ = false;
        return false;
    }
    return assume_commit();
}

bool Driver::BlkUpFinishOutstanding(std::string* err)
{
    if (!blk_up_outstanding_)
        return true;
    const bool stamp = time_blk_;
    int64_t    fin_wait_us = 0;
    if (stamp)
        time_slot_ = 2;
    if (blk_timeline_ && stamp) {
        struct timespec w0;
        clock_gettime(CLOCK_MONOTONIC, &w0);
        if (!WaitGapAfterBurst()) {
            if (err)
                *err = "PHY_INT not ready for blk result";
            return false;
        }
        struct timespec w1;
        clock_gettime(CLOCK_MONOTONIC, &w1);
        fin_wait_us = MonoUs(w0, w1);
    } else if (!WaitGapAfterBurst()) {
        if (err)
            *err = "PHY_INT not ready for blk result";
        return false;
    }
    // INT 拉高表示结果已装进 SPI1BUF。DMA 刚切回字节模式时立刻 PING，MISO 常是坏 CRC，
    // 这一拍还会把结果槽盖成 PING 回复。先留 2ms，再多试几拍（不重发，避免盖掉结果）。
    SpinUs(2000);
    uint8_t rx[kFrameSize];
    Frame   rep;
    bool    saw = false;
    for (int k = 0; k < 12 && !saw; ++k) {
        if (k != 0)
            SleepMs(5);
        if (!Xfer(kCmdPing, nullptr, 0, rx, err, false))
            return false;
        if (stamp)
            blk_ping_tries_ = k + 1;
        if (!Decode(rx, &rep) || rep.seq != blk_up_out_seq_)
            continue;
        BlkUpReply br;
        if (ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) && br.phase == 3) {
            saw = true;
            if (br.status != 0) {
                if (blk_up_pipe_dropped_ && !blk_up_pipe_hold_.empty()) {
                    stream_.PrependTx(blk_up_pipe_hold_);
                    blk_up_pipe_hold_.clear();
                    blk_up_pipe_dropped_ = false;
                }
                if (err)
                    *err = "blk-up result bad";
                stream_.set_tx_sent(br.tx_ack);
                blk_up_outstanding_ = false;
                return false;
            }
            if (br.tx_ack != stream_.tx_sent())
                stream_.set_tx_sent(br.tx_ack);
            if (blk_up_pipe_dropped_) {
                blk_up_pipe_hold_.clear();
                blk_up_pipe_dropped_ = false;
            } else {
                const int drop = blk_up_out_len_;
                if (drop > 0 && static_cast<std::size_t>(drop) <= stream_.txq().size())
                    stream_.DropTx(static_cast<std::size_t>(drop));
            }
        } else if (rep.cmd == kCmdError && !rep.payload.empty()) {
            if (err)
                *err = "blk-up rejected";
            blk_up_outstanding_ = false;
            return false;
        }
    }
    blk_up_outstanding_ = false;
    if (stamp)
        time_slot_ = 0;
    if (!saw) {
        // 孤立 BLK 在结果帧 CRC/错序时仍保留已突发的块（只记 other_fail）。
        // MQTT/HTTP 以前把「武装已成功但没时钟到 phase=3」当成整段失败。
        // 脉冲已过且突发已发出：按已提交丢掉主机队列，让发布继续等 +MQTTPUB。
        // 明确的 result bad / rejected 在上面已经返回，不会走到这里。
        std::fprintf(stderr, "blk-up result unseen seq=%u len=%d assume_commit=1\n", blk_up_out_seq_,
                     blk_up_out_len_);
        if (blk_up_pipe_dropped_) {
            blk_up_pipe_hold_.clear();
            blk_up_pipe_dropped_ = false;
        } else {
            const int drop = blk_up_out_len_;
            if (drop > 0 && static_cast<std::size_t>(drop) <= stream_.txq().size())
                stream_.DropTx(static_cast<std::size_t>(drop));
        }
        if (err)
            err->clear();
        return true;
    }
    if (blk_timeline_ && stamp)
        blk_tl_last_finish_wait_us_ = fin_wait_us;
    return true;
}

bool Driver::BlkUpFromTxQueue(int len, std::string* err)
{
    if (!started_) {
        if (err)
            *err = "not started";
        return false;
    }
    const bool pipe_prev = blk_pipe_ && blk_up_outstanding_;
    if (blk_up_outstanding_ && !blk_pipe_ && !BlkUpFinishOutstanding(err))
        return false;
    if (pipe_prev) {
        // 结果 INT 经常不拉高。原先按 gap 50ms × 重试次数空等，24 块就把传图拖到 5s。
        // 脉冲约 6.4ms 不是大头。等 12ms 仍没有就发下一块，结果对不上走 assume_commit。
        time_wait_ = true;
        struct timespec ws;
        clock_gettime(CLOCK_MONOTONIC, &ws);
        bool ready = false;
        while (ElapsedMs(ws) < 12) {
            if (ReadIntLevel() == 1) {
                ready = true;
                break;
            }
            SpinUs(150);
        }
        time_wait_ = false;
        if (!ready)
            std::fprintf(stderr, "blk-up pipe result int slow, continue\n");
        blk_skip_pace_int_ = true;
    }
    if (len < 1 || len > 2047) {
        if (err)
            *err = "blk len out of range";
        return false;
    }
    const std::string& tx = stream_.txq();
    if (tx.empty()) {
        if (err)
            *err = "tx queue empty";
        return false;
    }
    const int blen = len > static_cast<int>(tx.size()) ? static_cast<int>(tx.size()) : len;
    const bool   stamp = time_blk_;
    struct timespec bw0{};
    if (stamp)
        clock_gettime(CLOCK_MONOTONIC, &bw0);
    const uint16_t crc = Crc16(reinterpret_cast<const uint8_t*>(tx.data()), static_cast<std::size_t>(blen));
    if (!blk_armgo_) {
        if (err)
            *err = "mqtt blk needs armgo";
        return false;
    }
    uint8_t arm[8];
    ++blk_up_id_;
    BlkUpArmRequest(kBlkArmGo, blk_up_id_, stream_.tx_sent(), static_cast<uint16_t>(blen), crc, arm);
    if (stamp) {
        struct timespec prep_done;
        clock_gettime(CLOCK_MONOTONIC, &prep_done);
        t_prep_.Add(MonoUs(bw0, prep_done));
    }
    uint8_t rx[kFrameSize];
    uint16_t this_seq = 0;
    bool     armed    = false;
    time_slot_        = 1;
    if (!pipe_prev && wait_int_ && XferPaceMs(wait_int_, xfer_delay_ms_) == 0 && ReadIntLevel() == 1) {
        // CONNECT 之后上一拍回复可能还挂着，INT 粘高。先钟走，避免第一块把粘高当成没武装。
        uint8_t     junk[kFrameSize];
        std::string ign;
        (void)Xfer(kCmdPing, nullptr, 0, junk, &ign, false);
        SpinUs(200);
    }
    for (int attempt = 0; attempt < 2 && !armed; ++attempt) {
        if (attempt > 0) {
            uint8_t     junk[kFrameSize];
            std::string ign;
            (void)Xfer(kCmdPing, nullptr, 0, junk, &ign, false);
            SpinUs(200);
        }
        this_seq = seq_;
        if (!Xfer(kCmdBlkUp, arm, 8, rx, err))
            return false;
        if (pipe_prev && attempt == 0 && !BlkUpConsumeOutstandingMiso(rx, err))
            return false;
        time_wait_ = true;
        armed      = WaitDmaArmed();
        time_wait_ = false;
        if (!armed)
            std::fprintf(stderr, "blk-up dma not armed seq=%u attempt=%d\n", this_seq, attempt);
    }
    if (!armed) {
        if (err)
            *err = "blk-up dma not armed";
        return false;
    }
    std::vector<uint8_t> dummy(static_cast<std::size_t>(blen));
    if (!Burst(reinterpret_cast<const uint8_t*>(tx.data()), dummy.data(), blen, dma_hz_, err))
        return false;
    if (stamp) {
        struct timespec bw1;
        clock_gettime(CLOCK_MONOTONIC, &bw1);
        t_block_.Add(MonoUs(bw0, bw1));
    }
    time_slot_ = 0;
    stream_.set_tx_sent(static_cast<uint16_t>(stream_.tx_sent() + blen));
    if (blk_pipe_) {
        blk_up_pipe_hold_.assign(tx.data(), static_cast<std::size_t>(blen));
        stream_.DropTx(static_cast<std::size_t>(blen));
        blk_up_pipe_dropped_ = true;
    } else
        blk_up_pipe_dropped_ = false;
    blk_up_outstanding_ = true;
    blk_up_out_seq_     = this_seq;
    blk_up_out_len_     = blen;
    blk_up_out_crc_     = crc;
    return true;
}

bool Driver::PrepareBlkUpUplink(std::string* err)
{
    for (int i = 0; i < 12; ++i) {
        if (!BlkUpFinishOutstanding(err))
            break;
        YieldSpi(80);
    }
    if (!wait_int_)
        return true;
    (void)IntIsUsable();
    for (int i = 0; i < 16; ++i) {
        if (ReadIntLevel() == 0)
            return true;
        std::string drain_err;
        (void)MaybeBlkDnDrain(64, &drain_err);
        YieldSpi(8);
    }
    return true;
}

bool Driver::BlkUpDrainTxQueue(int max_chunk, std::string* err, bool interleave_rx)
{
    if (max_chunk < 1)
        max_chunk = 2044;
    if (max_chunk > 2047)
        max_chunk = 2047;
    const bool stamp = blk_timing_ || blk_timeline_;
    int        last_len = 0;
    if (stamp) {
        ResetBlkTimingStats();
        time_blk_ = true;
        spi_.set_time_ioctl(true);
        if (wait_int_)
            (void)IntIsUsable();
    }
    if (blk_timeline_) {
        blk_timeline_rows_.clear();
        blk_tl_last_end_us_ = MonoNowUs();
    }
    int blk_idx = 0;
    while (!stream_.txq().empty()) {
        const int n = static_cast<int>(stream_.txq().size());
        const int chunk = n > max_chunk ? max_chunk : n;
        last_len        = chunk;
        BlkTimelineRow row;
        const int64_t iter_start_us = MonoNowUs();
        if (blk_timeline_) {
            row.idx     = blk_idx;
            row.chunk   = chunk;
            row.txq_rem = n;
            row.gap_ms  = UsToMs(iter_start_us - blk_tl_last_end_us_);
            struct timespec st0, st1;
            clock_gettime(CLOCK_MONOTONIC, &st0);
            Status st{};
            if (ReadStatusInto(&st, err))
                row.tx_used = st.tx_used, row.tx_cap = st.tx_cap;
            clock_gettime(CLOCK_MONOTONIC, &st1);
            row.gap_status_ms = UsToMs(MonoUs(st0, st1));
            row.gap_other_ms  = row.gap_ms - row.gap_status_ms;
            if (row.gap_other_ms < 0)
                row.gap_other_ms = 0;
        }
        const TimingSnap snap0 = TimingSnapNow();
        struct timespec body0, body1;
        clock_gettime(CLOCK_MONOTONIC, &body0);
        if (!BlkUpFromTxQueue(chunk, err)) {
            if (err && (*err == "blk-up rejected" || *err == "blk-up dma not armed")) {
                std::fprintf(stderr, "blk-up rejected retry chunk=%d err=%s\n", chunk, err->c_str());
                SpinUs(5000);
                YieldSpi(250);
                (void)BlkUpFinishOutstanding(err);
                YieldSpi(150);
                if (!BlkUpFromTxQueue(chunk, err))
                    return false;
            } else {
                return false;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &body1);
        const TimingSnap snap_body = TimingSnapNow();
        struct timespec fin0, fin1;
        clock_gettime(CLOCK_MONOTONIC, &fin0);
        const bool need_ping_finish = !blk_pipe_ || stream_.txq().empty();
        if (need_ping_finish) {
            if (!BlkUpFinishOutstanding(err)) {
                if (err && *err == "blk-up rejected") {
                    std::fprintf(stderr, "blk-up finish rejected retry chunk=%d\n", chunk);
                    SpinUs(2000);
                    if (!BlkUpFinishOutstanding(err))
                        return false;
                } else {
                    return false;
                }
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &fin1);
        const TimingSnap snap_fin = TimingSnapNow();
        if (blk_timeline_) {
            row.body_ms     = UsToMs(MonoUs(body0, body1));
            row.prep_ms     = UsToMs(snap_body.prep - snap0.prep);
            row.fixed_ms    = UsToMs(snap_body.fixed - snap0.fixed);
            row.wait_int_ms = UsToMs((snap_body.wait - snap0.wait) + (snap_body.wait_to - snap0.wait_to));
            row.ctrl_ms     = UsToMs(snap_body.ctrl - snap0.ctrl);
            row.retry_ms    = UsToMs(snap_body.retry - snap0.retry);
            row.dma_ms      = UsToMs(snap_body.dma - snap0.dma);
            row.post_ms     = UsToMs(snap_body.post - snap0.post);
            row.settle_ms   = UsToMs(snap_body.settle - snap0.settle);
            const int64_t bwall =
                snap_body.block_n > snap0.block_n ? (snap_body.block_wall - snap0.block_wall) : 0;
            const int64_t accounted = (snap_body.prep - snap0.prep) + (snap_body.fixed - snap0.fixed) +
                                      (snap_body.wait - snap0.wait) + (snap_body.wait_to - snap0.wait_to) +
                                      (snap_body.ctrl - snap0.ctrl) + (snap_body.retry - snap0.retry) +
                                      (snap_body.dma - snap0.dma) + (snap_body.post - snap0.post) +
                                      (snap_body.settle - snap0.settle);
            row.body_resid_ms = UsToMs(bwall > accounted ? bwall - accounted : 0);

            row.finish_ms      = UsToMs(MonoUs(fin0, fin1));
            row.finish_wait_ms = UsToMs(blk_tl_last_finish_wait_us_);
            row.finish_tail_ms = UsToMs(snap_fin.tail - snap_body.tail);
            row.ping_tries     = blk_ping_tries_;
            row.finish_ping_ms = row.finish_ms - row.finish_wait_ms - row.finish_tail_ms;
            if (row.finish_ping_ms < 0)
                row.finish_ping_ms = 0;

            row.iter_ms = row.gap_ms + row.gap_status_ms + row.body_ms + row.finish_ms;
            blk_timeline_rows_.push_back(row);
            std::printf(
                "blk-timeline row=%d chunk=%d txq_rem=%d tx_used=%u tx_cap=%u gap_ms=%.3f gap_status_ms=%.3f "
                "gap_other_ms=%.3f body_ms=%.3f prep=%.3f fixed=%.3f wait_int=%.3f ctrl=%.3f retry=%.3f dma=%.3f "
                "post=%.3f settle=%.3f body_resid=%.3f finish_ms=%.3f fin_wait=%.3f fin_tail=%.3f fin_ping=%.3f "
                "ping_tries=%d iter_ms=%.3f\n",
                row.idx, row.chunk, row.txq_rem, row.tx_used, row.tx_cap, row.gap_ms, row.gap_status_ms,
                row.gap_other_ms, row.body_ms, row.prep_ms, row.fixed_ms, row.wait_int_ms, row.ctrl_ms, row.retry_ms,
                row.dma_ms, row.post_ms, row.settle_ms, row.body_resid_ms, row.finish_ms, row.finish_wait_ms,
                row.finish_tail_ms, row.finish_ping_ms, row.ping_tries, row.iter_ms);
            struct timespec pk0, pk1;
            clock_gettime(CLOCK_MONOTONIC, &pk0);
            (void)SampleStatusPeakNow(nullptr);
            clock_gettime(CLOCK_MONOTONIC, &pk1);
            blk_tl_last_end_us_ = MonoNowUs();
        } else if (!blk_pipe_ && !interleave_rx) {
            // interleave_rx 时下面的 MaybeBlkDnDrain 也读 STATUS、更新峰值，不再多读一次（4 帧约 25ms）。
            (void)SampleStatusPeakNow(nullptr);
        }
        if (interleave_rx && !blk_pipe_) {
            if (!MaybeBlkDnDrain(32, err))
                return false;
            if (last_rx_unsent_ > 160) {
                std::fprintf(stderr, "pub_gap_slow mid_blk rx_unsent=%u extra_ms=50\n",
                             static_cast<unsigned>(last_rx_unsent_));
                YieldSpi(50);
                if (!MaybeBlkDnDrain(32, err))
                    return false;
            }
        }
        ++blk_idx;
    }
    if (blk_pipe_ && blk_up_outstanding_ && !BlkUpFinishOutstanding(err))
        return false;
    if (interleave_rx && blk_pipe_ && !MaybeBlkDnDrain(32, err))
        return false;
    if (blk_timeline_)
        PrintBlkTimelineSummary("drain");
    if (stamp) {
        if (blk_timing_)
            PrintBlkTiming(last_len > 0 ? last_len : max_chunk);
        time_blk_ = false;
        time_slot_ = 0;
        time_wait_ = false;
        spi_.set_time_ioctl(false);
    }
    return true;
}

bool Driver::PumpTx(uint16_t rx_unsent_threshold, bool* idle, std::string* err)
{
    if (idle)
        *idle = false;
    Status st;
    if (!ReadStatusInto(&st, err))
        return false;
    if (rx_unsent_threshold > 0 && st.rx_unsent >= rx_unsent_threshold) {
        int got = 0;
        if (!BlkDnPullOnce(2047, &got, err))
            return false;
    }
    if (stream_.txq().empty() && st.tx_used == 0) {
        if (idle)
            *idle = true;
        return true;
    }
    for (int i = 0; i < 4 && !stream_.txq().empty(); ++i) {
        if (!PollOnce(0, err))
            return false;
    }
    if (stream_.txq().empty()) {
        if (!ReadStatusInto(&st, err))
            return false;
        if (st.tx_used == 0 && idle)
            *idle = true;
    }
    return true;
}

bool Driver::WaitTxUsedZero(int timeout_ms, std::string* err)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (ElapsedMs(start) <= timeout_ms) {
        Status st;
        if (!ReadStatusInto(&st, err))
            return false;
        if (st.tx_used == 0)
            return true;
        if (!PollOnce(20, err))
            return false;
    }
    if (err)
        *err = "tx_used timeout";
    return false;
}

void Driver::YieldSpi(int ms)
{
    if (ms > 1)
        SleepMs(ms);
}

bool Driver::WaitTxUsedZeroFast(int timeout_ms, std::string* err)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    // 有控制帧等着时固件每圈只往 UART 写 256B。先停 SPI，921600 下 2KB 约 22ms 就能排空。
    while (ElapsedMs(start) <= timeout_ms) {
        const int left = timeout_ms - ElapsedMs(start);
        int       nap  = 8;
        if (nap > left)
            nap = left;
        if (nap > 1)
            SleepMs(nap);
        Status st;
        if (!ReadStatusInto(&st, err))
            return false;
        if (st.tx_used == 0 && stream_.txq().empty())
            return true;
    }
    if (err)
        *err = "tx_used timeout";
    return false;
}

static bool BlkDnTraceEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_TRACE");
    return e && e[0] == '1';
}

static bool BlkDnHostDiagEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_DIAG");
    return e && e[0] == '1';
}

static bool BlkDnOffsetResyncEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_OFFSET_RESYNC");
    if (!e || !e[0])
        return true;
    return e[0] != '0';
}

static bool UnsentFallbackResyncEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_OFFSET_RESYNC_UNSENT_FALLBACK");
    return e && e[0] == '1';
}

// Accept fw_next only if it advances host_expect on the 16-bit stream (reject stale backward reads).
static bool RxExpectResyncForward(uint16_t old_expect, uint16_t fw_next)
{
    if (fw_next == old_expect)
        return true;
    if (fw_next >= old_expect)
        return true;
    const uint16_t backward = old_expect - fw_next;
    return backward > 32768u;
}

static bool ApplyForwardRxExpectResync(Driver& link, uint16_t fw_next, const char* tag)
{
    const uint16_t old = link.host_stream_rx_expect();
    if (!RxExpectResyncForward(old, fw_next)) {
        std::fprintf(stderr, "tcp_http_get_blk_dn offset_resync_reject_backward tag=%s old=%u fw_next=%u\n",
                     tag ? tag : "", static_cast<unsigned>(old), static_cast<unsigned>(fw_next));
        return false;
    }
    link.set_host_stream_rx_expect(fw_next);
    return true;
}

static void ChaseRxUnsentAfterResync(Driver& link, uint16_t unsent_at_resync)
{
    const char* off = std::getenv("TCP_HTTP_GET_RESYNC_CHASE");
    if (off && off[0] == '0')
        return;
    const int      max_pulls    = 32;
    const uint16_t floor_unsent = 2048;
    for (int i = 0; i < max_pulls; ++i) {
        Status st{};
        if (!link.SnapshotStatus(&st, nullptr))
            break;
        if (st.rx_unsent <= floor_unsent)
            break;
        if (unsent_at_resync > 0 && st.rx_unsent <= static_cast<uint16_t>(unsent_at_resync / 2))
            break;
        int         got = 0;
        std::string local;
        if (!link.BlkDnPullOnce(2047, &got, &local) || got <= 0)
            break;
    }
}

// Firmware BLK_DN OFFSET(8) embeds tx_expect + rx_base (see dn_err_off); ARM needs rx_next == host ack.
static bool ResolveFirmwareRxNextForBlkDn(Driver& link, uint16_t* out_next, std::string* err)
{
    if (!out_next)
        return false;
    const bool was_flood = link.blk_dn_flood();
    link.set_blk_dn_flood(false);
    link.YieldSpi(24);
    DnDiagArm     dd{};
    std::string   local;
    bool          ok = false;
    for (int i = 0; i < 20; ++i) {
        local.clear();
        if (link.ReadDnDiag(0, &dd, &local) && !dd.is_summary) {
            *out_next = dd.rx_next;
            ok        = true;
            break;
        }
        link.YieldSpi(8);
        SleepMs(10);
    }
    link.set_blk_dn_flood(was_flood);
    if (!ok && err && err->empty() && !local.empty())
        *err = local;
    return ok;
}

bool Driver::TryResyncRxExpectFromDnDiag(const char* tag, std::string* err)
{
    uint16_t    fw_next = 0;
    std::string local;
    Status      st{};
    (void)SnapshotStatus(&st, nullptr);
    const uint16_t old = stream_.rx_expect();
    if (ResolveFirmwareRxNextForBlkDn(*this, &fw_next, &local) &&
        ApplyForwardRxExpectResync(*this, fw_next, tag)) {
        std::fprintf(stderr,
                     "tcp_http_get_blk_dn proactive_resync tag=%s old=%u new=%u rx_unsent=%u rx_used=%u\n",
                     tag ? tag : "", static_cast<unsigned>(old), static_cast<unsigned>(fw_next), st.rx_unsent,
                     st.rx_used);
        ChaseRxUnsentAfterResync(*this, st.rx_unsent);
        return true;
    }
    if (UnsentFallbackResyncEnabled() && st.rx_unsent > 0) {
        const uint16_t guess = static_cast<uint16_t>(old + st.rx_unsent);
        if (ApplyForwardRxExpectResync(*this, guess, tag)) {
            std::fprintf(stderr,
                         "tcp_http_get_blk_dn proactive_resync_fallback tag=%s old=%u new=%u rx_unsent=%u dn_diag=%s\n",
                         tag ? tag : "", static_cast<unsigned>(old), static_cast<unsigned>(guess), st.rx_unsent,
                         local.empty() ? "missing" : local.c_str());
            ChaseRxUnsentAfterResync(*this, st.rx_unsent);
            return true;
        }
    }
    std::fprintf(stderr, "tcp_http_get_blk_dn dn_diag_fail tag=%s detail=%s\n", tag ? tag : "",
                 local.empty() ? "read_dn_diag" : local.c_str());
    if (err && err->empty())
        *err = local;
    return false;
}

static uint32_t BodyStreamBase()
{
    const char* e = std::getenv("TCP_HTTP_GET_BODY_STREAM_BASE");
    if (!e || !e[0])
        return UINT32_MAX;
    return static_cast<uint32_t>(std::strtoul(e, nullptr, 0));
}

static uint8_t PatternByteAt(uint32_t body_off)
{
    const uint32_t w  = body_off / 4;
    const unsigned sh = (body_off % 4) * 8;
    return static_cast<uint8_t>((w >> sh) & 0xff);
}

// 严格 CRC 失败时，魔数和 0x92 结构仍像 ARM 应答，且 id 或偏移对得上，就采纳。
static bool PeekDnArmSoft(const uint8_t raw[kFrameSize], uint8_t expect_id, uint16_t expect_off, Frame* out)
{
    if (!out)
        return false;
    if (raw[0] != 0xA5 || raw[1] != 0x5A || raw[2] != kVersion)
        return false;
    // 命令字节的 bit7 有时在线上丢掉：0x92 变成 0x12，CRC 随之失败，但从机已经武装。
    const bool reply  = raw[3] == static_cast<uint8_t>(kCmdBlkDn | kCmdReply);
    const bool dropped = raw[3] == kCmdBlkDn;
    if (!reply && !dropped)
        return false;
    const int len = Be16(raw + 6);
    if (len != 11)
        return false;
    const uint8_t* p = raw + 8;
    if (p[0] != 1 || (p[1] != 0 && p[1] != 1))
        return false;
    const int      blen = Be16(p + 5);
    const uint16_t off  = Be16(p + 3);
    if (p[1] == 0 && (blen < 1 || blen > 2047))
        return false;
    if (p[1] == 1 && blen != 0)
        return false;
    if (dropped && off != expect_off)
        return false;
    if (!dropped && p[2] != expect_id && off != expect_off)
        return false;
    out->cmd = static_cast<uint8_t>(kCmdBlkDn | kCmdReply);
    out->seq = Be16(raw + 4);
    out->payload.assign(p, p + len);
    return true;
}

bool Driver::BlkDnPullOnce(int max_len, int* out_len, std::string* err)
{
    if (out_len)
        *out_len = 0;
    if (!started_) {
        if (err)
            *err = "not started";
        return false;
    }
    if (max_len < 1)
        max_len = 2047;
    int host_max = blk_dn_max_;
    if (const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_MAX")) {
        if (e[0])
            host_max = std::atoi(e);
    }
    if (host_max < 1)
        host_max = 2047;
    if (host_max > 4096)
        host_max = 4096;
    if (max_len > host_max)
        max_len = host_max;
    const int trace = BlkDnTraceEnabled();
    int       offset_resyncs  = 0;
    // 上次解出来的 status=0。之后若只看到 BUSY，用这份长度再 GO 并马上突发。
    // GO 之后空等超过 20ms 且 DMA 已标记开始，从机会 spi_recover，MISO 停在 0。
    static bool     held     = false;
    static uint8_t  held_pay[11];
    static bool     maybe     = false;
    static uint8_t  maybe_id  = 0;
    static uint16_t diag_off  = 0xFFFF;
    int             busy_retries = 0;
    int             soft_retries = 0;
    for (int attempt = 0; attempt < 12; ++attempt) {
        const uint16_t expect_off = stream_.rx_expect();
        uint8_t        req[6];
        req[0] = 1;
        req[1] = static_cast<uint8_t>(++blk_up_id_);
        PutBe16(req + 2, expect_off);
        PutBe16(req + 4, static_cast<uint16_t>(max_len));
        uint8_t rx[kFrameSize];
        const char* peek_env = std::getenv("TCP_HTTP_GET_GO_PEEK");
        const bool  env_peek = peek_env && peek_env[0] == '1';
        // 透传 flood 也先看 ARM 再 GO。GO 没踢 DMA 时 INT 会一直为高，不能按脉冲去突发。
        const bool peek_go = env_peek || (blk_dn_flood_ && wait_int_);
        // 独占透传不重放水位 PING。缓存路径仍重放，避免改到已验收的 MIPRD 时序。
        if (!Xfer(kCmdBlkDn, req, 6, rx, err, !(blk_dn_flood_ && wait_int_ && !env_peek)))
            return false;
        uint8_t go[2] = {2, req[1]};
        Frame   rep;
        bool    arm_ok = false;
        // 先用 PING 把 ARM 应答读回来，确认 status=0 再发 GO。
        // 应答坏掉时不发 GO，DMA 不会起来，后面的 STATUS 也不会把 MISO 打成 0。
        if (peek_go) {
            uint8_t peek[kFrameSize];
            if (!Xfer(kCmdPing, nullptr, 0, peek, err, false))
                return false;
            bool       dec  = Decode(peek, &rep);
            // 独占透传不吃软解析。坏帧会被看成 blen=1888 的 ARM，突发读到全 0 后 MISO 粘死。
            const bool soft = !dec && env_peek && PeekDnArmSoft(peek, req[1], expect_off, &rep);
            if (soft) {
                dec = true;
                std::fprintf(stderr, "blk-dn peek soft id=%u blen=%u off=%u\n", rep.payload[2],
                             static_cast<unsigned>(Be16(&rep.payload[5])),
                             static_cast<unsigned>(Be16(&rep.payload[3])));
            }
            const bool is_dn = dec && rep.cmd == static_cast<uint8_t>(kCmdBlkDn | kCmdReply) &&
                               rep.payload.size() >= 11 && rep.payload[0] == 1;
            if (is_dn && rep.payload[1] == 1) {
                held = false;
                if (out_len)
                    *out_len = 0;
                return true;
            }
            if (is_dn && rep.payload[1] == 0 && Be16(&rep.payload[3]) == expect_off) {
                std::memcpy(held_pay, rep.payload.data(), 11);
                held = true;
                if (rep.payload[2] != req[1]) {
                    std::fprintf(stderr, "blk-dn peek id hold arm=%u req=%u blen=%u\n", rep.payload[2], req[1],
                                 static_cast<unsigned>(Be16(&rep.payload[5])));
                    if (err)
                        *err = "blk-dn peek";
                    SleepMs(4);
                    continue;
                }
                go[1] = req[1];
                abort_on_int_miss_ = wait_int_ && !blk_dn_flood_;
                const bool go_ok = Xfer(kCmdBlkDn, go, 2, rx, err, false);
                abort_on_int_miss_ = false;
                if (!go_ok) {
                    if (wait_int_ && !blk_dn_flood_ && !last_int_hit_)
                        ++dn_stats_.blk_dn_int_to;
                    return false;
                }
                arm_ok = true;
            } else {
                const unsigned errb = (dec && !rep.payload.empty()) ? rep.payload[0] : 0;
                const bool     busy = dec && rep.cmd == kCmdError && errb == kErrBusy;
                if (!busy) {
                    maybe    = true;
                    maybe_id = req[1];
                } else if (!held && maybe && diag_off != expect_off) {
                    // 应答坏到认不出时，用上一拍的 id 和 DN_DIAG 的块长把还武装着的那块拉完。
                    diag_off = expect_off;
                    DnDiagArm   dd;
                    std::string derr;
                    if (ReadDnDiag(0, &dd, &derr) && dd.blen >= 1 && dd.blen <= 2047 &&
                        (dd.rx_next == expect_off || dd.rx_ack == expect_off)) {
                        held_pay[0] = 1;
                        held_pay[1] = 0;
                        held_pay[2] = maybe_id;
                        PutBe16(held_pay + 3, expect_off);
                        PutBe16(held_pay + 5, dd.blen);
                        PutBe16(held_pay + 7, dd.arm_crc);
                        PutBe16(held_pay + 9, 0);
                        held = true;
                        std::fprintf(stderr, "blk-dn peek busy diag id=%u blen=%u off=%u crc=%04x\n", maybe_id, dd.blen,
                                     static_cast<unsigned>(expect_off), dd.arm_crc);
                    } else {
                        std::fprintf(stderr, "blk-dn peek busy diag miss off=%u blen=%u rx_next=%u ack=%u %s\n",
                                     static_cast<unsigned>(expect_off), dd.blen, dd.rx_next, dd.rx_ack,
                                     derr.empty() ? "nomatch" : derr.c_str());
                    }
                }
                if (busy && held && Be16(held_pay + 3) == expect_off) {
                    rep.cmd = static_cast<uint8_t>(kCmdBlkDn | kCmdReply);
                    rep.payload.assign(held_pay, held_pay + 11);
                    go[1] = held_pay[2];
                    std::fprintf(stderr, "blk-dn peek busy go id=%u blen=%u off=%u\n", go[1],
                                 static_cast<unsigned>(Be16(held_pay + 5)), static_cast<unsigned>(expect_off));
                    abort_on_int_miss_ = wait_int_ && !blk_dn_flood_;
                    const bool go_ok = Xfer(kCmdBlkDn, go, 2, rx, err, false);
                    abort_on_int_miss_ = false;
                    if (!go_ok) {
                        if (wait_int_ && !blk_dn_flood_ && !last_int_hit_)
                            ++dn_stats_.blk_dn_int_to;
                        return false;
                    }
                    arm_ok = true;
                } else {
                    std::fprintf(stderr, "blk-dn peek miss cmd=%02X err=%u miso=", rep.cmd, errb);
                    for (int i = 0; i < 16; ++i)
                        std::fprintf(stderr, "%02X", peek[i]);
                    std::fprintf(stderr, "\n");
                    if (peek[0] == 0 && peek[1] == 0 && peek[2] == 0 && peek[3] == 0) {
                        if (err)
                            *err = "blk-dn go no-arm";
                        return false;
                    }
                    if (err)
                        *err = "blk-dn peek";
                    SleepMs(4);
                    continue;
                }
            }
        } else {
            abort_on_int_miss_ = wait_int_ && !blk_dn_flood_;
            // 重发会在 GO 已经踢过 DMA 之后再钟一帧。只发一次。
            const bool go_ok = Xfer(kCmdBlkDn, go, 2, rx, err, false);
            abort_on_int_miss_ = false;
            if (!go_ok) {
                if (wait_int_ && !blk_dn_flood_ && !last_int_hit_)
                    ++dn_stats_.blk_dn_int_to;
                return false;
            }
            arm_ok = Decode(rx, &rep) && rep.cmd == static_cast<uint8_t>(kCmdBlkDn | kCmdReply) &&
                     rep.payload.size() >= 11 && rep.payload[0] == 1 && rep.payload[1] == 0;
        }
        if (!arm_ok) {
            const bool zeros = rx[0] == 0 && rx[1] == 0 && rx[2] == 0 && rx[3] == 0;
            const bool decoded_dn = rep.cmd == static_cast<uint8_t>(kCmdBlkDn | kCmdReply);
            // 解出来的 0x92（EMPTY/相位不对）和错误帧继续往下走。
            // 解不开的头才在这里返回，避免把空回复当成失败后空转。
            if (zeros || (rep.cmd != kCmdError && !decoded_dn)) {
                // 头还在、CRC 没过：再 ARM 一次。全 0 说明线已经粘死，不能继续打。
                if (!zeros && rx[0] == 0xA5 && rx[1] == 0x5A && soft_retries < 1 && attempt + 1 < 12) {
                    ++soft_retries;
                    ++dn_stats_.blk_dn_retry;
                    std::fprintf(stderr, "blk-dn go no-arm retry cmd=%02X miso=%02X%02X%02X%02X\n", rep.cmd, rx[0],
                                 rx[1], rx[2], rx[3]);
                    SleepMs(4);
                    continue;
                }
                ++dn_stats_.blk_dn_phase;
                hold_.on      = false;
                hold_retries_ = 0;
                hold_.payload.clear();
                if (zeros)
                    SleepMs(560);
                std::fprintf(stderr, "blk-dn go no-arm cmd=%02X zero=%d miso=%02X%02X%02X%02X\n", rep.cmd,
                             zeros ? 1 : 0, rx[0], rx[1], rx[2], rx[3]);
                if (err)
                    *err = "blk-dn go no-arm";
                return false;
            }
            hold_.on      = false;
            hold_retries_ = 0;
            hold_.payload.clear();
        }
        if (rep.cmd == kCmdError && !rep.payload.empty() && rep.payload[0] == kErrOffset) {
            const uint16_t err_tx = rep.payload.size() >= 3 ? Be16(&rep.payload[1]) : 0;
            const uint16_t err_rb = rep.payload.size() >= 5 ? Be16(&rep.payload[3]) : 0;
            if (BlkDnOffsetResyncEnabled() && offset_resyncs < 3) {
                uint16_t fw_next = 0;
                Status st{};
                (void)SnapshotStatus(&st, nullptr);
                std::string diag_err;
                const uint16_t expect_before = stream_.rx_expect();
                if (ResolveFirmwareRxNextForBlkDn(*this, &fw_next, &diag_err) &&
                    ApplyForwardRxExpectResync(*this, fw_next, "offset")) {
                    ++offset_resyncs;
                    std::fprintf(stderr,
                                 "tcp_http_get_blk_dn offset_resync n=%d old=%u new=%u err_tx_expect=%u err_rx_base=%u "
                                 "status_rx_unsent=%u\n",
                                 offset_resyncs, static_cast<unsigned>(expect_before), static_cast<unsigned>(fw_next),
                                 static_cast<unsigned>(err_tx), static_cast<unsigned>(err_rb), st.rx_unsent);
                    ChaseRxUnsentAfterResync(*this, st.rx_unsent);
                    SleepMs(2);
                    continue;
                }
                if (UnsentFallbackResyncEnabled() && st.rx_unsent > 0 && offset_resyncs < 3) {
                    const uint16_t old   = stream_.rx_expect();
                    const uint16_t guess = static_cast<uint16_t>(old + st.rx_unsent);
                    if (ApplyForwardRxExpectResync(*this, guess, "offset_fallback")) {
                        ++offset_resyncs;
                        std::fprintf(stderr,
                                     "tcp_http_get_blk_dn offset_resync_fallback n=%d old=%u new=%u err_rx_base=%u "
                                     "rx_unsent=%u dn_diag=%s\n",
                                     offset_resyncs, static_cast<unsigned>(old), static_cast<unsigned>(guess),
                                     static_cast<unsigned>(err_rb), st.rx_unsent,
                                     diag_err.empty() ? "missing" : diag_err.c_str());
                        ChaseRxUnsentAfterResync(*this, st.rx_unsent);
                        SleepMs(2);
                        continue;
                    }
                }
                if (offset_resyncs == 0 && attempt == 0) {
                    std::fprintf(stderr,
                                 "tcp_http_get_blk_dn offset_resync_dn_diag_fail err_tx_expect=%u err_rx_base=%u "
                                 "host_rx_expect=%u status_rx_unsent=%u detail=%s\n",
                                 static_cast<unsigned>(err_tx), static_cast<unsigned>(err_rb),
                                 static_cast<unsigned>(expect_before), st.rx_unsent,
                                 diag_err.empty() ? "read_dn_diag" : diag_err.c_str());
                }
            }
            ++dn_stats_.blk_dn_phase;
            if (err)
                *err = "blk-dn offset";
            return false;
        }
        if (rep.cmd != static_cast<uint8_t>(kCmdBlkDn | kCmdReply) || rep.payload.size() < 9) {
            const unsigned errb = rep.payload.empty() ? 0u : rep.payload[0];
            std::fprintf(stderr, "blk-dn req bad cmd=%02X err=%u n=%u miso=%02X%02X%02X%02X\n", rep.cmd, errb,
                         static_cast<unsigned>(rep.payload.size()), rx[0], rx[1], rx[2], rx[3]);
            // 非 peek：GO 的 MISO 才是 ARM 应答。BUSY 或「GO 时还没武装」下一拍再 ARM。
            // 直接失败会把 MQTT 上行在第一块就掐死。透传 peek 确认 status=0 后才 GO，不会进这里。
            if (rep.cmd == kCmdError && errb == kErrBusy && busy_retries < 2 && attempt + 1 < 12) {
                // 已有一块武装着。连打 ARM 只会一直 BUSY。停两拍等它自己松开。
                ++busy_retries;
                ++dn_stats_.blk_dn_retry;
                SleepMs(40);
                continue;
            }
            if (rep.cmd == kCmdError && (errb == kErrBlk || errb == kErrBadFrame) && soft_retries < 2 &&
                attempt + 1 < 12) {
                ++soft_retries;
                ++dn_stats_.blk_dn_retry;
                SleepMs(4);
                continue;
            }
            ++dn_stats_.blk_dn_phase;
            if (err)
                *err = "blk-dn req bad";
            return false;
        }
        if (rep.payload.size() < 11 || rep.payload[0] != 1) {
            ++dn_stats_.blk_dn_phase;
            if (err)
                *err = "blk-dn phase";
            return false;
        }
        if (rep.cmd == kCmdError && !rep.payload.empty() && rep.payload[0] == 3) {
            ++dn_stats_.blk_dn_retry;
            if (trace)
                std::fprintf(stderr, "tcp_http_get_blk_dn busy retry=%d expect_off=%u\n", attempt + 1,
                             static_cast<unsigned>(expect_off));
            SleepMs(2);
            continue;
        }
        if (rep.payload[1] == 1) {
            held = false;
            return true;
        }
        if (rep.payload[1] != 0) {
            ++dn_stats_.blk_dn_arm;
            if (err)
                *err = "blk-dn arm status";
            return false;
        }
        const uint16_t stream_off = Be16(&rep.payload[3]);
        const int      blen       = Be16(&rep.payload[5]);
        const uint16_t crc        = Be16(&rep.payload[7]);
        const uint16_t remain     = Be16(&rep.payload[9]);
        if (stream_off != expect_off) {
            ++dn_stats_.blk_dn_off;
            ++dn_stats_.blk_dn_retry;
            if (trace)
                std::fprintf(stderr,
                             "tcp_http_get_blk_dn off_mismatch retry=%d expect=%u arm_stream=%u blen=%d remain=%u\n",
                             attempt + 1, static_cast<unsigned>(expect_off), static_cast<unsigned>(stream_off), blen,
                             static_cast<unsigned>(remain));
            hold_.on      = false;
            hold_retries_ = 0;
            hold_.payload.clear();
            SleepMs(560);
            std::fprintf(stderr, "blk-dn go abort off expect=%u stream=%u\n", static_cast<unsigned>(expect_off),
                         static_cast<unsigned>(stream_off));
            continue;
        }
        if (trace)
            std::fprintf(stderr,
                         "tcp_http_get_blk_dn arm ok expect=%u stream=%u blen=%d remain=%u ack_sent=%u\n",
                         static_cast<unsigned>(expect_off), static_cast<unsigned>(stream_off), blen,
                         static_cast<unsigned>(remain), static_cast<unsigned>(expect_off));
        if (blen < 1 || blen > max_len || blen > 4096) {
            hold_.on      = false;
            hold_retries_ = 0;
            hold_.payload.clear();
            SleepMs(560);
            if (err)
                *err = "blk-dn blen bad";
            return false;
        }
        const int clocks = blen + (dn_pad_ ? 1 : 0);
        int       arm_ms = 8;
        if (const char* e = std::getenv("TCP_HTTP_GET_BLK_ARM_MS")) {
            if (e[0])
                arm_ms = std::atoi(e);
        }
        if (arm_ms < 0)
            arm_ms = 0;
        if (arm_ms > 50)
            arm_ms = 50;
        // 透传 flood 与 peek 等 INT 落下再突发。MQTT 混跑不走这道门：INT 会被上行结果
        // 拉高，误判成脉冲结束后会突发读到 BAD_FRAME。不设 flood 时仍睡 arm_ms。
        const bool int_gate = peek_go || (blk_dn_flood_ && wait_int_);
        if (int_gate) {
            // 脉冲多在 GO 的 ioctl 返回后还要再拉高几毫秒。这段时间里突发读到的是 BAD_FRAME。
            // INT 已经是低：脉冲结束，DMA 在等时钟。一直为高：没有武装，不能突发。
            EnsureIntWait();
            if (ReadIntLevel() == 1) {
                struct timespec pulse0;
                clock_gettime(CLOCK_MONOTONIC, &pulse0);
                bool fell = false;
                while (ElapsedMs(pulse0) < 45) {
                    if (ReadIntLevel() == 0) {
                        fell = true;
                        break;
                    }
                    SpinUs(100);
                }
                if (!fell) {
                    hold_.on      = false;
                    hold_retries_ = 0;
                    hold_.payload.clear();
                    std::fprintf(stderr, "blk-dn go no-pulse id=%u blen=%d\n", go[1], blen);
                    if (!env_peek) {
                        // 这一块还武装着。再发新 ARM 会 BUSY。对同一个 id 再 GO。
                        for (int g = 0; g < 2 && !fell; ++g) {
                            SleepMs(4);
                            uint8_t     rx2[kFrameSize];
                            std::string ign;
                            if (!Xfer(kCmdBlkDn, go, 2, rx2, &ign, false))
                                break;
                            EnsureIntWait();
                            struct timespec pulse1;
                            clock_gettime(CLOCK_MONOTONIC, &pulse1);
                            while (ElapsedMs(pulse1) < 45) {
                                if (ReadIntLevel() == 0) {
                                    fell = true;
                                    break;
                                }
                                SpinUs(100);
                            }
                        }
                    }
                    if (!fell) {
                        if (err)
                            *err = env_peek ? "blk-dn peek" : "blk-dn pulse";
                        return false;
                    }
                }
            }
            SleepMs(2);
        } else if (arm_ms > 0) {
            SleepMs(arm_ms);
        }
        std::vector<uint8_t> tx(static_cast<std::size_t>(clocks), 0xFF);
        std::vector<uint8_t> got(static_cast<std::size_t>(clocks));
        if (!Burst(tx.data(), got.data(), clocks, dma_hz_, err))
            return false;
        // GO 已发出。先让 CS 抬高，从机退出 DMA，再发下一拍控制帧。
        // 紧接着发会把环里的 UART 字节当成 SPI 帧，随后 MISO 停在全 0。
        hold_.on       = false;
        hold_retries_  = 0;
        hold_.payload.clear();
        SpinUs(2000);
        if (int_gate && ReadIntLevel() != 1) {
            // 结果帧装好才会把 PHY_INT 拉高。在这之前发 STATUS 会撞上还没退出的 DMA。
            struct timespec done0;
            clock_gettime(CLOCK_MONOTONIC, &done0);
            while (ElapsedMs(done0) < 12 && ReadIntLevel() != 1)
                SpinUs(200);
        }
        const uint8_t* body = got.data();
        if (dn_pad_) {
            if (got.empty() || got[0] != 0xA5) {
                if (err)
                    *err = "blk-dn pad";
                return false;
            }
            body = got.data() + 1;
        }
        const uint16_t got_crc = Crc16(body, static_cast<std::size_t>(blen));
        if (BlkDnHostDiagEnabled()) {
            std::fprintf(stderr,
                         "tcp_http_get_blk_dn_crc_cmp stream=%u blen=%d host_crc=%04x arm_crc=%04x match=%d\n",
                         static_cast<unsigned>(stream_off), blen, got_crc, crc, got_crc == crc ? 1 : 0);
            const char* pat = std::getenv("TCP_HTTP_GET_BLK_DN_DIAG_PATTERN");
            if (pat && pat[0] == '1') {
                const uint32_t body_base = BodyStreamBase();
                if (body_base != UINT32_MAX) {
                    for (int bi = 0; bi < blen; ++bi) {
                        const uint32_t so = static_cast<uint32_t>(stream_off) + static_cast<uint32_t>(bi);
                        if (so < body_base)
                            continue;
                        const uint32_t bo  = so - body_base;
                        const uint8_t  exp = PatternByteAt(bo);
                        if (body[bi] == exp)
                            continue;
                        std::fprintf(stderr,
                                     "tcp_http_get_blk_dn_pattern_first_bad stream=%u body_off=%u got=%02x exp=%02x "
                                     "pull_i=%d\n",
                                     static_cast<unsigned>(stream_off), bo, body[bi], exp, bi);
                        break;
                    }
                }
            }
            DnDiagArm dd;
            std::string derr;
            if (ReadDnDiag(0, &dd, &derr))
                PrintDnDiagLine(dd);
            else
                std::fprintf(stderr, "tcp_http_get_blk_dn_diag_read fail: %s\n", derr.c_str());
        }
        if (got_crc != crc) {
            ++dn_stats_.blk_dn_crc;
            if (int_gate && ReadIntLevel() != 1) {
                struct timespec done1;
                clock_gettime(CLOCK_MONOTONIC, &done1);
                while (ElapsedMs(done1) < 20 && ReadIntLevel() != 1)
                    SpinUs(200);
            }
            bool all0 = blen > 0;
            for (int zi = 0; all0 && zi < blen; ++zi) {
                if (body[zi] != 0)
                    all0 = false;
            }
            static int crc_dumps = 0;
            if (crc_dumps < 6) {
                ++crc_dumps;
                const int nhex = blen < 16 ? blen : 16;
                std::fprintf(stderr, "blk-dn crc-dump n=%d id=%u blen=%d rx_off=%u remain=%u arm=%04x calc=%04x head=",
                             crc_dumps, static_cast<unsigned>(rep.payload[2]), blen, stream_off, remain, crc, got_crc);
                for (int i = 0; i < nhex; ++i)
                    std::fprintf(stderr, "%02x", body[i]);
                std::fprintf(stderr, "\n");
            }
            if (err)
                *err = all0 ? "blk-dn crc-zero" : "blk-dn crc";
            return false;
        }
        if (trace && blen >= 4)
            std::fprintf(stderr, "tcp_http_get_blk_dn body stream=%u word@0=%08x\n", static_cast<unsigned>(stream_off),
                         static_cast<unsigned>(body[0]) << 24 | static_cast<unsigned>(body[1]) << 16 |
                             static_cast<unsigned>(body[2]) << 8 | static_cast<unsigned>(body[3]));
        if (trace) {
            Status st{};
            if (SnapshotStatus(&st, nullptr))
                std::fprintf(stderr,
                             "tcp_http_get_blk_dn_status stream=%u blen=%d rx_unsent=%u rx_used=%u rx_cap=%u "
                             "rx_drop=%u uart_err=%u\n",
                             static_cast<unsigned>(stream_off), blen, st.rx_unsent, st.rx_used, st.rx_cap, st.rx_drop,
                             st.uart_err);
        }
        stream_.AppendRx(body, blen);
        stream_.set_rx_expect(static_cast<uint16_t>(stream_.rx_expect() + blen));
        if (!UartTapeNoteBlkDn(stream_off, body, blen))
            return false;
        if (wait_int_ && !blk_dn_flood_ && !WaitBlkResultLevel()) {
            if (err)
                *err = "blk-dn result int";
            return false;
        }
        ++dn_stats_.blk_dn_pulls;
        dn_stats_.blk_dn_bytes += static_cast<uint64_t>(blen);
        last_blk_dn_stream_off_ = stream_off;
        last_blk_dn_len_        = blen;
        held = false;
        if (out_len)
            *out_len = blen;
        return true;
    }
    if (err)
        *err = "blk-dn retry limit";
    return false;
}

bool Driver::MaybeBlkDnDrain(uint16_t threshold, std::string* err)
{
    /* 一拍只拉一块时，Poll(20) 的空等会让 921600 把 8KB 环灌满。能拉就连续拉到阈值下。 */
    for (int n = 0; n < 8; ++n) {
        Status st;
        if (!ReadStatusInto(&st, err))
            return false;
        status_peak_.Update(st);
        if (st.rx_unsent < threshold)
            return true;
        int got = 0;
        if (!BlkDnPullOnce(blk_dn_max_, &got, err))
            return false;
        if (got <= 0)
            return true;
    }
    return true;
}

namespace {

void PrintBlkDelta(const char* dir, int len, int gap, int rounds, int pass, int crc_fail, int other_fail,
                   int first_bad, int empty, const Status& before, const Status& after, bool have,
                   const RetryStats& retry, int int_low_timeout)
{
    const int d_ok   = have ? static_cast<int>(static_cast<uint16_t>(after.blk_ok - before.blk_ok)) : -1;
    const int d_fail = have ? static_cast<int>(static_cast<uint16_t>(after.blk_fail - before.blk_fail)) : -1;
    const int d_crc  = have ? static_cast<int>(static_cast<uint16_t>(after.err_crc - before.err_crc)) : -1;
    const int d_fmt  = have ? static_cast<int>(static_cast<uint16_t>(after.err_fmt - before.err_fmt)) : -1;
    std::printf("blk-summary dir=%s len=%d gap=%d rounds=%d pass=%d crc_fail=%d other_fail=%d first_bad=%d empty=%d "
                "d_ok=%d d_fail=%d d_crc=%d d_fmt=%d retries=%d bad_short=%d bad_crc=%d bad_fmt=%d bad_drop=%d "
                "miso_crc=%d miso_magic=%d miso_ver=%d miso_len=%d int_low_timeout=%d\n",
                dir, len, gap, rounds, pass, crc_fail, other_fail, first_bad, empty, d_ok, d_fail, d_crc, d_fmt,
                retry.retries, retry.bad_short, retry.bad_crc, retry.bad_fmt, retry.bad_drop, retry.miso_crc,
                retry.miso_magic, retry.miso_ver, retry.miso_len, int_low_timeout);
}

}  // namespace

int Driver::BlkUp(int len, int rounds)
{
    std::string err;
    if (!Start(&err)) {
        std::fprintf(stderr, "reset failed: %s\n", err.c_str());
        return 1;
    }
    Status before{};
    Status after{};
    const bool have_before = ReadStatusInto(&before, &err);
    int        ok          = 0;
    int        crc_fail    = 0;
    int        other_fail  = 0;
    const RetryStats stat0 = stats_;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    // ARMGO 快路径（协议 §6.2.1）：一帧完成武装。dma_kick 打 PHY_INT 高脉冲，
    // 回落后才突发；40 ms 内没看到脉冲就 PING 再试一次。上一块结果随这一拍
    // ARMGO 的 MISO 读回。任何一次出错退回 ARM/GO 两拍重新对齐，下一块成功后再回 ARMGO。
    bool     armgo       = blk_armgo_;
    bool     outstanding = false;  // 上一块 ARMGO 已突发，结果还没读回
    uint16_t out_seq     = 0;
    int      out_n       = 0;
    uint16_t out_crc     = 0;
    int      fallback    = 0;
    if (blk_timing_) {
        time_blk_ = true;
        spi_.set_time_ioctl(true);
        if (wait_int_)
            (void)IntIsUsable();
    }
    const auto fail = [&]() -> int {
        time_blk_  = false;
        time_slot_ = 0;
        time_wait_ = false;
        spi_.set_time_ioctl(false);
        if (blk_timing_)
            PrintBlkTiming(len);
        if (int_low_timeout_ > 0)
            std::fprintf(stderr, "PHY_INT int_low_timeout=%d\n", int_low_timeout_);
        return 1;
    };
    for (int n = 0; n < rounds; ++n) {
        struct timespec bw0{};
        const bool stamp = time_blk_ && armgo;
        const int64_t prep0  = t_prep_.sum_us;
        const int64_t fixed0 = t_fixed_.sum_us;
        const int64_t gap0   = t_gap_.sum_us;
        const int64_t wait0  = t_wait_.sum_us + t_wait_to_.sum_us;
        const int64_t ctrl0  = t_ctrl_.sum_us;
        const int64_t retry0 = t_retry_.sum_us;
        const int64_t dma0   = t_dma_.sum_us;
        const int64_t post0  = t_post_.sum_us;
        const int64_t settle0 = t_settle_.sum_us;
        if (stamp)
            clock_gettime(CLOCK_MONOTONIC, &bw0);
        std::vector<uint8_t> block(static_cast<std::size_t>(len));
        for (int i = 0; i < len; ++i)
            block[static_cast<std::size_t>(i)] = static_cast<uint8_t>(i + n);
        const uint16_t crc = Crc16(block.data(), static_cast<std::size_t>(len));
        if (armgo) {
            uint8_t arm[8];
            BlkUpArmRequest(kBlkArmGo, static_cast<uint8_t>(n + 1), stream_.tx_sent(),
                            static_cast<uint16_t>(len), crc, arm);
            if (stamp) {
                struct timespec prep_done;
                clock_gettime(CLOCK_MONOTONIC, &prep_done);
                t_prep_.Add(MonoUs(bw0, prep_done));
            }
            uint8_t  rx[kFrameSize];
            uint16_t this_seq = 0;
            // 上一块的结果要等 finish_dma 装帧后 PHY_INT 才拉高。不等就发下一拍，
            // MISO 还是预装的 BAD_FRAME，会被误判成 drop 重发。
            if (outstanding) {
                time_wait_ = true;
                bool ready = false;
                const int tries = max_retries_ < 1 ? 1 : max_retries_;
                for (int t = 0; t < tries && !ready; ++t)
                    ready = WaitGapAfterBurst();
                time_wait_ = false;
                if (!ready) {
                    std::fprintf(stderr, "PHY_INT result not ready n=%d int_low_timeout=%d\n", out_n,
                                 int_low_timeout_);
                    return fail();
                }
            }
            time_slot_ = 1;
            bool skip_burst = false;
            bool armed_dma  = false;
            // 和 MQTT/HTTP 的 BlkUpFromTxQueue 同一条路：等脉冲，超时 PING 清状态再 ARMGO。
            for (int attempt = 0; attempt < 2 && !armed_dma && !skip_burst; ++attempt) {
                if (attempt > 0) {
                    uint8_t     junk[kFrameSize];
                    std::string ign;
                    (void)Xfer(kCmdPing, nullptr, 0, junk, &ign);
                    SpinUs(200);
                }
                this_seq = seq_;
                if (!Xfer(kCmdBlkUp, arm, 8, rx, &err))
                    return fail();
                struct timespec rx_back{};
                if (stamp && attempt == 0)
                    clock_gettime(CLOCK_MONOTONIC, &rx_back);
                if (attempt == 0 && outstanding) {
                    outstanding = false;
                    Frame rep;
                    bool  resolved = false;
                    if (Decode(rx, &rep) && rep.seq == out_seq) {
                        BlkUpReply br;
                        if (ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) &&
                            br.phase == 3) {
                            resolved = true;
                            if (br.status == 0) {
                                if (br.tx_ack != stream_.tx_sent()) {
                                    std::printf("blk-up ack drift n=%d tx_ack=%u want=%u\n", out_n, br.tx_ack,
                                                stream_.tx_sent());
                                    stream_.set_tx_sent(br.tx_ack);
                                }
                                if (!blk_timing_)
                                    std::printf("blk-up ok n=%d len=%d crc=0x%04X\n", out_n, len, out_crc);
                                ++ok;
                            } else {
                                std::printf("blk-up result fail n=%d phase=%u st=%u crc=0x%04X\n", out_n, br.phase,
                                            br.status, out_crc);
                                if (br.status == 2)
                                    ++crc_fail;
                                else
                                    ++other_fail;
                                // 块没提交，tx_expect 没动；刚发的这帧 ARMGO 按乐观偏移必然被
                                // 拒，不能突发。这一块改走 legacy 重新对齐。
                                stream_.set_tx_sent(br.tx_ack);
                                armgo      = false;
                                skip_burst = true;
                                ++fallback;
                            }
                        } else if (rep.cmd == kCmdError && !rep.payload.empty()) {
                            // 上一帧 ARMGO 被拒（OFFSET 带期望值，BUSY 带总空闲），块没武装。
                            resolved = true;
                            const uint8_t code = rep.payload[0];
                            if (code == kErrOffset && rep.payload.size() >= 3)
                                stream_.set_tx_sent(Be16(&rep.payload[1]));
                            else
                                stream_.set_tx_sent(static_cast<uint16_t>(stream_.tx_sent() - len));
                            std::printf("blk-up armgo reject n=%d code=%u %s\n", out_n, code, CtrlErrName(code));
                            ++other_fail;
                            armgo      = false;
                            skip_burst = true;
                            ++fallback;
                        }
                    }
                    if (!resolved) {
                        // 结果没随这一拍回来。先按已提交保持乐观偏移；真没提交的话下一帧
                        // ARMGO 会被 OFFSET 拒，那时再按期望值回滚。
                        std::printf("blk-up result missing n=%d\n", out_n);
                        ++other_fail;
                    }
                }
                if (stamp && attempt == 0) {
                    struct timespec post_done;
                    clock_gettime(CLOCK_MONOTONIC, &post_done);
                    t_post_.Add(MonoUs(rx_back, post_done));
                }
                if (skip_burst)
                    break;
                time_wait_ = true;
                armed_dma  = WaitDmaArmed();
                time_wait_ = false;
                if (!armed_dma)
                    std::fprintf(stderr, "blk-up dma not armed n=%d attempt=%d\n", n, attempt);
            }
            if (skip_burst) {
                time_slot_ = 0;
                --n;
                continue;
            }
            if (!armed_dma) {
                std::fprintf(stderr, "blk-up dma not armed n=%d\n", n);
                return fail();
            }
            struct timespec prep_dummy{};
            if (stamp)
                clock_gettime(CLOCK_MONOTONIC, &prep_dummy);
            std::vector<uint8_t> dummy(static_cast<std::size_t>(len));
            if (stamp) {
                struct timespec prep_dummy_done;
                clock_gettime(CLOCK_MONOTONIC, &prep_dummy_done);
                t_prep_.Add(MonoUs(prep_dummy, prep_dummy_done));
            }
            if (!Burst(block.data(), dummy.data(), len, dma_hz_, &err))
                return fail();
            if (stamp) {
                struct timespec bw1;
                clock_gettime(CLOCK_MONOTONIC, &bw1);
                const int64_t wall_us = MonoUs(bw0, bw1);
                t_block_.Add(wall_us);
                t_resid_.Add(TimingResidual(wall_us, t_prep_.sum_us - prep0, t_fixed_.sum_us - fixed0,
                                            t_gap_.sum_us - gap0, (t_wait_.sum_us + t_wait_to_.sum_us) - wait0,
                                            t_ctrl_.sum_us - ctrl0, t_retry_.sum_us - retry0, t_dma_.sum_us - dma0,
                                            t_post_.sum_us - post0, t_settle_.sum_us - settle0));
            }
            time_slot_ = 0;
            // 乐观推进：结果下一拍才读回，失败时按结果帧的 tx_ack 回滚。
            stream_.set_tx_sent(static_cast<uint16_t>(stream_.tx_sent() + len));
            outstanding = true;
            out_seq     = this_seq;
            out_n       = n;
            out_crc     = crc;
            continue;
        }
        time_slot_ = 0;
        uint8_t arm[8];
        BlkUpArmRequest(kBlkArm, static_cast<uint8_t>(n + 1), stream_.tx_sent(), static_cast<uint16_t>(len), crc,
                        arm);
        uint8_t rx[kFrameSize];
        if (!Xfer(kCmdBlkUp, arm, 8, rx, &err))
            return fail();
        uint8_t go[2] = {kBlkGo, arm[1]};
        if (!Xfer(kCmdBlkUp, go, 2, rx, &err))
            return fail();
        Frame      rep;
        BlkUpReply br;
        if (!Decode(rx, &rep) || !ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) ||
            br.phase != kBlkArm || br.status != 0) {
            std::printf("blk-up arm fail n=%d cmd=0x%02X st=%u\n", n, rep.cmd,
                        rep.payload.size() > 1 ? rep.payload[1] : 0);
            ++other_fail;
            continue;
        }
        WaitGap();
        std::vector<uint8_t> dummy(static_cast<std::size_t>(len));
        if (!Burst(block.data(), dummy.data(), len, dma_hz_, &err))
            return fail();
        bool saw_result = false;
        for (int k = 0; k < 6 && !saw_result; ++k) {
            if (k == 0)
                WaitGap();
            else
                SleepMs(10);
            if (!Xfer(kCmdPing, nullptr, 0, rx, &err))
                return fail();
            if (Decode(rx, &rep) && ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) &&
                br.phase == 3)
                saw_result = true;
        }
        if (!saw_result || br.status != 0) {
            const unsigned phase = rep.payload.empty() ? 0 : rep.payload[0];
            const unsigned st    = rep.payload.size() > 1 ? rep.payload[1] : 0;
            std::printf("blk-up result fail n=%d cmd=0x%02X phase=%u st=%u crc=0x%04X\n", n, rep.cmd, phase, st, crc);
            if (st == 2)
                ++crc_fail;
            else
                ++other_fail;
            continue;
        }
        if (!blk_timing_)
            std::printf("blk-up ok n=%d len=%d crc=0x%04X\n", n, len, crc);
        stream_.set_tx_sent(static_cast<uint16_t>(stream_.tx_sent() + len));
        ++ok;
        // 流已对齐且上一块结果正常，回到 ARMGO 快路径。
        armgo = blk_armgo_;
    }
    if (outstanding) {
        // 最后一块的结果没有下一拍可搭，用纯轮询帧收尾。
        time_slot_ = 2;
        uint8_t rx[kFrameSize];
        Frame   rep;
        bool    saw = false;
        bool result_ready = false;
        for (int k = 0; k < 6 && !saw; ++k) {
            if (!result_ready) {
                if (!WaitGapAfterBurst())
                    continue;
                result_ready = true;
            } else if (k != 0)
                SleepMs(10);
            if (!Xfer(kCmdPing, nullptr, 0, rx, &err))
                return fail();
            if (!Decode(rx, &rep) || rep.seq != out_seq)
                continue;
            BlkUpReply br;
            if (ParseBlkUpReply(rep.cmd, rep.payload.data(), rep.payload.size(), &br) && br.phase == 3) {
                saw = true;
                if (br.status == 0) {
                    if (!blk_timing_)
                        std::printf("blk-up ok n=%d len=%d crc=0x%04X\n", out_n, len, out_crc);
                    ++ok;
                } else {
                    std::printf("blk-up result fail n=%d phase=%u st=%u crc=0x%04X\n", out_n, br.phase, br.status,
                                out_crc);
                    if (br.status == 2)
                        ++crc_fail;
                    else
                        ++other_fail;
                    stream_.set_tx_sent(br.tx_ack);
                }
            } else if (rep.cmd == kCmdError && !rep.payload.empty()) {
                saw = true;
                std::printf("blk-up armgo reject n=%d code=%u %s\n", out_n, rep.payload[0],
                            CtrlErrName(rep.payload[0]));
                ++other_fail;
                if (rep.payload[0] == kErrOffset && rep.payload.size() >= 3)
                    stream_.set_tx_sent(Be16(&rep.payload[1]));
                else
                    stream_.set_tx_sent(static_cast<uint16_t>(stream_.tx_sent() - len));
            }
        }
        if (!saw) {
            std::printf("blk-up result missing n=%d\n", out_n);
            ++other_fail;
        }
    }
    time_blk_  = false;
    time_slot_ = 0;
    time_wait_ = false;
    spi_.set_time_ioctl(false);
    const bool have_after = ReadStatusInto(&after, &err);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double sec  = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    const double rate = sec > 0 ? (ok * len) / sec : 0;
    std::printf("blk-up len=%d pass=%d/%d rate=%.0f B/s mode=%s fallback=%d\n", len, ok, rounds, rate,
                blk_armgo_ ? "armgo" : "legacy", fallback);
    PrintBlkDelta("up", len, gap_ms_, rounds, ok, crc_fail, other_fail, 0, 0, before, after, have_before && have_after,
                  stats_.Delta(stat0), int_low_timeout_);
    if (blk_timing_)
        PrintBlkTiming(len);
    return ok == rounds ? 0 : 2;
}

void Driver::PrintBlkTiming(int len) const
{
    const double wire_ctrl = WireUs(static_cast<int>(kFrameSize), ctrl_hz_);
    const double wire_dma  = WireUs(len, dma_hz_);
    const double wire      = wire_ctrl + wire_dma;
    double       accounted = 0;
    if (t_block_.n > 0) {
        accounted = static_cast<double>(t_wait_.sum_us + t_ctrl_.sum_us + t_retry_.sum_us + t_dma_.sum_us) /
                    static_cast<double>(t_block_.n);
    }
    const double slack   = t_block_.MeanUs() - accounted;
    const double nonwire = t_block_.MeanUs() - wire;
    auto         line    = [](const char* name, const UsStat& s) {
        std::printf("blk-timing %s n=%d mean=%.3f ms min=%.3f max=%.3f\n", name, s.n, s.MeanUs() / 1000.0,
                    static_cast<double>(s.min_us) / 1000.0, static_cast<double>(s.max_us) / 1000.0);
    };
    const double nb = t_block_.n > 0 ? static_cast<double>(t_block_.n) : 0;
    auto per = [&](int64_t sum) { return nb > 0 ? static_cast<double>(sum) / nb / 1000.0 : 0; };
    const char* how = "gap";
    if (int_wait_ == IntWaitKind::kEdge)
        how = "edge";
    else if (int_wait_ == IntWaitKind::kLevel)
        how = "level";
    std::printf("blk-timing len=%d ctrl_hz=%u dma_hz=%u pace_ms=%d int=%s settle_us=%d int_low_timeout=%d\n", len,
                ctrl_hz_, dma_hz_, XferPaceMs(wait_int_, xfer_delay_ms_), how, settle_us_, int_low_timeout_);
    line("prep", t_prep_);
    line("fixed-delay", t_fixed_);
    line("wait-int", t_wait_);
    line("wait-int-timeout", t_wait_to_);
    line("wait-gap", t_gap_);
    line("ctrl-spi", t_ctrl_);
    line("ctrl-retry", t_retry_);
    line("ctrl-tail", t_tail_);
    line("dma-spi", t_dma_);
    line("post", t_post_);
    line("settle", t_settle_);
    line("residual", t_resid_);
    line("block-wall", t_block_);
    std::printf("blk-timing wire ctrl=%.3f ms dma=%.3f ms sum=%.3f ms\n", wire_ctrl / 1000.0, wire_dma / 1000.0,
                wire / 1000.0);
    std::printf("blk-timing accounted=%.3f ms slack=%.3f ms nonwire=%.3f ms\n", accounted / 1000.0, slack / 1000.0,
                nonwire / 1000.0);
    std::printf("blk-timing per-block prep=%.3f fixed=%.3f gap=%.3f wait-int=%.3f ctrl=%.3f retry=%.3f dma=%.3f "
                "post=%.3f settle=%.3f residual=%.3f wall=%.3f ms\n",
                per(t_prep_.sum_us), per(t_fixed_.sum_us), per(t_gap_.sum_us),
                per(t_wait_.sum_us + t_wait_to_.sum_us), per(t_ctrl_.sum_us), per(t_retry_.sum_us), per(t_dma_.sum_us),
                per(t_post_.sum_us), per(t_settle_.sum_us), t_resid_.MeanUs() / 1000.0, t_block_.MeanUs() / 1000.0);
    if (blk_ping_tries_ > 0) {
        std::printf("blk-timing ping tries=%d ctrl-tail=%.3f ms (phase=3 confirm via PING MISO)\n", blk_ping_tries_,
                    t_tail_.MeanUs() / 1000.0);
    }
    std::printf("blk-timing note prep is fill/CRC/ARMGO/encode and the burst buffer; fixed is the pace sleep "
                "(0 with --wait-int unless --xfer-delay-ms); gap is --gap sleep; wait-int defaults to level poll; "
                "--wait-int-edge after a burst waits for gpio41 to fall before the result rise (already high is "
                "not the result); the arm wait still treats an already high line as armed; settle is the busy "
                "spin after an edge hit; post is after ioctl before the next wait or burst; residual is "
                "block-wall minus those\n");
}

int Driver::BlkDn(int len, int rounds)
{
    std::string err;
    if (!Start(&err)) {
        std::fprintf(stderr, "reset failed: %s\n", err.c_str());
        return 1;
    }
    Status before{};
    Status after{};
    const bool have_before = ReadStatusInto(&before, &err);
    int        ok          = 0;
    int        crc_fail    = 0;
    int        other_fail  = 0;
    int        first_bad   = 0;
    int        empty       = 0;
    const RetryStats stat0 = stats_;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int n = 0; n < rounds; ++n) {
        uint8_t req[6];
        req[0] = 1;
        req[1] = static_cast<uint8_t>(n + 1);
        PutBe16(req + 2, stream_.rx_expect());
        PutBe16(req + 4, static_cast<uint16_t>(len));
        uint8_t rx[kFrameSize];
        if (!Xfer(kCmdBlkDn, req, 6, rx, &err))
            return 1;
        uint8_t go[2] = {2, req[1]};
        if (!Xfer(kCmdBlkDn, go, 2, rx, &err))
            return 1;
        Frame rep;
        if (!Decode(rx, &rep) || rep.cmd != static_cast<uint8_t>(kCmdBlkDn | kCmdReply) || rep.payload.size() < 9) {
            std::printf("blk-dn req fail n=%d cmd=0x%02X\n", n, rep.cmd);
            ++other_fail;
            continue;
        }
        if (rep.payload[1] == 1) {
            if (empty_wait_ms_ > 0) {
                const int waited = ElapsedMs(t0);
                if (waited < empty_wait_ms_) {
                    SleepMs(gap_ms_ > 0 ? gap_ms_ : 20);
                    --n;
                    continue;
                }
            }
            std::printf("blk-dn empty n=%d\n", n);
            ++empty;
            continue;
        }
        const int      blen = Be16(&rep.payload[5]);
        const uint16_t crc  = Be16(&rep.payload[7]);
        if (blen < 1 || blen > len || blen > 4096) {
            std::printf("blk-dn bad blen n=%d blen=%d\n", n, blen);
            ++other_fail;
            continue;
        }
        const int      clocks = blen + (dn_pad_ ? 1 : 0);
        WaitGap();
        std::vector<uint8_t> tx(static_cast<std::size_t>(clocks), 0xFF);
        std::vector<uint8_t> got(static_cast<std::size_t>(clocks));
        if (!Burst(tx.data(), got.data(), clocks, dma_hz_, &err))
            return 1;
        const uint8_t* body = got.data();
        if (dn_pad_) {
            if (got.empty() || got[0] != 0xA5) {
                std::printf("blk-dn pad missing n=%d\n", n);
                ++other_fail;
                continue;
            }
            body = got.data() + 1;
        }
        const bool crc_ok = Crc16(body, static_cast<std::size_t>(blen)) == crc;
        if (!crc_ok) {
            const bool suspect = BlkDnFirstByteSuspect(body, blen, crc);
            if (suspect)
                ++first_bad;
            std::printf("blk-dn crc fail n=%d blen=%d first=0x%02X suspect=%d\n", n, blen,
                        blen > 0 ? body[0] : 0, suspect ? 1 : 0);
            ++crc_fail;
            continue;
        }
        std::printf("blk-dn ok n=%d blen=%d crc=0x%04X first=0x%02X\n", n, blen, crc, blen > 0 ? body[0] : 0);
        stream_.set_rx_expect(static_cast<uint16_t>(stream_.rx_expect() + blen));
        ++ok;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double sec  = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    const double rate = sec > 0 ? (ok * len) / sec : 0;
    const bool have_after = ReadStatusInto(&after, &err);
    std::printf("blk-dn len=%d pass=%d empty=%d/%d rate=%.0f B/s\n", len, ok, empty, rounds, rate);
    if (crc_fail > 0 && first_bad == crc_fail)
        std::printf("blk-dn first-byte suspect on every crc failure\n");
    PrintBlkDelta("dn", len, gap_ms_, rounds, ok, crc_fail, other_fail, first_bad, empty, before, after,
                  have_before && have_after, stats_.Delta(stat0), int_low_timeout_);
    return ok == rounds ? 0 : 2;
}

namespace {

bool UartTapeActive()
{
    const char* e = std::getenv("TCP_HTTP_GET_UART_TAPE");
    return e && e[0] == '1';
}

static bool UartByteJournalActive()
{
    const char* e = std::getenv("TCP_HTTP_GET_BYTE_JOURNAL");
    return e && e[0] == '1';
}

static uint64_t g_uart_byte_journal_seq = 0;

int UartTapeHexDumpMax()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_PULL_HEX");
    if (!e || !e[0])
        return 24;
    return std::atoi(e);
}

}  // namespace

static int UartByteJournalHexMax()
{
    const char* e = std::getenv("TCP_HTTP_GET_BYTE_JOURNAL_HEX_MAX");
    if (!e || !e[0])
        return 512;
    return std::atoi(e);
}

uint16_t Driver::rx_chunk_stream_start(std::size_t chunk_len) const
{
    const uint16_t end = stream_.rx_expect();
    return static_cast<uint16_t>(end - static_cast<uint16_t>(chunk_len));
}

void Driver::UartByteJournalRxq(const std::string& chunk, const char* src)
{
    if (!UartByteJournalActive() || chunk.empty())
        return;
    const uint16_t end   = stream_.rx_expect();
    const uint16_t start = rx_chunk_stream_start(chunk.size());
    const int      nhex  = std::min(static_cast<int>(chunk.size()), UartByteJournalHexMax());
    std::fprintf(stderr, "uart_byte_journal seq=%llu src=%s stream_off=%u len=%zu rx_expect=%u hex=",
                 static_cast<unsigned long long>(++g_uart_byte_journal_seq), src ? src : "xfer_rxq",
                 static_cast<unsigned>(start), chunk.size(), static_cast<unsigned>(end));
    for (int i = 0; i < nhex; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(chunk[i]));
    std::fprintf(stderr, "\n");
}

void Driver::UartByteJournalBlkDn(uint16_t stream_off, const uint8_t* data, int len)
{
    if (!UartByteJournalActive() || !data || len <= 0)
        return;
    const int nhex = len > UartByteJournalHexMax() ? UartByteJournalHexMax() : len;
    std::fprintf(stderr, "uart_byte_journal seq=%llu src=blk_dn stream_off=%u len=%d rx_expect=%u hex=",
                 static_cast<unsigned long long>(++g_uart_byte_journal_seq), static_cast<unsigned>(stream_off), len,
                 static_cast<unsigned>(stream_.rx_expect()));
    for (int i = 0; i < nhex; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(data[i]));
    std::fprintf(stderr, "\n");
}

void Driver::UartTapeReset()
{
    uart_tape_.clear();
    uart_tape_blk_dn_pulls_ = 0;
}

bool Driver::UartTapeLoadGoldFile(const char* path)
{
    uart_tape_gold_.clear();
    if (!path || !path[0])
        return false;
    FILE* fp = std::fopen(path, "rb");
    if (!fp)
        return false;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0)
        uart_tape_gold_.append(buf, n);
    std::fclose(fp);
    std::fprintf(stderr, "tcp_http_get_uart_tape gold_load path=%s bytes=%zu\n", path, uart_tape_gold_.size());
    return !uart_tape_gold_.empty();
}

bool Driver::UartTapeSaveFile(const char* path) const
{
    if (!path || !path[0] || uart_tape_.empty())
        return false;
    FILE* fp = std::fopen(path, "wb");
    if (!fp)
        return false;
    const std::size_t n = uart_tape_.size();
    const bool ok         = std::fwrite(uart_tape_.data(), 1, n, fp) == n;
    std::fclose(fp);
    std::fprintf(stderr, "tcp_http_get_uart_tape gold_save path=%s bytes=%zu ok=%d\n", path, n, ok ? 1 : 0);
    return ok;
}

std::size_t Driver::UartTapeSize() const
{
    return uart_tape_.size();
}

static bool UartTapeCompareAt(const std::string& gold, std::size_t off, const uint8_t* data, std::size_t len,
                              const char* tag, int pull, uint32_t stream_off)
{
    if (off + len > gold.size()) {
        std::fprintf(stderr,
                     "tcp_http_get_uart_tape_mismatch tag=%s pull=%d stream_off=%u at=%zu len=%zu reason=gold_short "
                     "gold=%zu\n",
                     tag, pull, stream_off, off, len, gold.size());
        return false;
    }
    for (std::size_t i = 0; i < len; ++i) {
        if (gold[off + i] == data[i])
            continue;
        std::fprintf(stderr,
                     "tcp_http_get_uart_tape_mismatch tag=%s pull=%d stream_off=%u at=%zu+i=%zu got=%02x exp=%02x\n",
                     tag, pull, stream_off, off, i, data[i], static_cast<unsigned char>(gold[off + i]));
        const int hexn = UartTapeHexDumpMax();
        std::fprintf(stderr, "  got:");
        for (int j = 0; j < hexn && i + static_cast<std::size_t>(j) < len; ++j)
            std::fprintf(stderr, "%02x", data[i + static_cast<std::size_t>(j)]);
        std::fprintf(stderr, " exp:");
        for (int j = 0; j < hexn && off + i + static_cast<std::size_t>(j) < gold.size(); ++j)
            std::fprintf(stderr, "%02x", static_cast<unsigned char>(gold[off + i + static_cast<std::size_t>(j)]));
        std::fprintf(stderr, "\n");
        return false;
    }
    return true;
}

void Driver::UartTapeNoteRxChunk(const std::string& chunk, const char* tag)
{
    if (UartByteJournalActive())
        UartByteJournalRxq(chunk, tag ? tag : "xfer_rxq");
    if (!UartTapeActive() || chunk.empty())
        return;
    const char* blk_only = std::getenv("TCP_HTTP_GET_UART_TAPE_BLK_ONLY");
    if (blk_only && (blk_only[0] == '1' || blk_only[0] == 'y' || blk_only[0] == 'Y'))
        return;
    const uint16_t end   = stream_.rx_expect();
    const uint16_t start = static_cast<uint16_t>(end - static_cast<uint16_t>(chunk.size()));
    const uint8_t* data  = reinterpret_cast<const uint8_t*>(chunk.data());
    const std::size_t len = chunk.size();
    const std::size_t off = static_cast<std::size_t>(start);
    if (!uart_tape_gold_.empty()) {
        if (!UartTapeCompareAt(uart_tape_gold_, off, data, len, tag ? tag : "xfer", 0, start))
            std::fprintf(stderr, "tcp_http_get_uart_tape_xfer_verify FAIL tag=%s stream_off=%u len=%zu\n", tag, start,
                         len);
    } else {
        if (uart_tape_.size() < off)
            uart_tape_.resize(off, 0);
        if (uart_tape_.size() == off)
            uart_tape_.append(chunk);
        else
            (void)UartTapeCompareAt(uart_tape_, off, data, len, tag ? tag : "xfer", 0, start);
    }
    if (tag)
        std::fprintf(stderr, "tcp_http_get_uart_tape_xfer tag=%s stream_off=%u len=%zu rx_expect=%u\n", tag, start,
                     len, end);
}

bool Driver::UartTapeNoteBlkDn(uint16_t stream_off, const uint8_t* data, int len)
{
    UartByteJournalBlkDn(stream_off, data, len);
    if (!UartTapeActive() || !data || len <= 0)
        return true;
    const std::size_t off = static_cast<std::size_t>(stream_off);
    const char*       run = std::getenv("TCP_HTTP_GET_RUN_TAG");
    if (!uart_tape_gold_.empty()) {
        const bool ok =
            UartTapeCompareAt(uart_tape_gold_, off, data, static_cast<std::size_t>(len), "blk_dn",
                              ++uart_tape_blk_dn_pulls_, stream_off);
        std::fprintf(stderr,
                     "tcp_http_get_blk_dn_pull_verify run=%s pull=%d stream_off=%u len=%d vs_gold=%s rx_expect_after=%u\n",
                     run ? run : "-", uart_tape_blk_dn_pulls_, stream_off, len, ok ? "ok" : "FAIL",
                     static_cast<unsigned>(stream_.rx_expect()));
        return ok;
    }
    if (uart_tape_.size() < off)
        uart_tape_.resize(off, 0);
    if (uart_tape_.size() > off) {
        const char* ow = std::getenv("TCP_HTTP_GET_UART_TAPE_OVERWRITE");
        if (ow && (ow[0] == '1' || ow[0] == 'y' || ow[0] == 'Y')) {
            for (int i = 0; i < len; ++i)
                uart_tape_[off + static_cast<std::size_t>(i)] = data[i];
        } else if (!UartTapeCompareAt(uart_tape_, off, data, static_cast<std::size_t>(len), "blk_dn_overlap",
                                     ++uart_tape_blk_dn_pulls_, stream_off))
            return false;
    } else {
        uart_tape_.append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(len));
    }
    ++uart_tape_blk_dn_pulls_;
    const int hexn = UartTapeHexDumpMax();
    std::fprintf(stderr, "tcp_http_get_blk_dn_pull_raw run=%s pull=%d stream_off=%u len=%d hex=", run ? run : "-",
                 uart_tape_blk_dn_pulls_, stream_off, len);
    for (int i = 0; i < hexn && i < len; ++i)
        std::fprintf(stderr, "%02x", data[i]);
    std::fprintf(stderr, "\n");
    return true;
}

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106
