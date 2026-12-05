#ifndef RV1106B_AC658_V2_LINK_HPP
#define RV1106B_AC658_V2_LINK_HPP

#include "ac658_spi.hpp"
#include "ac658_v2.hpp"

#include <ctime>
#include <cstdint>
#include <string>
#include <vector>

// 常驻的 v2 会话。启动时 FLUSH 一次，之后用同一组偏移做 XFER。
// AT 收发叠在这条流上面。探针调用这一层；enable_ac658=1 时主程序 ac658_dual 也用它。
// 两边不能同时打开 /dev/spidev0.0。

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

// 单次 BLK_UP 排水逐块时间线（探针 --blk-timeline，658 固件不改）。
struct BlkTimelineRow {
    int      idx           = 0;
    int      chunk         = 0;
    int      txq_rem       = 0;
    uint16_t tx_used       = 0;
    uint16_t tx_cap        = 0;
    double   gap_ms        = 0;
    double   gap_status_ms = 0;
    double   gap_other_ms  = 0;
    double   body_ms       = 0;
    double   prep_ms       = 0;
    double   fixed_ms      = 0;
    double   wait_int_ms   = 0;
    double   ctrl_ms       = 0;
    double   retry_ms      = 0;
    double   dma_ms        = 0;
    double   post_ms       = 0;
    double   settle_ms     = 0;
    double   body_resid_ms = 0;
    double   finish_ms     = 0;
    double   finish_wait_ms = 0;
    double   finish_tail_ms = 0;
    double   finish_ping_ms = 0;
    int      ping_tries    = 0;
    double   iter_ms       = 0;
};

class Driver {
public:
    Driver();
    ~Driver();

    void set_ctrl_hz(uint32_t hz) { ctrl_hz_ = hz; }
    void set_dma_hz(uint32_t hz) { dma_hz_ = hz; }
    uint32_t dma_hz() const { return dma_hz_; }
    // BlkDnPullOnce 单次拉取上限（658 中转缓冲 4224 B，最大 4096）。环境变量 TCP_HTTP_GET_BLK_DN_MAX 优先。
    void set_blk_dn_max(int n) { blk_dn_max_ = n; }
    void set_gap_ms(int ms) { gap_ms_ = ms; }
    void set_idle_ms(int ms) { idle_ms_ = ms; }
    void set_dn_pad(bool on) { dn_pad_ = on; }
    void set_ready_ms(int ms) { ready_ms_ = ms < 0 ? kDefaultReadyMs : ms; }
    /* 0 或 460800：不发 SET_BAUD，沿用固件握手。其它值（921600）在就绪后发 CTRL sub 2。 */
    void set_uart_baud(uint32_t baud) { uart_baud_req_ = baud; }
    void set_empty_wait_ms(int ms) { empty_wait_ms_ = ms < 0 ? 0 : ms; }
    void set_max_retries(int n) { max_retries_ = n < 0 ? 0 : n; }
    void set_wait_int(bool on) { wait_int_ = on; }
    bool wait_int() const { return wait_int_; }
    // 默认电平轮询。打开后才走 GPIO41 上升沿 poll。
    void set_wait_int_edge(bool on) { wait_int_edge_ = on; }
    // 边沿等到（含进 poll 前已经是高）之后，下一拍 SPI 前忙等这么多微秒。0 表示不额外等。
    void set_int_settle_us(int us) { settle_us_ = us < 0 ? 0 : us; }
    // < 0 表示自动：--wait-int 时不睡，否则传输前 1 ms。
    void set_xfer_delay_ms(int ms) { xfer_delay_ms_ = ms; }
    int  xfer_delay_ms() const { return xfer_delay_ms_; }
    // 默认开：BLK_UP 用 ARMGO 一帧武装（协议 §6.2.1）。关掉走 ARM→GO 两帧老路。
    void set_blk_armgo(bool on) { blk_armgo_ = on; }
    // 默认关。打开后 BLK_UP 结束时打印 ARMGO 三段墙钟摘要，不逐块刷。
    void set_blk_timing(bool on) { blk_timing_ = on; }
    // 逐块时间线（需与 blk_timing 同开或单独开）；排水结束打印 blk-timeline 行。
    void set_blk_timeline(bool on) { blk_timeline_ = on; }
    // ARMGO 排水：上一块 phase=3 随下一拍 ARMGO MISO 带回，中间块不 PING（末块/出错仍 PING）。
    void set_blk_pipe(bool on) { blk_pipe_ = on; }
    const std::vector<BlkTimelineRow>& blk_timeline_rows() const { return blk_timeline_rows_; }
    void PrintBlkTimelineSummary(const char* tag) const;
    const RetryStats& retry_stats() const { return stats_; }

