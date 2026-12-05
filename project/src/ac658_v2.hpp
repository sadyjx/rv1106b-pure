#ifndef RV1106B_AC658_V2_HPP
#define RV1106B_AC658_V2_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// v2 透传的纯逻辑：帧编解码，以及 XFER 的 tx_ack / rx_off 偏移。
// 不打开 spidev，主机单测只编译这一层。通信会话在 ac658_v2_link。

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

constexpr uint8_t     kVersion    = 2;
constexpr std::size_t kFrameSize  = 64;
constexpr std::size_t kPayloadMax = 54;
constexpr int         kXferTxMax  = 50;
constexpr int         kXferRxMax  = 47;

constexpr uint8_t kCmdPing   = 0x01;
constexpr uint8_t kCmdStatus = 0x02;
constexpr uint8_t kCmdXfer   = 0x10;
constexpr uint8_t kCmdBlkUp  = 0x11;
constexpr uint8_t kCmdBlkDn  = 0x12;
constexpr uint8_t kCmdCtrl   = 0x13;
constexpr uint8_t kCmdReply  = 0x80;
constexpr uint8_t kCmdError  = 0xFF;

constexpr uint8_t kCtrlModemReset = 1;
constexpr uint8_t kCtrlSetBaud    = 2;
/* 透传默认 460800。e95f56fe：64KB×3 与 256KB md5 匹配、rx_drop=0、kbps_read≥20。
   主机默认不发 SET_BAUD。921600 只在 AC658_UART_BAUD / --uart-baud 显式给出时发送。 */
constexpr uint32_t kUartBaudDefault = 460800;
constexpr uint32_t kUartBaudAlt     = 921600;
constexpr uint8_t kCtrlFlush      = 3;
constexpr uint8_t kCtrlBlkHint    = 4;
constexpr uint8_t kCtrlClear      = 5;
constexpr uint8_t kCtrlMcuReset   = 6;
constexpr uint8_t kCtrlInfo       = 7;
constexpr uint8_t kCtrlDnDiag     = 8;
constexpr uint8_t kCtrlXferDiag   = 10;  // 只读。固件 claude/xfer-diag 才有
constexpr uint8_t kFlushMask      = 0x07;
constexpr uint8_t kFlagModemReady = 0x01;
constexpr int     kDefaultReadyMs = 10000;
// 发出 MCU_RESET 后不时钟 0x93。658 要等看门狗超时才重启，大约 2 秒。
constexpr int     kMcuResetSettleMs = 2000;

constexpr uint8_t kErrBadCmd       = 1;
constexpr uint8_t kErrBadLen       = 2;
constexpr uint8_t kErrBusy         = 3;
constexpr uint8_t kErrTooBig       = 5;
constexpr uint8_t kErrParam        = 6;
constexpr uint8_t kErrBlk          = 7;
constexpr uint8_t kErrOffset       = 8;
constexpr uint8_t kErrNotSupported = 9;
constexpr uint8_t kErrBadFrame     = 10;
constexpr int     kDefaultRetries  = 3;

// BLK_UP / BLK_DN 的子命令。ARMGO 是 cad77e95 起的快路径：一帧完成 ARM+GO。
constexpr uint8_t kBlkArm   = 1;
constexpr uint8_t kBlkGo    = 2;
constexpr uint8_t kBlkArmGo = 3;

inline bool ModemReady(uint8_t flags)
{
    return (flags & kFlagModemReady) != 0;
}

// FLUSH 之前时钟出来的旧回复经常对不上当前帧。记一条调试，不当错误。
inline const char* UndecodedRxNote(bool before_flush)
{
    return before_flush ? "pre-flush stale frame ignored" : "frame rx undecodable";
}

enum class ReadyWait { kPoll, kReady, kTimeout };

// 这一拍已经看到 MODEM_READY 就成功。否则满 limit_ms 失败，没满就再问。
inline ReadyWait ReadyWaitState(int elapsed_ms, int limit_ms, bool have_flags, uint8_t flags)
{
    if (have_flags && ModemReady(flags))
        return ReadyWait::kReady;
    if (limit_ms < 0)
        limit_ms = 0;
    if (elapsed_ms >= limit_ms)
        return ReadyWait::kTimeout;
    return ReadyWait::kPoll;
}

struct Frame {
    uint8_t              cmd = 0;
    uint16_t             seq = 0;
    std::vector<uint8_t> payload;
};

struct XferReply {
    uint8_t        flags    = 0;
    uint16_t       tx_ack   = 0;
    uint16_t       rx_off   = 0;
    uint16_t       rx_avail = 0;
    const uint8_t* data     = nullptr;
    int            len      = 0;
};

struct Status {
    uint8_t  proto_ver      = 0;
    uint8_t  flags          = 0;
    uint8_t  modem_state    = 0;
    uint32_t uart_baud      = 0;
    uint16_t rx_used        = 0;
    uint16_t rx_unsent      = 0;
    uint16_t rx_cap         = 0;
    uint16_t tx_used        = 0;
    uint16_t tx_cap         = 0;
    uint16_t frames_ok      = 0;
    uint16_t err_size       = 0;
    uint16_t err_crc        = 0;
    uint16_t err_fmt        = 0;
    uint16_t rx_drop        = 0;
    uint16_t uart_err       = 0;
    /* STATUS [48..49]：片数预算用尽且 bit9 仍置的次数。
       [50] 每片字节，[51] 最多几片，[52] 实际最大片数。短回复里这些是 0。 */
    uint16_t uart_cap        = 0;
    uint8_t  uart_slice      = 0;
    uint8_t  uart_slice_max  = 0;
    uint8_t  uart_slice_peak = 0;
    uint16_t blk_ok         = 0;
    uint16_t blk_fail       = 0;
    uint16_t rx_rewind      = 0;
    uint16_t handshake_fail = 0;
    uint32_t fw_build       = 0;
    uint32_t uptime_s       = 0;
};

// 测试期间约 1 Hz 采 STATUS 时记录的峰值（COM3 无水位，只能看 SPI）。
struct StatusPeak {
    uint16_t max_tx_used   = 0;
    uint16_t max_rx_used   = 0;
    uint16_t max_rx_unsent = 0;

    void Reset();
    void Update(const Status& st);
};

uint16_t Crc16(const uint8_t* data, std::size_t len);

// CRC 已经不对时，首字节像垫字节、空字节或重复字节，单独记一笔。
inline bool BlkDnFirstByteSuspect(const uint8_t* p, int n, uint16_t crc)
{
    if (!p || n < 2 || Crc16(p, static_cast<std::size_t>(n)) == crc)
        return false;
    return p[0] == 0xA5 || p[0] == 0xFF || p[0] == 0x00 || p[0] == p[1];
}

bool Encode(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, uint8_t out[kFrameSize]);
bool Decode(const uint8_t in[kFrameSize], Frame* out);

bool ParseXferReply(const uint8_t* payload, std::size_t len, XferReply* out);
bool ParseStatus(const uint8_t* payload, std::size_t len, Status* out);
// CTRL FLUSH 回复前 6 字节：[0]=sub [1]=结果 [2..3]=tx_expect [4..5]=rx_base。长度不够则失败。
bool ParseFlushReply(const uint8_t* payload, std::size_t len, uint16_t* tx_expect, uint16_t* rx_base);

// 26 字节扩展回复。len 在 6 和 25 之间时只填游标，has_ext 为假。
struct FlushReply {
    uint8_t  status     = 0xFF;
    uint16_t tx_expect  = 0;
    uint16_t rx_base    = 0;
    uint16_t rx_next    = 0;
    uint8_t  ver        = 0;
    uint8_t  dirty      = 0;
    uint32_t fw_build   = 0;
    uint32_t build_unix = 0;
    uint32_t remain     = 0;
    uint32_t session    = 0;
    bool     has_ext    = false;
};

bool ParseFlushReply(const uint8_t* payload, std::size_t len, FlushReply* out);

// 请求 6 字节：sub=3，掩码 0x07，会话号 u32 大端。会话号 0 改写成 1，探针不发出 0。
void FlushRequest(uint8_t out[6], uint32_t session);

// CTRL INFO（sub 7）回复 16 字节。sub 不是 7 或长度不够则失败。
struct InfoReply {
    uint8_t  status     = 0xFF;
    uint8_t  ver        = 0;
    uint8_t  dirty      = 0;
    uint32_t fw_build   = 0;
    uint32_t build_unix = 0;
    uint32_t remain     = 0;
};