    bool Open(const char* dev, std::string* err);
    // 关掉 spidev 并清掉本会话的 started_，同一 Driver 可以再 Open/Start。
    void ReleaseSpi();
    // 先空读再 CTRL FLUSH，然后轮询 STATUS，直到 MODEM_READY 或 ready_ms 超时。
    // 已经启动过就直接返回。
    bool Start(std::string* err);

    int ExchangeAt(const std::string& cmd, int timeout_ms);
    // 发一帧 XFER。主程序以后要保住 URC，就在空闲时继续调它。
    bool Poll(int wait_ms, std::string* err);
    // 把字节排进上行流。已启动后给 AT 层用，不替代 ExchangeAt。
    bool Write(const std::string& bytes, std::string* err);
    const std::string& Received() const { return stream_.rxq(); }
    void DropReceived(std::size_t n) { stream_.DropRx(n); }
    int ReadStatus();
    bool SnapshotStatus(Status* st, std::string* err);
    // 先发本进程的会话号 FLUSH，再读 CTRL sub 7。版本在 stdout，FLUSH 游标在 stderr。
    int ReadInfo();
    bool ReadDnDiag(uint8_t slot, DnDiagArm* out, std::string* err);
    int  PrintDnDiagAll();
    // 658 下行流水诊断环（CTRL sub 10，固件 claude/xfer-diag 才有）。打到 stderr，行首 xd_sum / xd_rec。
    // 返回打印的记录条数，固件不支持或读失败返回 -1。
    bool ReadXferDiagRaw(uint8_t slot, std::vector<uint8_t>* payload, std::string* err);
    int  PrintXferDiag(const char* tag, int max_slots);
    // XFER 回帧带了数据、但偏移对不上被本端丢掉的连续次数（收下数据清零）。
    uint16_t xfer_reject_streak() const { return xfer_reject_streak_; }
    uint32_t xfer_reject_total() const { return xfer_reject_total_; }
    // 非 XFER 调用读稳到的上一拍 XFER 回复、收进接收流且带来新数据的次数。
    uint32_t xfer_absorbed() const { return xfer_absorbed_; }
    int BlkUp(int len, int rounds);
    int BlkDn(int len, int rounds);
    // 发 CTRL，再用后续帧把 0x93 / 0xFF 时钟出来。0x93 且 status=0 返回 0。
    int Ctrl(uint8_t sub, const uint8_t* extra, int extra_len);
    // CTRL sub 6 魔数 A5 5A。不等 0x93。等看门狗重启后再 FLUSH，直到 MODEM_READY。
    int SoftReset();
    // 测试用：只拉一下 PHY_RST 让 658 复位，主机这边什么都不做（模拟 658 意外重启）。
    int PulsePhyRstForTest();
    // STATUS 里 658 的开机时长倒退过（658 自己重启了）。取一次清一次。
    bool TakeMcuRestart()
    {
        const bool v      = mcu_restart_seen_;
        mcu_restart_seen_ = false;
        return v;
    }
    // IOMUX B2→GPIO + GPIO42 低脉冲约 10ms + 释放为输入。打印北京时间拉低时刻。
    int HardResetPhyRst();
    // GPIO42 硬复位后重新 FLUSH 并等到模组就绪。
    int RestartAfterPhyRst(std::string* err);
    // CTRL FLUSH，清掉双方游标和主机上还没解析的字节。
    bool FlushStream(std::string* err);
    // HTTP GET cache：FLUSH 后清零 host stream 游标；要求 flush 成功且 rx_unsent==0。
    bool SyncHostUartStream(std::string* err);
    // Read DN_DIAG rx_next and set host rx_expect (HTTP cache path before BLK_DN).
    bool TryResyncRxExpectFromDnDiag(const char* tag, std::string* err);
    uint16_t host_stream_rx_expect() const { return stream_.rx_expect(); }
    void     set_host_stream_rx_expect(uint16_t v) { stream_.set_rx_expect(v); }

    // 从 txq 头部取一块做 BLK_UP（ARMGO）。MQTT 数据模式在 `>` 之后用。
    bool BlkUpFromTxQueue(int len, std::string* err);
    // 收尾上一块 ARMGO 的结果（无下一拍可搭时）。
    bool BlkUpFinishOutstanding(std::string* err);
    // 把 txq 里剩余字节按块 BLK_UP 送完。
    // interleave_rx 为真时，每块收尾后把下行环抽到 32 字节以下。管道模式只在最后一块之后抽。
    bool BlkUpDrainTxQueue(int max_chunk, std::string* err, bool interleave_rx = false);
    // 透传大块上行前：收 outstanding BLK_UP、等 PHY_INT 拉低，避免 ARMGO 后 WaitDmaArmed 超时。
    bool PrepareBlkUpUplink(std::string* err);
    bool WaitTxUsedZero(int timeout_ms, std::string* err);
    // 先让出 SPI，让 658 把 UART 整段送完，再看 tx_used。不插 PollOnce(20)。
    bool WaitTxUsedZeroFast(int timeout_ms, std::string* err);
    // 停 SPI，让 658 主循环把 TX 环整段写进 UART。
    void YieldSpi(int ms);
    bool TxPending() const { return !stream_.txq().empty(); }
    uint16_t LastRxUnsent() const { return last_rx_unsent_; }
    // 送出一批已排队字节（无 19ms 睡眠）。*idle 表示 tx 队列和 tx_used 都已空。
    bool PumpTx(uint16_t rx_unsent_threshold, bool* idle, std::string* err);
    // 单次 BLK_DN，成功则把块追加进下行流并推进 rx_expect。
    bool BlkDnPullOnce(int max_len, int* out_len, std::string* err);
    uint16_t last_blk_dn_stream_off() const { return last_blk_dn_stream_off_; }
    int      last_blk_dn_len() const { return last_blk_dn_len_; }
    uint16_t rx_chunk_stream_start(std::size_t chunk_len) const;
    // 下行环未读较多时优先 BLK_DN 拉一段（仍配合 XFER 拼 URC）。
    bool MaybeBlkDnDrain(uint16_t rx_unsent_threshold, std::string* err);
    // 大流量下行（如 HTTP GET body）：背靠背 BLK_DN，跳过结果 INT 等待。
    void set_blk_dn_flood(bool on) { blk_dn_flood_ = on; }
    bool blk_dn_flood() const { return blk_dn_flood_; }

    void ResetStatusPeak();
    // 立即读 STATUS 并更新峰值（不受 1 Hz 节流）。
    bool SampleStatusPeakNow(std::string* err);
    void MaybeSampleStatusPeak(int now_ms);
    const StatusPeak& status_peak() const { return status_peak_; }

    struct DownPathStats {
        uint64_t xfer_polls    = 0;
        uint64_t blk_dn_pulls  = 0;
        uint64_t blk_dn_bytes  = 0;
        uint64_t blk_dn_phase  = 0;
        uint64_t blk_dn_arm    = 0;
        uint64_t blk_dn_int_to = 0;
        uint64_t blk_dn_crc    = 0;
        uint64_t blk_dn_off    = 0;
        uint64_t blk_dn_retry  = 0;
    };
    const DownPathStats& down_path_stats() const { return dn_stats_; }
    void                 ResetDownPathStats() { dn_stats_ = {}; }