bool ParseInfoReply(const uint8_t* payload, std::size_t len, InfoReply* out);

// CTRL DN_DIAG（sub 8）。slot 0xFF 为摘要 8 字节；否则 32 字节 ARM 快照。
struct DnDiagArm {
    uint16_t rx_r            = 0;
    uint16_t rx_w            = 0;
    uint16_t rx_base         = 0;
    uint16_t rx_next         = 0;
    uint16_t rx_ack          = 0;
    uint16_t rx_unsent       = 0;
    uint16_t ring_used       = 0;
    uint16_t arm_idx         = 0;
    uint16_t rx_dn_phys      = 0;
    uint16_t rx_idx_u16      = 0;
    uint8_t  idx_use_dn      = 0;
    uint8_t  idx_match       = 0;
    uint8_t  rel_slot        = 0;
    uint8_t  ring_slot       = 0;
    uint16_t blen            = 0;
    uint16_t arm_crc         = 0;
    uint16_t emit_start      = 0;
    uint16_t emit_len        = 0;
    bool     is_summary      = false;
    uint16_t count           = 0;
    uint8_t  head            = 0;
};

bool ParseDnDiagReply(const uint8_t* payload, std::size_t len, DnDiagArm* out);

// CTRL 请求：[0]=sub，后面是参数。放不下 54 字节则返回 -1。
int CtrlRequest(uint8_t sub, const uint8_t* extra, int extra_len, uint8_t* out);
// MCU_RESET 载荷固定 3 字节：sub=6，魔数 A5 5A。
void McuResetRequest(uint8_t out[3]);

struct CtrlReply {
    uint8_t cmd      = 0;  // 0x93 或 0xFF
    uint8_t sub      = 0;  // 仅 0x93 有效
    uint8_t status   = 0;  // 0x93 的结果字节，或 0xFF 的错误码
    bool    accepted = false;
};

// 0x93 至少 2 字节；0xFF 至少 1 字节。其它命令返回 false。
bool ParseCtrlReply(uint8_t cmd, const uint8_t* payload, std::size_t len, CtrlReply* out);
const char* CtrlErrName(uint8_t code);

// BLK_UP 的 ARM / ARMGO 请求载荷 8 字节：sub、id、tx_off、blen、crc，全大端。
// sub 传 kBlkArm 或 kBlkArmGo，两者布局相同（协议 §6.1 / §6.2.1）。
void BlkUpArmRequest(uint8_t sub, uint8_t id, uint16_t tx_off, uint16_t blen, uint16_t crc, uint8_t out[8]);

struct BlkUpReply {
    uint8_t  phase       = 0;     // 1 = ARM 应答，3 = 块结果
    uint8_t  status      = 0;     // 0 成功，2 CRC 错，7 超时 / 中止
    uint8_t  id          = 0;
    uint16_t blen        = 0;
    uint16_t tx_ack      = 0;     // 658 当前 tx_expect
    uint8_t  prev_id     = 0;     // 仅 phase=1
    uint8_t  prev_status = 0xFF;  // 仅 phase=1
};

// 0x91 回复：phase=1 要 9 字节，phase=3 要 7 字节。ARMGO 成功不装回复，
// 块结果（phase=3）随下一帧控制帧带回，seq 等于那帧 ARMGO 的 seq。
bool ParseBlkUpReply(uint8_t cmd, const uint8_t* payload, std::size_t len, BlkUpReply* out);

// MISO 分类。滞后一拍：这份 MISO 属于上一拍请求。
// retry 为真时不要前进流偏移，按原 seq、原载荷重发那一拍。
enum class MisoFault : uint8_t {
    kNone = 0,
    kBadShort,
    kBadCrc,
    kBadFmt,
    kBadDrop,
    kMisoCrc,
    kMisoMagic,
    kMisoVersion,
    kMisoLen,
};

struct MisoClass {
    bool      retry = false;
    MisoFault fault = MisoFault::kNone;
    Frame     frame;
};

struct RetryStats {
    int retries    = 0;
    int bad_short  = 0;
    int bad_crc    = 0;
    int bad_fmt    = 0;
    int bad_drop   = 0;
    int miso_crc   = 0;
    int miso_magic = 0;
    int miso_ver   = 0;
    int miso_len   = 0;

    void Add(MisoFault fault, bool did_resend);
    RetryStats Delta(const RetryStats& older) const;
};