    // 主机 UART 下行磁带：按 stream_off 记录/核对每段字节（定位 BLK_DN 多拉）。
    void UartTapeReset();
    void UartTapeNoteRxChunk(const std::string& chunk, const char* tag);
    bool UartTapeNoteBlkDn(uint16_t stream_off, const uint8_t* data, int len);
    void UartByteJournalRxq(const std::string& chunk, const char* src);
    void UartByteJournalBlkDn(uint16_t stream_off, const uint8_t* data, int len);
    bool UartTapeSaveFile(const char* path) const;
    bool UartTapeLoadGoldFile(const char* path);
    std::size_t UartTapeSize() const;

private:
    SpiDev   spi_;
    uint32_t ctrl_hz_ = 100000;
    uint32_t dma_hz_  = 1000000;
    int      blk_dn_max_ = 2047;
    int      gap_ms_  = 50;
    int      idle_ms_  = 15;
    int      ready_ms_ = kDefaultReadyMs;
    uint32_t uart_baud_req_ = 0;
    bool     uart_baud_applied_ = false;
    int      empty_wait_ms_ = 0;
    int      max_retries_ = kDefaultRetries;
    bool     dn_pad_   = false;
    bool     wait_int_ = false;
    uint16_t last_rx_unsent_ = 0;
    uint16_t xfer_reject_streak_ = 0;
    uint32_t xfer_reject_total_  = 0;
    uint32_t xfer_absorbed_      = 0;
    uint16_t absorbed_seq_       = 0;
    bool     absorbed_valid_     = false;
    void     ApplyXferReply(const Frame& rep);
    int      xfer_delay_ms_ = -1;
    bool     blk_armgo_ = true;
    bool     blk_pipe_  = false;
    bool     blk_timing_ = false;
    bool     blk_timeline_ = false;
    bool     time_blk_   = false;
    bool     time_wait_  = false;
    // 0 不记，1 ARMGO 控制帧，2 收尾轮询，3 坏帧重发。
    int      time_slot_  = 0;
    UsStat   t_wait_;
    UsStat   t_wait_to_;
    UsStat   t_gap_;
    UsStat   t_ctrl_;
    UsStat   t_retry_;
    UsStat   t_tail_;
    UsStat   t_dma_;
    UsStat   t_block_;
    UsStat   t_prep_;
    UsStat   t_fixed_;
    UsStat   t_post_;
    UsStat   t_resid_;
    UsStat   t_settle_;
    bool     int_checked_ = false;
    bool     int_usable_ = false;
    int      int_fd_ = -1;
    volatile uint32_t* int_level_ = nullptr;
    // ARMGO/GO 的 SPI 传输期间采样到的武装结果。1 已武装，2 粘高回复，3 超时。
    bool    arm_watch_valid_   = false;
    int     arm_watch_verdict_ = 0;
    int64_t arm_watch_hold_us_ = 0;
    void*    int_map_ = nullptr;
    std::size_t int_map_len_ = 0;
    enum class IntWaitKind { kUnset, kEdge, kLevel, kGap };
    IntWaitKind int_wait_ = IntWaitKind::kUnset;
    bool     wait_int_edge_ = false;
    int      settle_us_ = 0;
    int      int_low_timeout_ = 0;
    int      gpio_fd_ = -1;
    bool     gpio_exported_ = false;
    bool     gpio_own_ = false;
    const char* edge_name_ = "rising";
    bool     started_   = false;
    bool     redact_tx_ = false;
    uint16_t seq_     = 1;
    // 每个进程一个非 0 会话号。同一次 FLUSH 的重发沿用 hold 里的字节，不重新取值。
    uint32_t session_id_ = 1;
    uint32_t last_uptime_s_    = 0;
    bool     have_uptime_      = false;
    bool     mcu_restart_seen_ = false;
    Stream   stream_;
    struct Hold {
        bool                     on = false;
        uint8_t                  cmd = 0;
        uint16_t                 seq = 0;
        std::vector<uint8_t>     payload;
    };
    Hold       hold_;
    int        hold_retries_ = 0;
    RetryStats stats_;
    DownPathStats dn_stats_;
    StatusPeak status_peak_{};
    int        last_peak_sample_ms_ = 0;
    bool       blk_up_outstanding_  = false;
    uint16_t   blk_up_out_seq_      = 0;
    int        blk_up_out_len_        = 0;
    uint16_t   blk_up_out_crc_      = 0;
    uint8_t    blk_up_id_           = 0;
    std::string blk_up_pipe_hold_;
    bool       blk_up_pipe_dropped_ = false;
    int        blk_ping_tries_      = 0;
    bool       blk_skip_pace_int_   = false;
    bool       blk_dn_flood_        = false;
    std::string uart_tape_;
    std::string uart_tape_gold_;
    int        uart_tape_blk_dn_pulls_ = 0;
    uint16_t   last_blk_dn_stream_off_ = 0;
    int        last_blk_dn_len_          = 0;
    // GO 这一拍：PHY_INT 没到就不要把帧打出去。其它命令仍按原样超时后照发。
    bool       abort_on_int_miss_   = false;
    // 重放上一拍时不要再进 BLK_UP 武装采样。那一拍已经采过，重放也不会再出脉冲。
    bool       skip_arm_watch_      = false;
    bool       last_int_hit_        = true;
    std::vector<BlkTimelineRow> blk_timeline_rows_;
    int64_t    blk_tl_last_end_us_        = 0;
    int64_t    blk_tl_last_finish_wait_us_ = 0;