// 墙钟微秒累加。BLK timing 摘要用，不碰 SPI。
struct UsStat {
    int     n      = 0;
    int64_t sum_us = 0;
    int64_t min_us = 0;
    int64_t max_us = 0;

    void   Add(int64_t us);
    double MeanUs() const { return n > 0 ? static_cast<double>(sum_us) / static_cast<double>(n) : 0; }
};

// 按字节和时钟算的线上时间（微秒）。hz 为 0 时返回 0。
inline double WireUs(int bytes, uint32_t hz)
{
    if (bytes <= 0 || hz == 0)
        return 0;
    return static_cast<double>(bytes) * 8.0 * 1e6 / static_cast<double>(hz);
}

// 块墙钟减去已标注的各段。正数是还没归类的时间。
inline int64_t TimingResidual(int64_t wall_us, int64_t prep_us, int64_t fixed_us, int64_t gap_us, int64_t wait_us,
                              int64_t ctrl_us, int64_t retry_us, int64_t dma_us, int64_t post_us,
                              int64_t settle_us = 0)
{
    return wall_us - (prep_us + fixed_us + gap_us + wait_us + ctrl_us + retry_us + dma_us + post_us + settle_us);
}

// 突发 ioctl 返回后的结果等待。当时为高是武装留下的，不是结果；要先看到变低。
enum class IntResultPhase { kNeedLow, kNeedHigh, kLowTimeout };

inline IntResultPhase DecideResultInt(int level, bool low_timed_out)
{
    if (level == 0)
        return IntResultPhase::kNeedHigh;
    if (low_timed_out)
        return IntResultPhase::kLowTimeout;
    return IntResultPhase::kNeedLow;
}

// 上升沿已经看到，或者进 poll 前电平已经是高，才在下一拍 SPI 前 settle。
// 突发后的结果等待不算：那里的高要先等它掉下去。
inline int IntSettleUs(bool int_hit, int settle_us)
{
    if (!int_hit || settle_us <= 0)
        return 0;
    return settle_us;
}

// 两次传输之间的固定睡眠，单位毫秒。override_ms < 0 表示没写 --xfer-delay-ms：
// 有 PHY_INT 时不睡，没有时保持原来的 1 ms。
inline int XferPaceMs(bool wait_int, int override_ms)
{
    if (override_ms >= 0)
        return override_ms;
    return wait_int ? 0 : 1;
}

// dma_kick 武装脉冲：高电平出现后在该窗口内回落 = 已武装。
// 控制回复是拉高后保持，超过 kDmaArmReplyHoldUs 不算脉冲。
// 低于 kDmaArmPulseMinUs 的毛刺继续等。与 xfer-delay / 「INT 连续低」无关。
// 板上 dma_kick 空转大多约 6.4ms，中断会拉长到十几毫秒。
// 一直高到 50ms 才当控制回复；这之前回落都算武装脉冲。
constexpr int64_t kDmaArmPulseMinUs = 200;
constexpr int64_t kDmaArmReplyHoldUs = 50000;

enum class DmaArmSeen { kWait, kArmed, kReply };

inline DmaArmSeen ClassifyDmaArm(bool saw_high, bool now_high, int64_t high_us)
{
    if (!saw_high || high_us < 0)
        return DmaArmSeen::kWait;
    if (now_high)
        return high_us >= kDmaArmReplyHoldUs ? DmaArmSeen::kReply : DmaArmSeen::kWait;
    if (high_us >= kDmaArmPulseMinUs && high_us < kDmaArmReplyHoldUs)
        return DmaArmSeen::kArmed;
    return DmaArmSeen::kWait;
}

// 武装脉冲跟踪。帧开始前的粘高先忽略，看到拉低之后的下一次升高才计时。
// 这样 ARMGO 的 SPI 传输进行中就能采样，不会把上一拍回复当成脉冲。
enum class ArmTrack { kNeedLow, kNeedRise, kTiming, kArmed, kReply };

struct ArmTrackState {
    ArmTrack phase   = ArmTrack::kNeedLow;
    int64_t  high_at = 0;
    int64_t  hold_us = 0;
};