    struct TimingSnap {
        int64_t prep = 0;
        int64_t fixed = 0;
        int64_t gap = 0;
        int64_t wait = 0;
        int64_t wait_to = 0;
        int64_t ctrl = 0;
        int64_t retry = 0;
        int64_t tail = 0;
        int64_t dma = 0;
        int64_t post = 0;
        int64_t settle = 0;
        int64_t block_wall = 0;
        int     block_n = 0;
    };
    TimingSnap TimingSnapNow() const;
    static double UsToMs(int64_t us) { return static_cast<double>(us) / 1000.0; }

    bool Transmit(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, uint8_t* rx, std::string* err);
    // 新序号发出去之前，用同一 seq 把上一拍回复再钟出来。从机按重放，不会把旧 rx_ack 再应用一次。
    // 1 读到可用回复，0 没有可用回复但可以继续发新序号，-1 SPI 失败。
    int CollectHoldReply(uint8_t* miso, std::string* err);
    void NoteIoctl();
    void ResetBlkTimingStats();
    void PrintBlkTiming(int len) const;
    bool Xfer(uint8_t cmd, const uint8_t* data, int len, uint8_t* rx, std::string* err, bool allow_retry = true);
    void WaitGap();
    // 突发 ioctl 返回后等结果。边沿模式先等变低再等变高；低电平超时返回 false，不发控制帧。
    bool WaitGapAfterBurst();
    void FinishIntWait(const struct timespec& start, bool hit);
    bool WaitForLevel(int want, int timeout_ms, bool* reached);
    void EnsureIntWait();
    bool SetupEdge();
    void ReleaseInt();
    int  ReadGpioFd();
    bool WaitEdge(int timeout_ms, bool* hit);
    bool WaitLevel(int timeout_ms);
    bool IntIsUsable();
    int  ReadIntLevel();
    bool Burst(const uint8_t* tx, uint8_t* rx, int len, uint32_t hz, std::string* err);
    bool Transact(uint8_t cmd, const uint8_t* data, int len, Frame* rep, bool* decoded, std::string* err,
                  bool before_flush = false);
    bool PollOnce(int wait_ms, std::string* err);
    // 块突发之后等结果中断。电平模式没有 gpio fd，不能用 WaitForLevel。
    bool WaitBlkResultLevel();
    // ARMGO/GO 的 dma_kick 打完 PHY_INT 高脉冲并回落后才突发。
    // 采样从这一帧 SPI 传输开始，不等 ioctl 返回，避免错过 1–3ms 脉冲。
    // 粘高是控制回复（拒绝），超时由调用方 PING 再试。不靠 xfer-delay。
    bool WaitDmaArmed();
    bool ResetStream(std::string* err);
    bool WaitModemReady(std::string* err);
    bool ReadStatusInto(Status* st, std::string* err);
    // 从刚完成的 ARMGO 控制帧 MISO 解析上一块 phase=3；成功则 DropTx 并清 outstanding。
    bool BlkUpConsumeOutstandingMiso(const uint8_t* rx, std::string* err);
    // --xfer-delay-ms 0 时用 PHY_INT 电平就绪代替固定 pace 睡眠（控制帧路径）。
    void WaitPaceSubstituteInt();
};

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106

#endif