inline ArmTrackState StepArmTrack(ArmTrackState s, int level, int64_t now_us)
{
    if (s.phase == ArmTrack::kArmed || s.phase == ArmTrack::kReply || level < 0)
        return s;
    if (s.phase == ArmTrack::kNeedLow) {
        if (level == 0)
            s.phase = ArmTrack::kNeedRise;
        return s;
    }
    if (s.phase == ArmTrack::kNeedRise) {
        if (level == 1) {
            s.phase   = ArmTrack::kTiming;
            s.high_at = now_us;
        }
        return s;
    }
    const int64_t us = now_us - s.high_at;
    if (level == 1) {
        if (us >= kDmaArmReplyHoldUs) {
            s.phase   = ArmTrack::kReply;
            s.hold_us = us;
        }
        return s;
    }
    if (us >= kDmaArmPulseMinUs && us < kDmaArmReplyHoldUs) {
        s.phase   = ArmTrack::kArmed;
        s.hold_us = us;
        return s;
    }
    s.phase   = ArmTrack::kNeedRise;
    s.high_at = 0;
    s.hold_us = 0;
    return s;
}

// poll 一次之后怎么处理。level 是重新读到的电平：1 高、0 低、负数没读到。
enum class IntEdgeAct { kHit, kTimeout, kRetry, kKeep };

inline IntEdgeAct DecideIntEdge(int poll_rc, int level, bool eintr)
{
    if (poll_rc < 0)
        return eintr ? IntEdgeAct::kRetry : IntEdgeAct::kTimeout;
    if (level == 1)
        return IntEdgeAct::kHit;
    if (poll_rc == 0)
        return IntEdgeAct::kTimeout;
    return IntEdgeAct::kKeep;
}

// used 是已经重发的次数。未达 limit 则 retry；已达则 fatal。
struct RetryDecision {
    bool      retry = false;
    bool      fatal = false;
    MisoFault fault = MisoFault::kNone;
};

MisoClass ClassifyMiso(const uint8_t raw[kFrameSize]);
RetryDecision DecideRetry(const uint8_t raw[kFrameSize], int used, int limit);
const char* FaultName(MisoFault fault);
// GPIO1_B1（PHY_INT / Linux GPIO41）在 0x20180028 的 [7:4]。0 才是 GPIO。
// 同寄存器 [11:8] 是 GPIO1_B2（PHY_RST），不要动。
inline bool Gpio1B1IsGpio(uint32_t iomux)
{
    return (iomux & 0xF0u) == 0;
}

inline bool Gpio1B2IsGpio(uint32_t iomux)
{
    return (iomux & 0xF00u) == 0;
}

// RV1103B GRF 写使能在高半字：mask=0xF、bit=4 → 0x00F00000，只把 [7:4] 写成 0。
inline uint32_t Gpio1B1ToGpioWrite()
{
    return 0x00F00000u;
}

// 只把 [11:8]（GPIO1_B2 / PHY_RST）写成 0（GPIO 功能），不动 B1。
inline uint32_t Gpio1B2ToGpioWrite()
{
    return 0x0F000000u;
}

// 一条上行、一条下行。偏移按 int16 差值比较，65536 回绕。
// 上行要等 tx_ack 走到前面才从队列删掉。下行只取和 rx_expect 重叠的新字节，有缺口整段丢掉。
class Stream {
public:
    void Clear();

    void     SetTx(const std::string& bytes);
    void     AppendTx(const std::string& bytes);
    void     DropRx(std::size_t n);
    void     DropTx(std::size_t n);
    void     PrependTx(const std::string& bytes);
    void     AppendRx(const uint8_t* data, int len);
    uint16_t tx_sent() const { return tx_sent_; }
    uint16_t rx_expect() const { return rx_expect_; }
    void     set_tx_sent(uint16_t v) { tx_sent_ = v; }
    void     set_rx_expect(uint16_t v) { rx_expect_ = v; }

    const std::string& txq() const { return txq_; }
    const std::string& rxq() const { return rxq_; }

    // 写出 4 字节头加最多 50 字节，返回这次 XFER 的载荷长度。
    int FillXfer(uint8_t body[kPayloadMax]) const;
    // 载荷不是一条完整的 0x90 正文时什么都不改，返回 false。
    bool ApplyXfer(const uint8_t* payload, std::size_t len);

private:
    uint16_t    tx_sent_   = 0;
    uint16_t    rx_expect_ = 0;
    std::string txq_;
    std::string rxq_;
};

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106

#endif
